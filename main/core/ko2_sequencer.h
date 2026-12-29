#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "pak_parser.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KO2_PERF_LOOP = 0,
    KO2_PERF_AUTOFLOW = 1,
} ko2_perf_mode_t;

typedef enum {
    KO2_MORPH_ORIGINAL = 0,
    KO2_MORPH_BERLIN_TECHNO,
    KO2_MORPH_DETROIT_ELECTRO,
    KO2_MORPH_ACID_ELECTRO,
    KO2_MORPH_DUB_TECHNO,
    KO2_MORPH_BREAKBEAT,
} ko2_genre_morph_t;

typedef enum {
    KO2_MACRO_KICK_DROP = 0,
    KO2_MACRO_CLAP_ROLL,
    KO2_MACRO_STUTTER,
    KO2_MACRO_BREAK,
    KO2_MACRO_COUNT
} ko2_macro_t;

typedef struct {
    bool is_playing;
    float bpm;
    uint8_t swing_ticks;       /* 0..12 */
    ko2_perf_mode_t perf_mode;
    uint8_t quantize_bars;     /* 1 or 4 */
    bool sysex_auto_switch;
    bool send_midi_clock;

    uint32_t setlist_gen;                /* increments when setlist reloads/changes */
    int active_song_idx;
    uint8_t active_section;              /* 1-based */
    uint8_t lane_section[KO2_GROUPS];    /* 1-based per lane */
    uint8_t queued_section;              /* 0 = none */
    uint8_t queued_lane[KO2_GROUPS];     /* 0 = none */

    bool muted[KO2_GROUPS];
    bool soloed[KO2_GROUPS];
    float energy[KO2_GROUPS];            /* 0.2..1.4 */
    bool macros[KO2_MACRO_COUNT];

    float fx_x;                          /* 0..1 -> CC 12 */
    float fx_y;                          /* 0..1 -> CC 13 */
    ko2_genre_morph_t active_morph;

    uint8_t cur_bar;                     /* 1..4 */
    uint8_t cur_beat;                    /* 1..4 */
    uint8_t cur_step16;                  /* 1..16 */
    float phrase_progress;               /* 0..1 */
    uint8_t cycle_bars;

    uint32_t pad_flash_ms[KO2_GROUPS][KO2_PADS_PER_GROUP];
} ko2_seq_snapshot_t;

void ko2_seq_init(void);
void ko2_seq_rescan_setlist(void);
/**
 * Load ONLY the projects (P01..P09) from a specific .pak/.ppak file into the active Setlist
 * so song selection matches 1-to-1 with what is flashed on the EP-133 hardware!
 */
size_t ko2_seq_load_pak_file(const char *pak_path);
void ko2_seq_set_active_song_slot(uint8_t project_slot);
void ko2_seq_get_active_pack_label(char *out, size_t out_len);
bool ko2_seq_is_playing(void);

typedef struct {
    char title[48];
    char key[16];
    char fx_name[16];
    char source_path[128];
    uint8_t project_num;
    bool is_builtin;
    float bpm;
    uint8_t section_count;
    char section_names[4][24];
    bool pad_active[KO2_GROUPS][KO2_PADS_PER_GROUP];
    char pad_names[KO2_GROUPS][KO2_PADS_PER_GROUP][16];
} ko2_song_info_t;

size_t ko2_seq_get_song_count(void);
bool ko2_seq_get_song_info(size_t idx, ko2_song_info_t *out);
bool ko2_seq_get_active_song_info(ko2_song_info_t *out);
const ko2_song_t *ko2_seq_get_song(size_t idx);
const ko2_song_t *ko2_seq_get_active_song(void);

void ko2_seq_select_song(int idx);
void ko2_seq_start(void);
void ko2_seq_stop(void);
void ko2_seq_toggle_play(void);

void ko2_seq_set_bpm(float bpm);
void ko2_seq_tap_tempo(void);
void ko2_seq_set_swing(uint8_t swing_ticks);
void ko2_seq_set_perf_mode(ko2_perf_mode_t mode);
void ko2_seq_set_quantize_bars(uint8_t bars);
void ko2_seq_set_sysex_auto(bool enabled);

void ko2_seq_cue_section(uint8_t sec_1_based);
void ko2_seq_cue_lane(uint8_t group_idx, uint8_t sec_1_based);

void ko2_seq_toggle_mute(uint8_t group_idx);
void ko2_seq_toggle_solo(uint8_t group_idx);
void ko2_seq_cycle_energy(uint8_t group_idx);
void ko2_seq_set_macro(ko2_macro_t macro, bool active);
void ko2_seq_set_fx_xy(float x, float y);
void ko2_seq_morph_genre(ko2_genre_morph_t genre);

void ko2_seq_fire_manual_pad(uint8_t group_idx, uint8_t pad_1_to_12, uint8_t velocity);
void ko2_seq_panic(void);

/* --- Android Project Loops Composer & Strudel Euclidean Extensions --- */
bool ko2_seq_get_step_hit(uint8_t sec_1_4, uint8_t grp_0_3, uint8_t bar_0_3, uint8_t pad_1_12, uint8_t step_0_15);
bool ko2_seq_toggle_step_hit(uint8_t sec_1_4, uint8_t grp_0_3, uint8_t bar_0_3, uint8_t pad_1_12, uint8_t step_0_15);
void ko2_seq_copy_bar1_to_all(uint8_t sec_1_4, uint8_t grp_0_3);
void ko2_seq_clear_bar(uint8_t sec_1_4, uint8_t grp_0_3, uint8_t bar_0_3);

void ko2_seq_apply_euclidean(uint8_t sec_1_4,
                             uint8_t kick_k, uint8_t clap_k, uint8_t hat_k,
                             uint8_t bass_k, uint8_t synth_k, uint8_t rot);
void ko2_seq_apply_strudel_preset(uint8_t sec_1_4, int preset_id);

int ko2_seq_create_new_song(const char *title, float bpm, uint8_t proj_num, int style);
esp_err_t ko2_seq_save_active_song_to_sd(char *out_path, size_t out_len);

void ko2_seq_get_snapshot(ko2_seq_snapshot_t *out);

#ifdef __cplusplus
}
#endif
