#include "sd_storage.h"
#include "lcd7b.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_vfs_fat.h"

static const char *TAG = "sd_storage";

static bool s_mounted = false;
static char s_mount_point[32] = "/sdcard";
static char s_packs_dir[64] = "/sdcard/ko2/packs";
static char s_vj_dir[64] = "/sdcard/ko2/vj";
static char s_photos_dir[64] = "/sdcard/ko2/photos";

static void ensure_dir(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        return;
    }
    if (mkdir(path, 0775) != 0 && errno != EEXIST) {
        ESP_LOGW(TAG, "mkdir(%s) failed: errno=%d", path, errno);
    }
}

static void setup_subdirs(void)
{
    char root_ko2[64];
    snprintf(root_ko2, sizeof(root_ko2), "%s/ko2", s_mount_point);
    snprintf(s_packs_dir, sizeof(s_packs_dir), "%s/ko2/packs", s_mount_point);
    snprintf(s_vj_dir, sizeof(s_vj_dir), "%s/ko2/vj", s_mount_point);
    snprintf(s_photos_dir, sizeof(s_photos_dir), "%s/ko2/photos", s_mount_point);

    ensure_dir(root_ko2);
    ensure_dir(s_packs_dir);
    ensure_dir(s_vj_dir);
    ensure_dir(s_photos_dir);
}

esp_err_t sd_storage_init(void)
{
    if (s_mounted) {
        return ESP_OK;
    }

#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
    dev_fs_fat_config_t *fs = NULL;
    if (esp_board_manager_get_device_config("fs_sdcard", (void **)&fs) == ESP_OK &&
        fs != NULL && fs->mount_point != NULL && fs->mount_point[0] != '\0') {
        snprintf(s_mount_point, sizeof(s_mount_point), "%s", fs->mount_point);
    }

    esp_err_t err = lcd7b_mount_media();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microSD mount failed (%s) — continuing without SD", esp_err_to_name(err));
        s_mounted = false;
        return err;
    }

    s_mounted = true;
    setup_subdirs();

    uint32_t total_mb = 0, free_mb = 0;
    sd_storage_get_space_mb(&total_mb, &free_mb);
    ESP_LOGI(TAG, "microSD mounted at %s (%" PRIu32 " MB free / %" PRIu32 " MB total)",
             s_mount_point, free_mb, total_mb);
    return ESP_OK;
#else
    ESP_LOGW(TAG, "FATFS SD support disabled in board config");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t sd_storage_remount(void)
{
    if (s_mounted) {
        return ESP_OK;
    }
    return sd_storage_init();
}

bool sd_storage_is_mounted(void)
{
    return s_mounted;
}

const char *sd_storage_mount_point(void)
{
    return s_mount_point;
}

const char *sd_storage_packs_dir(void)
{
    return s_packs_dir;
}

const char *sd_storage_vj_dir(void)
{
    return s_vj_dir;
}

const char *sd_storage_photos_dir(void)
{
    return s_photos_dir;
}

bool sd_storage_get_space_mb(uint32_t *total_mb, uint32_t *free_mb)
{
    if (total_mb) *total_mb = 0;
    if (free_mb) *free_mb = 0;
    if (!s_mounted) {
        return false;
    }
    uint64_t total_bytes = 0, free_bytes = 0;
    if (esp_vfs_fat_info(s_mount_point, &total_bytes, &free_bytes) != ESP_OK) {
        return false;
    }
    if (total_mb) *total_mb = (uint32_t)(total_bytes / (1024ULL * 1024ULL));
    if (free_mb) *free_mb = (uint32_t)(free_bytes / (1024ULL * 1024ULL));
    return true;
}

static bool has_matching_ext(const char *name, const char *const *exts, size_t ext_count)
{
    if (name == NULL || name[0] == '.') {
        return false;
    }
    if (exts == NULL || ext_count == 0) {
        return true;
    }
    const char *dot = strrchr(name, '.');
    if (dot == NULL) {
        return false;
    }
    for (size_t i = 0; i < ext_count; i++) {
        const char *e = exts[i];
        if (e == NULL) continue;
        size_t elen = strlen(e);
        if (strlen(dot) != elen) continue;
        bool match = true;
        for (size_t j = 0; j < elen; j++) {
            if (tolower((unsigned char)dot[j]) != tolower((unsigned char)e[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

static int cmp_entries(const void *a, const void *b)
{
    const sd_file_entry_t *ea = (const sd_file_entry_t *)a;
    const sd_file_entry_t *eb = (const sd_file_entry_t *)b;
    return strcasecmp(ea->name, eb->name);
}

size_t sd_storage_scan_dir(const char *dir_path,
                           const char *const *exts,
                           size_t ext_count,
                           sd_file_entry_t *out_entries,
                           size_t max_entries)
{
    if (!s_mounted || dir_path == NULL || out_entries == NULL || max_entries == 0) {
        return 0;
    }
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        return 0;
    }

    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_entries) {
        if (!has_matching_ext(ent->d_name, exts, ext_count)) {
            continue;
        }
        char full[SD_PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || S_ISDIR(st.st_mode)) {
            continue;
        }
        snprintf(out_entries[count].name, sizeof(out_entries[count].name), "%s", ent->d_name);
        snprintf(out_entries[count].path, sizeof(out_entries[count].path), "%s", full);
        out_entries[count].size_bytes = (uint32_t)st.st_size;
        count++;
    }
    closedir(dir);

    if (count > 1) {
        qsort(out_entries, count, sizeof(sd_file_entry_t), cmp_entries);
    }
    return count;
}
