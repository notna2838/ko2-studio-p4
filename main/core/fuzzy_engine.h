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
    FUZZY_STYLE_BERLIN = 0,
    FUZZY_STYLE_DETROIT,
    FUZZY_STYLE_ACID303,
    FUZZY_STYLE_DUB,
    FUZZY_STYLE_SCHRANZ,
    FUZZY_STYLE_MINIMAL,
    FUZZY_STYLE_COUNT
} fuzzy_style_t;

typedef struct {
    bool is_playing;
    fuzzy_style_t style;
    float bpm;
    float energy;       /* X: 0..1 */
    float chaos;        /* Y: 0..1 */
    float density;      /* 0..1 */
    float acid;         /* 0..1 */
    uint8_t swing;      /* 0..12 ticks */
    bool muted[KO2_GROUPS];
    bool build_active;
    bool hold_roll;
    bool hold_kick_drop;
    bool auto_evolve;
    bool send_fx_cc;
    uint8_t cur_bar;    /* 1..4 */
    uint8_t cur_beat;   /* 1..4 */
    uint8_t cur_step16; /* 1..16 */
    uint8_t last_note;
    uint8_t last_vel;
    uint32_t tx_notes;
    uint32_t grp_flash_ms[KO2_GROUPS];
    uint32_t seed;
} fuzzy_snapshot_t;

void fuzzy_engine_init(void);
void fuzzy_engine_start(void);
void fuzzy_engine_stop(void);
void fuzzy_engine_toggle_play(void);
bool fuzzy_engine_is_playing(void);

void fuzzy_engine_set_style(fuzzy_style_t style);
void fuzzy_engine_set_bpm(float bpm);
void fuzzy_engine_tap_tempo(void);
void fuzzy_engine_set_xy(float energy, float chaos);
void fuzzy_engine_set_density(float density);
void fuzzy_engine_set_acid(float acid);
void fuzzy_engine_set_swing(uint8_t swing);
void fuzzy_engine_toggle_mute(uint8_t grp);
void fuzzy_engine_trigger_group(uint8_t grp);
void fuzzy_engine_release_group(uint8_t grp);
void fuzzy_engine_toggle_evolve(void);
void fuzzy_engine_toggle_fx_cc(void);
void fuzzy_engine_trigger_build(void);
void fuzzy_engine_set_roll(bool active);
void fuzzy_engine_set_kick_drop(bool active);
void fuzzy_engine_mutate(void);

/**
 * Freeze the current 4-bar fuzzy groove into a valid EP-133 .ppak on SD (/KO2/packs/)
 * and rescan KO2 // LIVE setlist.
 */
esp_err_t fuzzy_engine_save_ppak(char *out_path, size_t out_len);

void fuzzy_engine_get_snapshot(fuzzy_snapshot_t *out);

#ifdef __cplusplus
}
#endif
