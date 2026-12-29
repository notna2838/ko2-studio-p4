#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SD_PATH_MAX 256
#define SD_NAME_MAX 128

typedef struct {
    char name[SD_NAME_MAX];
    char path[SD_PATH_MAX];
    uint32_t size_bytes;
    bool is_dir;
} sd_file_entry_t;

esp_err_t sd_storage_init(void);
esp_err_t sd_storage_remount(void);
esp_err_t sd_storage_format_fat32(void);
bool sd_storage_is_mounted(void);

const char *sd_storage_mount_point(void);
const char *sd_storage_ko2_dir(void);
const char *sd_storage_packs_dir(void);
const char *sd_storage_backups_dir(void);
const char *sd_storage_samples_dir(void);
const char *sd_storage_vj_dir(void);
const char *sd_storage_pictures_dir(void);
const char *sd_storage_videos_dir(void);
const char *sd_storage_notes_dir(void);
const char *sd_storage_music_dir(void);

bool sd_storage_get_space_mb(uint32_t *total_mb, uint32_t *free_mb);
esp_err_t sd_storage_mkdir_p(const char *abs_path);
esp_err_t sd_storage_delete(const char *abs_path);

/**
 * Scan directory for files matching `exts` (files only, sorted alphabetically).
 */
size_t sd_storage_scan_dir(const char *dir_path,
                           const char *const *exts,
                           size_t ext_count,
                           sd_file_entry_t *out_entries,
                           size_t max_entries);

/**
 * List both subdirectories (first) and files (second) inside `dir_path`.
 */
size_t sd_storage_list_dir(const char *dir_path,
                           sd_file_entry_t *out_entries,
                           size_t max_entries);

#ifdef __cplusplus
}
#endif
