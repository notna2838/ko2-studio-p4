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
#include <unistd.h>

#include "esp_log.h"
#include "esp_vfs_fat.h"

static const char *TAG = "sd_storage";

static bool s_mounted = false;
static sdmmc_card_t *s_card = NULL;
static char s_mount_point[32] = "/sdcard";

static char s_ko2_dir[64]      = "/sdcard/KO2";
static char s_packs_dir[80]    = "/sdcard/KO2/packs";
static char s_backups_dir[80]  = "/sdcard/KO2/backups";
static char s_samples_dir[80]  = "/sdcard/KO2/samples";
static char s_vj_dir[80]       = "/sdcard/KO2/vj";
static char s_pictures_dir[64] = "/sdcard/Pictures";
static char s_videos_dir[64]   = "/sdcard/Videos";
static char s_notes_dir[64]    = "/sdcard/Notes";
static char s_music_dir[64]    = "/sdcard/Music";

esp_err_t sd_storage_mkdir_p(const char *abs_path)
{
    if (!abs_path || !abs_path[0]) return ESP_ERR_INVALID_ARG;
    char tmp[SD_PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", abs_path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

    size_t mp_len = strlen(s_mount_point);
    for (size_t i = mp_len + 1; i <= len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char saved = tmp[i];
            tmp[i] = '\0';
            struct stat st;
            if (stat(tmp, &st) != 0) {
                if (mkdir(tmp, 0775) != 0 && errno != EEXIST) {
                    ESP_LOGW(TAG, "mkdir(%s) failed: errno=%d", tmp, errno);
                }
            }
            tmp[i] = saved;
        }
    }
    return ESP_OK;
}

static void setup_standard_folders(void)
{
    snprintf(s_ko2_dir,      sizeof(s_ko2_dir),      "%s/KO2", s_mount_point);
    snprintf(s_packs_dir,    sizeof(s_packs_dir),    "%s/KO2/packs", s_mount_point);
    snprintf(s_backups_dir,  sizeof(s_backups_dir),  "%s/KO2/backups", s_mount_point);
    snprintf(s_samples_dir,  sizeof(s_samples_dir),  "%s/KO2/samples", s_mount_point);
    snprintf(s_vj_dir,       sizeof(s_vj_dir),       "%s/KO2/vj", s_mount_point);
    snprintf(s_pictures_dir, sizeof(s_pictures_dir), "%s/Pictures", s_mount_point);
    snprintf(s_videos_dir,   sizeof(s_videos_dir),   "%s/Videos", s_mount_point);
    snprintf(s_notes_dir,    sizeof(s_notes_dir),    "%s/Notes", s_mount_point);
    snprintf(s_music_dir,    sizeof(s_music_dir),    "%s/Music", s_mount_point);

    sd_storage_mkdir_p(s_ko2_dir);
    sd_storage_mkdir_p(s_packs_dir);
    sd_storage_mkdir_p(s_backups_dir);
    sd_storage_mkdir_p(s_samples_dir);
    sd_storage_mkdir_p(s_vj_dir);
    sd_storage_mkdir_p(s_pictures_dir);
    sd_storage_mkdir_p(s_videos_dir);
    sd_storage_mkdir_p(s_notes_dir);
    sd_storage_mkdir_p(s_music_dir);

    /* Sample kit category folders matching Loops library */
    static const char *const cats[] = { "Basses", "Drums", "FX", "Pads", "Synths", "Textures", "Vocals" };
    for (size_t i = 0; i < sizeof(cats) / sizeof(cats[0]); i++) {
        char sub[128];
        snprintf(sub, sizeof(sub), "%s/%s", s_samples_dir, cats[i]);
        sd_storage_mkdir_p(sub);
    }

    /* Seed a welcome note if Notes folder is empty */
    char welcome[128];
    snprintf(welcome, sizeof(welcome), "%s/Welcome.txt", s_notes_dir);
    struct stat st;
    if (stat(welcome, &st) != 0) {
        FILE *f = fopen(welcome, "wb");
        if (f) {
            fprintf(f,
                    "KO2 STUDIO P4 // SD STORAGE\n"
                    "===========================\n"
                    "Folders:\n"
                    "  /KO2/packs    -> Individual .ppak songs\n"
                    "  /KO2/backups  -> Full EP-133 .pak backups\n"
                    "  /KO2/samples  -> WAV loop & one-shot library\n"
                    "  /KO2/vj       -> Hardware-decoded .mjpeg VJ clips\n"
                    "  /Pictures     -> Photos & album art (.jpg)\n"
                    "  /Videos       -> MJPEG video clips\n"
                    "  /Notes        -> Studio notes (.txt / .md)\n"
                    "  /Music        -> Audio tracks\n");
            fclose(f);
        }
    }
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

    /* Auto-format ONLY if card has no valid FAT32 filesystem (e.g. fresh exFAT card) */
    esp_err_t err = lcd7b_mount_media_ex(true, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microSD mount failed (%s) — continuing without SD", esp_err_to_name(err));
        s_mounted = false;
        s_card = NULL;
        return err;
    }

    s_mounted = true;
    setup_standard_folders();

    uint32_t total_mb = 0, free_mb = 0;
    sd_storage_get_space_mb(&total_mb, &free_mb);
    ESP_LOGI(TAG, "microSD mounted at %s (%" PRIu32 " MB free / %" PRIu32 " MB total)",
             s_mount_point, free_mb, total_mb);
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t sd_storage_remount(void)
{
    if (s_mounted) {
        setup_standard_folders();
        return ESP_OK;
    }
    return sd_storage_init();
}

esp_err_t sd_storage_format_fat32(void)
{
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
    ESP_LOGW(TAG, "Formatting microSD card to FAT32...");
    if (s_mounted && s_card != NULL) {
        esp_err_t err = esp_vfs_fat_sdcard_format(s_mount_point, s_card);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_vfs_fat_sdcard_format failed: %s", esp_err_to_name(err));
            return err;
        }
        setup_standard_folders();
        ESP_LOGI(TAG, "microSD FAT32 format complete + folders recreated");
        return ESP_OK;
    }
    /* Not mounted yet — mount with format_if_mount_failed=true */
    return sd_storage_init();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool sd_storage_is_mounted(void) { return s_mounted; }
const char *sd_storage_mount_point(void) { return s_mount_point; }
const char *sd_storage_ko2_dir(void) { return s_ko2_dir; }
const char *sd_storage_packs_dir(void) { return s_packs_dir; }
const char *sd_storage_backups_dir(void) { return s_backups_dir; }
const char *sd_storage_samples_dir(void) { return s_samples_dir; }
const char *sd_storage_vj_dir(void) { return s_vj_dir; }
const char *sd_storage_pictures_dir(void) { return s_pictures_dir; }
const char *sd_storage_videos_dir(void) { return s_videos_dir; }
const char *sd_storage_notes_dir(void) { return s_notes_dir; }
const char *sd_storage_music_dir(void) { return s_music_dir; }

bool sd_storage_get_space_mb(uint32_t *total_mb, uint32_t *free_mb)
{
    if (total_mb) *total_mb = 0;
    if (free_mb) *free_mb = 0;
    if (!s_mounted) return false;
    uint64_t total_bytes = 0, free_bytes = 0;
    if (esp_vfs_fat_info(s_mount_point, &total_bytes, &free_bytes) != ESP_OK) return false;
    if (total_mb) *total_mb = (uint32_t)(total_bytes / (1024ULL * 1024ULL));
    if (free_mb) *free_mb = (uint32_t)(free_bytes / (1024ULL * 1024ULL));
    return true;
}

esp_err_t sd_storage_delete(const char *abs_path)
{
    if (!s_mounted || !abs_path) return ESP_ERR_INVALID_ARG;
    struct stat st;
    if (stat(abs_path, &st) != 0) return ESP_ERR_NOT_FOUND;
    int rc = S_ISDIR(st.st_mode) ? rmdir(abs_path) : unlink(abs_path);
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

static bool has_matching_ext(const char *name, const char *const *exts, size_t ext_count)
{
    if (!name || name[0] == '.') return false;
    if (!exts || ext_count == 0) return true;
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    for (size_t i = 0; i < ext_count; i++) {
        if (exts[i] && strcasecmp(dot, exts[i]) == 0) return true;
    }
    return false;
}

static int cmp_entries(const void *a, const void *b)
{
    const sd_file_entry_t *ea = (const sd_file_entry_t *)a;
    const sd_file_entry_t *eb = (const sd_file_entry_t *)b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

size_t sd_storage_scan_dir(const char *dir_path,
                           const char *const *exts,
                           size_t ext_count,
                           sd_file_entry_t *out_entries,
                           size_t max_entries)
{
    if (!s_mounted || !dir_path || !out_entries || max_entries == 0) return 0;
    DIR *dir = opendir(dir_path);
    if (!dir) return 0;

    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_entries) {
        if (!has_matching_ext(ent->d_name, exts, ext_count)) continue;
        char full[SD_PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0 || S_ISDIR(st.st_mode)) continue;
        snprintf(out_entries[count].name, sizeof(out_entries[count].name), "%s", ent->d_name);
        snprintf(out_entries[count].path, sizeof(out_entries[count].path), "%s", full);
        out_entries[count].size_bytes = (uint32_t)st.st_size;
        out_entries[count].is_dir = false;
        count++;
    }
    closedir(dir);

    if (count > 1) qsort(out_entries, count, sizeof(sd_file_entry_t), cmp_entries);
    return count;
}

size_t sd_storage_list_dir(const char *dir_path,
                           sd_file_entry_t *out_entries,
                           size_t max_entries)
{
    if (!s_mounted || !dir_path || !out_entries || max_entries == 0) return 0;
    DIR *dir = opendir(dir_path);
    if (!dir) return 0;

    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_entries) {
        if (ent->d_name[0] == '.') continue;
        if (strcasecmp(ent->d_name, "System Volume Information") == 0) continue;
        char full[SD_PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        snprintf(out_entries[count].name, sizeof(out_entries[count].name), "%s", ent->d_name);
        snprintf(out_entries[count].path, sizeof(out_entries[count].path), "%s", full);
        out_entries[count].is_dir = S_ISDIR(st.st_mode);
        out_entries[count].size_bytes = out_entries[count].is_dir ? 0 : (uint32_t)st.st_size;
        count++;
    }
    closedir(dir);

    if (count > 1) qsort(out_entries, count, sizeof(sd_file_entry_t), cmp_entries);
    return count;
}
