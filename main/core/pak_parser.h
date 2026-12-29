#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KO2_GROUPS          4   /* A=0, B=1, C=2, D=3 */
#define KO2_PADS_PER_GROUP  12  /* p01..p12 */
#define KO2_MAX_PATTERNS    16  /* 1-based patterns 1..15 */
#define KO2_MAX_EVENTS      256 /* EP-133 pattern max 255 events */
#define KO2_MAX_SECTIONS    8
#define KO2_MAX_SONGS       64

typedef struct {
    uint16_t tick;      /* 0 .. bars*384 - 1 (96 PPQN) */
    uint8_t pad;        /* 1..12 */
    uint8_t note;       /* MIDI pitch note (default 60) */
    uint8_t velocity;   /* 1..127 */
    uint16_t duration;  /* ticks */
} ko2_note_event_t;

typedef struct {
    uint8_t bars;
    uint16_t event_count;
    ko2_note_event_t events[KO2_MAX_EVENTS];
} ko2_pattern_t;

typedef struct {
    bool active;
    uint16_t slot;
    uint8_t midi_note;
    char name[24];
} ko2_pad_info_t;

typedef struct {
    uint8_t index;                 /* 1-based section index */
    char name[24];
    uint8_t patterns[KO2_GROUPS];  /* 1-based pattern idx per group (0 = empty) */
    uint8_t bars;
} ko2_section_t;

typedef struct {
    char title[48];
    char key[16];
    char vibe[32];
    char fx_name[12];
    char source_file[64];
    char source_path[128];
    uint8_t project_num;           /* 1..9 for EP-133 SysEx project switch */
    bool is_builtin;
    float bpm;
    float fx_x;
    float fx_y;
    ko2_pad_info_t pads[KO2_GROUPS][KO2_PADS_PER_GROUP];
    ko2_pattern_t patterns[KO2_GROUPS][KO2_MAX_PATTERNS];
    uint8_t section_count;
    ko2_section_t sections[KO2_MAX_SECTIONS];
    uint8_t song_order_len;
    uint8_t song_order[16];
} ko2_song_t;

typedef struct {
    ko2_song_t *songs[KO2_MAX_SONGS];
    size_t count;
} ko2_setlist_t;

/* Exact EP-133 physical keypad mapping (matches pak-parser.js PAD_META) */
uint8_t ko2_pad_to_midi_note(uint8_t group_idx, uint8_t pad_1_to_12);
bool ko2_midi_note_to_pad(uint8_t midi_note, uint8_t *out_group, uint8_t *out_pad);
const char *ko2_pad_key_label(uint8_t pad_1_to_12);

void ko2_setlist_init(ko2_setlist_t *list);
void ko2_setlist_free(ko2_setlist_t *list);

/**
 * Load all .ppak and .pak songs from BOTH `/sdcard/KO2/packs` and `/sdcard/KO2/backups`.
 * Falls back to built-in Berlin Electro starter songs if SD has none.
 */
size_t ko2_setlist_load_all(ko2_setlist_t *list);

/**
 * Parse a single .ppak or .pak archive file and append its non-empty projects to `list`.
 */
size_t ko2_parse_pak_file(const char *file_path, const char *file_name, ko2_setlist_t *list);

/**
 * Create a brand-new editable KO2 song project (Android "+ NEW" feature).
 * style: 0=Berlin 4x4, 1=Detroit Broken, 2=Acid, 3=Dub, 4=Breakbeat, 5=Blank
 */
ko2_song_t *ko2_song_create_new(const char *title, float bpm, uint8_t proj_num, int style);

/**
 * Save a ko2_song_t directly to SD card as an EP-133-compatible .ppak ZIP archive!
 */
esp_err_t ko2_save_song_ppak(const ko2_song_t *song, const char *dst_path);

#ifdef __cplusplus
}
#endif
