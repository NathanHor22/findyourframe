/*
 * findyourframe photo store.
 *
 * Replaces the camera example's raw SPI-NAND page store (which would overwrite
 * Vibe Mode's NAND data) with plain files on a FAT partition in internal NOR
 * flash ("photos" partition, mounted at /photos).
 *
 * Each photo N owns a set of sibling files:
 *   /photos/NNNN.jpg   the 480x480 photo
 *   /photos/NNNN.jsn   AI result (written later by the analysis worker)
 *   /photos/NNNN.pcm   spoken answer, 24 kHz 16-bit mono (written later)
 */

#include "photo_store.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "wear_levelling.h"

#define PHOTO_MOUNT       "/photos"
#define PHOTO_PARTITION   "photos"
#define PHOTO_MAX_COUNT   200

static const char *TAG = "photo_store";

static wl_handle_t s_wl = WL_INVALID_HANDLE;
static SemaphoreHandle_t s_lock;
static uint32_t s_serials[PHOTO_MAX_COUNT];
static uint32_t s_count;
static uint32_t s_next_serial = 1;

static int cmp_u32(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

void photo_store_make_path(uint32_t serial, const char *ext, char *out, size_t out_size)
{
    snprintf(out, out_size, PHOTO_MOUNT "/%04u.%s", (unsigned)serial, ext);
}

static void rescan_locked(void)
{
    s_count = 0;
    DIR *dir = opendir(PHOTO_MOUNT);
    if (!dir) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(dir)) != NULL && s_count < PHOTO_MAX_COUNT) {
        unsigned serial = 0;
        char ext[8] = {0};
        if (sscanf(e->d_name, "%u.%7s", &serial, ext) == 2 && serial > 0 &&
            (strcasecmp(ext, "jpg") == 0)) {
            s_serials[s_count++] = serial;
            if (serial >= s_next_serial) {
                s_next_serial = serial + 1;
            }
        }
    }
    closedir(dir);
    qsort(s_serials, s_count, sizeof(s_serials[0]), cmp_u32);
}

esp_err_t photo_store_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "create lock failed");
    }
    const esp_vfs_fat_mount_config_t mount = {
        .format_if_mount_failed = true,
        .max_files = 6,
        .allocation_unit_size = 4096,
    };
    ESP_RETURN_ON_ERROR(
        esp_vfs_fat_spiflash_mount_rw_wl(PHOTO_MOUNT, PHOTO_PARTITION, &mount, &s_wl),
        TAG, "mount photo partition failed");

    xSemaphoreTake(s_lock, portMAX_DELAY);
    rescan_locked();
    xSemaphoreGive(s_lock);

    uint64_t total = 0, free_bytes = 0;
    esp_vfs_fat_info(PHOTO_MOUNT, &total, &free_bytes);
    struct stat fmt_st;
    const bool formatted_v2 = stat(PHOTO_MOUNT "/fmt2.txt", &fmt_st) == 0;
    if (!formatted_v2 || (s_count == 0 && total > 0 && free_bytes < total / 10)) {
        /* One-time wipe of the store damaged when it filled up (approved), or nearly full with nothing
         * readable: start fresh. New finds are backed up to Cloudflare, so it won't fill up again. */
        ESP_LOGW(TAG, "Reformatting photo store (%u KB free, %u photos)", (unsigned)(free_bytes / 1024),
                 (unsigned)s_count);
        ESP_RETURN_ON_ERROR(esp_vfs_fat_spiflash_format_rw_wl(PHOTO_MOUNT, PHOTO_PARTITION), TAG,
                            "reformat photo partition failed");
        s_next_serial = 1;
        s_count = 0;
        FILE *m = fopen(PHOTO_MOUNT "/fmt2.txt", "wb");
        if (m) {
            fputs("1", m);
            fclose(m);
        }
        esp_vfs_fat_info(PHOTO_MOUNT, &total, &free_bytes);
    }
    ESP_LOGI(TAG, "Photo store ready: %u photos, %u KB free of %u KB",
             (unsigned)s_count, (unsigned)(free_bytes / 1024), (unsigned)(total / 1024));
    return ESP_OK;
}

void photo_store_deinit(void)
{
    if (s_wl != WL_INVALID_HANDLE) {
        esp_vfs_fat_spiflash_unmount_rw_wl(PHOTO_MOUNT, s_wl);
        s_wl = WL_INVALID_HANDLE;
    }
}

uint32_t photo_store_get_count(void)
{
    return s_count;
}

uint32_t photo_store_get_serial(uint32_t index)
{
    return index < s_count ? s_serials[index] : 0;
}

esp_err_t photo_store_get_info(uint32_t index, photo_store_info_t *out_info)
{
    ESP_RETURN_ON_FALSE(out_info && index < s_count, ESP_ERR_INVALID_ARG, TAG, "bad index");
    const uint32_t serial = s_serials[index];
    char path[32];
    photo_store_make_path(serial, "jpg", path, sizeof(path));
    struct stat st = {0};
    ESP_RETURN_ON_FALSE(stat(path, &st) == 0, ESP_ERR_NOT_FOUND, TAG, "stat %s failed", path);
    out_info->serial = serial;
    out_info->size_bytes = (uint32_t)st.st_size;
    snprintf(out_info->filename, sizeof(out_info->filename), "%04u.jpg", (unsigned)serial);
    return ESP_OK;
}

esp_err_t photo_store_write_file(const char *path, const void *data, size_t size)
{
    char tmp[40];
    snprintf(tmp, sizeof(tmp), "%s~", path);
    FILE *f = fopen(tmp, "wb");
    ESP_RETURN_ON_FALSE(f, ESP_FAIL, TAG, "open %s failed", tmp);
    const size_t written = fwrite(data, 1, size, f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (written != size) {
        unlink(tmp);
        ESP_LOGE(TAG, "short write %s (%u/%u)", tmp, (unsigned)written, (unsigned)size);
        return ESP_FAIL;
    }
    unlink(path);
    ESP_RETURN_ON_FALSE(rename(tmp, path) == 0, ESP_FAIL, TAG, "rename %s failed", tmp);
    return ESP_OK;
}

esp_err_t photo_store_save_jpeg(const uint8_t *jpeg_data, size_t jpeg_size,
                                photo_store_info_t *out_info)
{
    ESP_RETURN_ON_FALSE(jpeg_data && jpeg_size > 0, ESP_ERR_INVALID_ARG, TAG, "empty jpeg");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_count >= PHOTO_MAX_COUNT) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "photo store full");
        return ESP_ERR_NO_MEM;
    }
    const uint32_t serial = s_next_serial++;
    char path[32];
    photo_store_make_path(serial, "jpg", path, sizeof(path));
    const esp_err_t ret = photo_store_write_file(path, jpeg_data, jpeg_size);
    if (ret == ESP_OK) {
        s_serials[s_count++] = serial;
    }
    xSemaphoreGive(s_lock);
    ESP_RETURN_ON_ERROR(ret, TAG, "save photo failed");
    if (out_info) {
        out_info->serial = serial;
        out_info->size_bytes = (uint32_t)jpeg_size;
        snprintf(out_info->filename, sizeof(out_info->filename), "%04u.jpg", (unsigned)serial);
    }
    return ESP_OK;
}

esp_err_t photo_store_read_file(const char *path, uint8_t *buffer, size_t buffer_size,
                                size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    const size_t n = fread(buffer, 1, buffer_size, f);
    const bool truncated = !feof(f) && fgetc(f) != EOF;
    fclose(f);
    ESP_RETURN_ON_FALSE(!truncated, ESP_ERR_INVALID_SIZE, TAG, "%s larger than buffer", path);
    if (out_size) {
        *out_size = n;
    }
    return ESP_OK;
}

esp_err_t photo_store_load_jpeg(uint32_t index, uint8_t *buffer, size_t buffer_size,
                                size_t *out_size)
{
    ESP_RETURN_ON_FALSE(buffer && index < s_count, ESP_ERR_INVALID_ARG, TAG, "bad index");
    char path[32];
    photo_store_make_path(s_serials[index], "jpg", path, sizeof(path));
    return photo_store_read_file(path, buffer, buffer_size, out_size);
}

esp_err_t photo_store_delete_serial(uint32_t serial)
{
    for (uint32_t i = 0; i < s_count; ++i) {
        if (s_serials[i] == serial) {
            return photo_store_delete(i);
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t photo_store_delete(uint32_t index)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (index >= s_count) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t serial = s_serials[index];
    static const char *exts[] = {"jpg", "jsn", "pcm", "thb", "say", "bon", "bsy", "cld"};
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
        char path[32];
        photo_store_make_path(serial, exts[i], path, sizeof(path));
        unlink(path);
    }
    memmove(&s_serials[index], &s_serials[index + 1], (s_count - index - 1) * sizeof(s_serials[0]));
    --s_count;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}
