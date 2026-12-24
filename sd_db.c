/*
 * sd_db.c
 *
 *  Created on: 20 окт. 2026 г.
 *      Author: Lev
 */
 
#include "sd_db.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/aes.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "SD_SPI";

#define AES_KEY_SIZE 16
#define NVS_NAMESPACE "crypto"
#define NVS_KEY_NAME "sd_key"

typedef struct __attribute__((packed)) {
    uint8_t iv[16];
    uint8_t encrypted_data[sizeof(sd_db_record_t)];
} sd_disk_record_t;

_Static_assert(sizeof(sd_db_record_t) % 16 == 0,
               "на 16 без остатка");
#define PIN_NUM_MISO GPIO_NUM_4
#define PIN_NUM_MOSI GPIO_NUM_23
#define PIN_NUM_CLK  GPIO_NUM_14
#define PIN_NUM_CS   GPIO_NUM_5

extern QueueHandle_t sd_log_queue;
static SemaphoreHandle_t sd_mutex = NULL;
static sdmmc_card_t *card = NULL;

void sd_db_lock(void) {
    if (sd_mutex) {
        xSemaphoreTake(sd_mutex, portMAX_DELAY);
    }
}

void sd_db_unlock(void) {
    if (sd_mutex) {
        xSemaphoreGive(sd_mutex);
    }
}

esp_err_t sd_crypto_init(void)
{
    nvs_handle_t handle;
    uint8_t key[AES_KEY_SIZE] = {0};
    size_t size = sizeof(key);

    esp_err_t err = nvs_open(NVS_NAMESPACE,
                             NVS_READWRITE,
                             &handle);

    if (err != ESP_OK) {
        return err;
    }

    err = nvs_get_blob(handle, NVS_KEY_NAME,
                       key, &size);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        esp_fill_random(key, sizeof(key));

        err = nvs_set_blob(handle, NVS_KEY_NAME,
                           key, sizeof(key));

        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Generation");
        }
    } else if (err == ESP_OK && size != sizeof(key)) {
        err = ESP_ERR_INVALID_SIZE;
    }

    mbedtls_platform_zeroize(key, sizeof(key));
    nvs_close(handle);

    return err;
}

static esp_err_t load_aes_key(uint8_t *key)
{
    nvs_handle_t handle;
    size_t size = AES_KEY_SIZE;

    esp_err_t err = nvs_open(NVS_NAMESPACE,
                             NVS_READONLY,
                             &handle);

    if (err != ESP_OK) {
        return err;
    }

    err = nvs_get_blob(handle, NVS_KEY_NAME,
                       key, &size);

    nvs_close(handle);

    if (err == ESP_OK && size != AES_KEY_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }

    return err;
}

static esp_err_t encrypt_record(
    const sd_db_record_t *src,
    sd_disk_record_t *dst)
{
    uint8_t key[AES_KEY_SIZE] = {0};
    uint8_t iv_copy[16];

    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);

    esp_err_t err = load_aes_key(key);

    if (err != ESP_OK) {
        goto cleanup;
    }

    int ret = mbedtls_aes_setkey_enc(
        &ctx, key, AES_KEY_SIZE * 8
    );

    mbedtls_platform_zeroize(key, sizeof(key));

    if (ret != 0) {
        err = ESP_FAIL;
        goto cleanup;
    }

    esp_fill_random(dst->iv, sizeof(dst->iv));
    memcpy(iv_copy, dst->iv, sizeof(iv_copy));

    ret = mbedtls_aes_crypt_cbc(
        &ctx,
        MBEDTLS_AES_ENCRYPT,
        sizeof(*src),
        iv_copy,
        (const unsigned char *)src,
        dst->encrypted_data
    );

    if (ret != 0) {
        err = ESP_FAIL;
    }

cleanup:
    mbedtls_platform_zeroize(key, sizeof(key));
    mbedtls_aes_free(&ctx);

    return err;
}

static esp_err_t decrypt_record(
    const sd_disk_record_t *src,
    sd_db_record_t *dst)
{
    uint8_t key[AES_KEY_SIZE] = {0};
    uint8_t iv_copy[16];

    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);

    esp_err_t err = load_aes_key(key);

    if (err != ESP_OK) {
        goto cleanup;
    }

    int ret = mbedtls_aes_setkey_dec(
        &ctx, key, AES_KEY_SIZE * 8
    );

    mbedtls_platform_zeroize(key, sizeof(key));

    if (ret != 0) {
        err = ESP_FAIL;
        goto cleanup;
    }

    memcpy(iv_copy, src->iv, sizeof(iv_copy));

    ret = mbedtls_aes_crypt_cbc(
        &ctx,
        MBEDTLS_AES_DECRYPT,
        sizeof(*dst),
        iv_copy,
        src->encrypted_data,
        (unsigned char *)dst
    );

    if (ret != 0) {
        err = ESP_FAIL;
    }

cleanup:
    mbedtls_platform_zeroize(key, sizeof(key));
    mbedtls_aes_free(&ctx);

    if (err != ESP_OK) {
        mbedtls_platform_zeroize(dst, sizeof(*dst));
    }

    return err;
}

esp_err_t sd_db_init(void) {
    if (!sd_mutex) {
        sd_mutex = xSemaphoreCreateMutex();
    }

    ESP_LOGI(TAG, "Initializing SPI bus for SD card...");

    gpio_set_pull_mode(PIN_NUM_MISO, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_NUM_MOSI, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_NUM_CLK,  GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_NUM_CS,   GPIO_PULLUP_ONLY);

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024
    };

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.max_freq_khz = 4000; 

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_NUM_MOSI,
        .miso_io_num = PIN_NUM_MISO,
        .sclk_io_num = PIN_NUM_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };

    esp_err_t ret = spi_bus_initialize(host.slot, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize SPI bus (0x%x)", ret);
        return ret;
    }

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = PIN_NUM_CS;
    slot_config.host_id = host.slot;

    ESP_LOGI(TAG, "Mounting SD filesystem via SPI (4 MHz)...");
    ret = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot_config, &mount_config, &card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SD card via SPI (0x%x: %s)", ret, esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "SUCCESS! SD Card mounted: %s (Encrypted AES-128-CBC)", card->cid.name);
    sdmmc_card_print_info(stdout, card);

    sd_db_lock();
    FILE *f = fopen(SD_DB_PATH, "ab+");
    if (f) fclose(f);
    sd_db_unlock();

    return ESP_OK;
}

static long find_record_offset(
    FILE *f,
    const uint8_t *mac,
    sd_db_record_t *out_rec)
{
    if (fseek(f, 0, SEEK_SET) != 0) {
        return -2;
    }

    sd_disk_record_t disk_rec;
    sd_db_record_t rec;
    long offset = 0;

    while (1) {
        size_t bytes = fread(&disk_rec, 1,
                             sizeof(disk_rec), f);

        if (bytes == 0 && feof(f) && !ferror(f)) {
            return -1;
        }

        if (bytes != sizeof(disk_rec)) {
            ESP_LOGE(TAG, "Database read error");
            return -2;
        }

        if (decrypt_record(&disk_rec, &rec) != ESP_OK) {
            ESP_LOGE(TAG, "Record decryption failed");
            return -2;
        }

        if (rec.is_valid == 1 &&
            memcmp(rec.mac, mac, 6) == 0) {

            if (out_rec != NULL) {
                *out_rec = rec;
            }

            return offset;
        }

        offset += sizeof(disk_rec);
    }
}

void sd_db_get_counts(int *routers, int *clients)
{
    *routers = 0;
    *clients = 0;

    sd_db_lock();

    FILE *f = fopen(SD_DB_PATH, "rb");

    if (!f) {
        sd_db_unlock();
        return;
    }

    sd_disk_record_t disk_rec;
    sd_db_record_t rec;

    size_t bytes;

    while ((bytes = fread(&disk_rec, 1,
                          sizeof(disk_rec), f))
           == sizeof(disk_rec)) {

        if (decrypt_record(&disk_rec, &rec) != ESP_OK) {
            ESP_LOGE(TAG, "Record decryption failed");

            *routers = 0;
            *clients = 0;

            break;
        }

        if (rec.is_valid == 1) {
            if (rec.type == 0) {
                (*routers)++;
            } else if (rec.type == 1) {
                (*clients)++;
            }
        }
    }

    if (ferror(f) ||
        (bytes > 0 && bytes < sizeof(disk_rec))) {

        ESP_LOGE(TAG, "Database read error");

        *routers = 0;
        *clients = 0;
    }

    mbedtls_platform_zeroize(&rec, sizeof(rec));

    fclose(f);
    sd_db_unlock();
}
int sd_db_read_page(
    uint8_t type,
    int page,
    int items_per_page,
    sd_db_record_t *out_buffer)
{
    if (page < 0 || items_per_page <= 0 ||
        out_buffer == NULL) {
        return 0;
    }

    int read_count = 0;
    int64_t skip = (int64_t)page * items_per_page;

    sd_db_lock();

    FILE *f = fopen(SD_DB_PATH, "rb");

    if (!f) {
        sd_db_unlock();
        return 0;
    }

    sd_disk_record_t disk_rec;
    sd_db_record_t rec;

    while (read_count < items_per_page) {

        size_t bytes = fread(&disk_rec, 1,
                             sizeof(disk_rec), f);

        if (bytes == 0 && feof(f) && !ferror(f)) {
            break;
        }

        if (bytes != sizeof(disk_rec)) {
            ESP_LOGE(TAG, "Database read error");
            read_count = 0;
            break;
        }

        if (decrypt_record(&disk_rec, &rec) != ESP_OK) {
            ESP_LOGE(TAG, "Record decryption failed");
            read_count = 0;
            break;
        }

        if (rec.is_valid == 1 && rec.type == type) {

            if (skip > 0) {
                skip--;
                continue;
            }

            rec.ssid[sizeof(rec.ssid) - 1] = '\0';
            rec.vendor[sizeof(rec.vendor) - 1] = '\0';

            out_buffer[read_count++] = rec;
        }
    }

    mbedtls_platform_zeroize(&rec, sizeof(rec));

    fclose(f);
    sd_db_unlock();

    return read_count;
}
void sd_logger_task(void *pvParameter)
{
    sd_log_queue_item_t item;

    ESP_LOGI(TAG,
             "Encrypted SD Logger running on Core %d",
             xPortGetCoreID());

    while (1) {

        if (xQueueReceive(sd_log_queue,
                          &item,
                          portMAX_DELAY) != pdTRUE) {
            continue;
        }

        sd_db_lock();

        FILE *f = fopen(SD_DB_PATH, "r+b");

        if (!f) {
            ESP_LOGE(TAG, "Cannot open database");
            sd_db_unlock();
            continue;
        }

        sd_db_record_t existing_rec = {0};
        sd_disk_record_t disk_rec;

        long offset = find_record_offset(
            f,
            item.record.mac,
            &existing_rec
        );

        if (offset == -2) {
            goto cleanup;
        }

        const sd_db_record_t *record = NULL;

        if (item.op == LOG_OP_UPDATE_RSSI &&
            offset >= 0) {

            existing_rec.rssi = item.record.rssi;
            record = &existing_rec;

        } else if (item.op == LOG_OP_ADD_NEW) {

            record = &item.record;
        }

        if (record == NULL) {
            goto cleanup;
        }

        if (encrypt_record(record, &disk_rec) != ESP_OK) {
            ESP_LOGE(TAG, "Record encryption failed");
            goto cleanup;
        }

        int seek_result;

        if (offset >= 0) {
            seek_result = fseek(f, offset, SEEK_SET);
        } else {
            seek_result = fseek(f, 0, SEEK_END);
        }

        if (seek_result != 0) {
            ESP_LOGE(TAG, "Database seek failed");
            goto cleanup;
        }

        if (fwrite(&disk_rec, sizeof(disk_rec), 1, f) != 1 ||
            fflush(f) != 0) {

            ESP_LOGE(TAG, "Database write failed");
        }

cleanup:

        mbedtls_platform_zeroize(
            &existing_rec,
            sizeof(existing_rec)
        );

        mbedtls_platform_zeroize(&item, sizeof(item));

        if (fclose(f) != 0) {
            ESP_LOGE(TAG, "Database close failed");
        }

        sd_db_unlock();
    }
}
