#include "fuzzy_engine.h"
#include "ko2_sequencer.h"
#include "sd_storage.h"
#include "usb_midi_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "fuzzy_eng";

#define F_PPQN           96U
#define F_TICKS_PER_BAR  384U
#define F_TICKS_PER_16TH 24U
#define F_MAX_OFFS       20

typedef struct {
    bool active;
    uint8_t note;
    int64_t off_us;
} f_note_off_t;

static SemaphoreHandle_t s_mux = NULL;
static esp_timer_handle_t s_timer = NULL;
static fuzzy_snapshot_t s_st;
static uint32_t s_tick = 0;
static uint32_t s_build_ticks_left = 0;
static uint8_t s_trig_rr[KO2_GROUPS] = { 0 };
static uint8_t s_trig_last_note[KO2_GROUPS] = { 0 };
static int64_t s_last_tap_us = 0;
static f_note_off_t s_offs[F_MAX_OFFS];
static ko2_pattern_t *s_cap_pats = NULL; /* 4 groups captured over 4 bars in PSRAM */
static bool s_inited = false;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

/* Deterministic fast hash PRNG (0..1) for musical repeatable + mutatable fuzzy rules */
static float hash01(uint32_t seed, uint32_t a, uint32_t b)
{
    uint32_t h = seed ^ (a * 0x9E3779B1U) ^ (b * 0x85EBCA77U);
    h ^= h >> 15;
    h *= 0x2C1B3C6DU;
    h ^= h >> 12;
    return (float)(h & 0xFFFFU) / 65535.0f;
}

/* Triangular fuzzy membership function */
static float mf_tri(float x, float a, float b, float c)
{
    if (x <= a || x >= c) return 0.0f;
    if (x < b) return (b > a) ? (x - a) / (b - a) : 1.0f;
    return (c > b) ? (c - x) / (c - b) : 1.0f;
}

static void sched_off_locked(uint8_t note, int64_t off_us)
{
    for (int i = 0; i < F_MAX_OFFS; i++) {
        if (!s_offs[i].active) {
            s_offs[i].active = true;
            s_offs[i].note = note;
            s_offs[i].off_us = off_us;
            return;
        }
    }
}

static void flush_offs_locked(int64_t now_us)
{
    uint8_t ch = usb_midi_get_target_channel();
    for (int i = 0; i < F_MAX_OFFS; i++) {
        if (s_offs[i].active && now_us >= s_offs[i].off_us) {
            uint8_t n = s_offs[i].note;
            s_offs[i].active = false;
            usb_midi_send_note_off(ch, n);
        }
    }
}

static void record_cap_locked(uint8_t g, uint16_t tick4bar, uint8_t pad, uint8_t vel)
{
    if (!s_cap_pats || g >= KO2_GROUPS) return;
    ko2_pattern_t *p = &s_cap_pats[g];
    if (tick4bar == 0 && p->event_count > 120) {
        p->event_count = 0; /* Keep capture fresh on bar 1 wrap */
    }
    if (p->event_count >= KO2_MAX_EVENTS) return;
    ko2_note_event_t *ev = &p->events[p->event_count++];
    ev->tick = tick4bar;
    ev->pad = pad;
    ev->note = 60;
    ev->velocity = vel;
    ev->duration = 18;
}

static void fire_fuzzy_hit_locked(uint8_t g, uint8_t pad, uint8_t vel, uint16_t tick4bar, int64_t now_us)
{
    if (g >= KO2_GROUPS || s_st.muted[g]) return;
    if (vel < 12) vel = 12;
    if (vel > 127) vel = 127;

    uint8_t note = ko2_pad_to_midi_note(g, pad);
    usb_midi_send_note_on(usb_midi_get_target_channel(), note, vel);
    sched_off_locked(note, now_us + 70000LL);
    s_st.grp_flash_ms[g] = now_ms();
    s_st.last_note = note;
    s_st.last_vel = vel;
    s_st.tx_notes++;
    record_cap_locked(g, tick4bar, pad, vel);

    usb_midi_event_t evt = {
        .type = MIDI_EVT_NOTE_ON,
        .port_idx = 0,
        .channel = 0,
        .data1 = note,
        .data2 = vel,
        .timestamp_ms = now_ms(),
    };
    usb_midi_emit_internal_event(&evt);
}

static void restart_timer_locked(void)
{
    if (!s_timer) return;
    esp_timer_stop(s_timer);
    if (!s_st.is_playing) return;
    uint64_t us = (uint64_t)(60000000.0 / ((double)s_st.bpm * (double)F_PPQN));
    if (us < 1500) us = 1500;
    esp_timer_start_periodic(s_timer, us);
}

static void fuzzy_eval_step_locked(uint8_t bar0, uint8_t step16, uint16_t tick4bar, int64_t now_us)
{
    float e = s_st.energy;
    float c = s_st.chaos;
    float d = s_st.density;
    float ac = s_st.acid;
    fuzzy_style_t sty = s_st.style;

    /* Fuzzy membership variables */
    float e_high = mf_tri(e, 0.45f, 1.0f, 1.5f);
    float c_high = mf_tri(c, 0.35f, 1.0f, 1.5f);
    float b_prog = 0.0f;
    if (s_st.build_active && s_build_ticks_left > 0) {
        b_prog = 1.0f - ((float)s_build_ticks_left / (float)(4U * F_TICKS_PER_BAR));
        e = fminf(1.0f, e + b_prog * 0.35f);
    }

    bool is_fill_bar = (bar0 == 3 && step16 >= 12);
    float rnd_k = hash01(s_st.seed, step16, bar0 * 17U + 1U);
    float rnd_s = hash01(s_st.seed, step16, bar0 * 29U + 2U);
    float rnd_h = hash01(s_st.seed, step16, bar0 * 41U + 3U);
    float rnd_b = hash01(s_st.seed, step16, bar0 * 53U + 4U);
    float rnd_a = hash01(s_st.seed, step16, bar0 * 67U + 5U);
    float rnd_d = hash01(s_st.seed, step16, bar0 * 83U + 6U);

    /* ===== GROUP A: DRUMS ===== */
    bool kick_ok = !s_st.hold_kick_drop && !(s_st.build_active && b_prog > 0.72f);
    if (kick_ok) {
        float p_kick = 0.0f;
        if (sty == FUZZY_STYLE_DETROIT) {
            if (step16 == 0 || step16 == 6 || step16 == 10) p_kick = 0.96f;
            else if (step16 == 13 && (bar0 & 1)) p_kick = 0.65f * e + 0.3f * c;
            else p_kick = 0.18f * c_high * d;
        } else if (sty == FUZZY_STYLE_SCHRANZ) {
            if ((step16 % 4) == 0) p_kick = 0.99f;
            else if ((step16 % 4) == 3) p_kick = 0.62f * e + 0.34f * d;
            else if (step16 == 14) p_kick = 0.55f * c;
        } else if (sty == FUZZY_STYLE_DUB) {
            if (step16 == 0 || step16 == 8) p_kick = 0.95f;
            else if (step16 == 10 && e > 0.5f) p_kick = 0.55f * e;
            else if ((step16 % 4) == 0 && e > 0.72f) p_kick = 0.70f;
        } else if (sty == FUZZY_STYLE_MINIMAL) {
            if (step16 == 0 || step16 == 4 || step16 == 8 || step16 == 12) p_kick = 0.55f + 0.42f * e;
            else if (step16 == 14 && (bar0 & 1)) p_kick = 0.40f * c;
        } else {
            /* 4x4 Berlin / Acid303 */
            if ((step16 % 4) == 0) p_kick = 0.98f;
            else if (step16 == 14 && (bar0 == 3)) p_kick = 0.60f * c + 0.35f * e_high;
            else p_kick = 0.16f * c_high * d;
        }
        if (rnd_k < p_kick) {
            uint8_t kpad = (rnd_k < 0.25f * c) ? 11 : 10;
            uint8_t kvel = (uint8_t)(106 + (int)(e * 20.0f) - ((step16 % 4) ? 12 : 0));
            fire_fuzzy_hit_locked(0, kpad, kvel, tick4bar, now_us);
        }
    }

    /* Clap / Snare + Build Risers + Bar-4 Fills */
    float p_clap = 0.0f;
    if (s_st.build_active) {
        if (b_prog > 0.65f) p_clap = 0.98f;
        else if (b_prog > 0.35f && (step16 % 2) == 0) p_clap = 0.95f;
        else if ((step16 % 4) == 0) p_clap = 0.90f;
    } else if (step16 == 4 || step16 == 12) {
        p_clap = (sty == FUZZY_STYLE_DUB) ? (step16 == 12 ? 0.85f : 0.20f * e) : (0.58f + 0.42f * e);
    } else if (is_fill_bar && (step16 >= 12)) {
        p_clap = 0.45f + 0.50f * c;
    } else if (sty == FUZZY_STYLE_SCHRANZ && (step16 % 4) == 2) {
        p_clap = 0.72f * d;
    } else {
        p_clap = 0.16f * c_high * d;
    }
    if (rnd_s < p_clap) {
        uint8_t spad = (is_fill_bar || (step16 % 4) != 0) ? ((rnd_s < 0.35f * c) ? 9 : 8) : 7;
        uint8_t svel = (uint8_t)(94 + (int)(e * 30.0f));
        fire_fuzzy_hit_locked(0, spad, svel, tick4bar, now_us);
    }

    /* Hi-Hats & Perc (chaos unlocks top-row perc pads 1..3 too!) */
    float p_hat = 0.0f;
    if ((step16 % 4) == 2) p_hat = 0.42f + 0.56f * fmaxf(e, d);
    else if ((step16 % 2) == 0) p_hat = 0.22f + 0.70f * d;
    else p_hat = 0.12f + 0.66f * d * (0.4f + 0.6f * e) + 0.24f * c;
    if (rnd_h < p_hat) {
        uint8_t hpad;
        if (c > 0.55f && rnd_h < 0.22f * c) hpad = (uint8_t)(1 + ((step16 + bar0) % 3)); /* p01..p03 perc/tom/crash */
        else hpad = ((step16 % 4) == 2 && e > 0.45f) ? 4 : ((step16 & 1) ? 5 : 6);
        uint8_t hvel = (uint8_t)(66 + (int)(e * 38.0f) + (((step16 % 4) == 2) ? 16 : 0));
        fire_fuzzy_hit_locked(0, hpad, hvel, tick4bar, now_us);
    }

    /* ===== GROUP B: BASS (Drives GTA6 Supercars when Car Note = 48!) ===== */
    if (!s_st.hold_kick_drop) {
        float p_bass = 0.0f;
        if (step16 == 0 || step16 == 6 || step16 == 10) p_bass = 0.42f + 0.55f * e;
        else if ((step16 % 4) == 2) p_bass = 0.35f + 0.52f * d;
        else if (sty == FUZZY_STYLE_ACID303 || sty == FUZZY_STYLE_BERLIN) p_bass = 0.22f + 0.52f * d * e;
        else p_bass = 0.16f * c;
        if (rnd_b < p_bass) {
            static const uint8_t BASS_PADS[8] = { 10, 10, 11, 12, 7, 8, 9, 4 };
            uint8_t bpad = BASS_PADS[(uint32_t)(rnd_b * 100.0f + step16 + (int)(c * 7.0f)) % 8];
            uint8_t bvel = (uint8_t)(90 + (int)(e * 34.0f));
            fire_fuzzy_hit_locked(1, bpad, bvel, tick4bar, now_us);
        }
    }

    /* ===== GROUP C: ACID / SYNTH STABS ===== */
    float p_acid = ac * (0.30f + 0.54f * e + 0.28f * c);
    if (sty == FUZZY_STYLE_ACID303) p_acid = fminf(0.95f, p_acid * 1.50f);
    if (sty == FUZZY_STYLE_DUB && (step16 != 3 && step16 != 11)) p_acid *= 0.30f;
    if (rnd_a < p_acid) {
        uint8_t apad = (uint8_t)(4 + ((step16 + bar0 + (uint32_t)(rnd_a * 29.0f)) % 9)); /* p04..p12 */
        uint8_t avel = (uint8_t)(84 + (int)(ac * 40.0f));
        fire_fuzzy_hit_locked(2, apad, avel, tick4bar, now_us);
    }

    /* ===== GROUP D: ATMOS / FX TEXTURE ===== */
    if ((bar0 == 0 && step16 == 0) || (s_st.build_active && step16 == 0) || (rnd_d < 0.12f * c_high + 0.08f * e_high)) {
        uint8_t dpad = (uint8_t)(7 + ((bar0 * 3 + step16) % 6));
        fire_fuzzy_hit_locked(3, dpad, (uint8_t)(82 + (int)(e * 35.0f)), tick4bar, now_us);
    }

    /* Live FX modulation on EP-133 Master FX (CC12/CC13) during build or high acid */
    if (s_st.build_active) {
        uint8_t cc_val = (uint8_t)(40 + (int)(b_prog * 85.0f));
        usb_midi_send_cc(0, 12, cc_val);
        usb_midi_send_cc(0, 13, (uint8_t)(30 + (int)(b_prog * 90.0f)));
    } else if (s_st.send_fx_cc && (step16 % 4) == 0 && (sty == FUZZY_STYLE_ACID303 || sty == FUZZY_STYLE_DUB)) {
        float lfo = 0.5f + 0.5f * sinf((float)(bar0 * 16 + step16) * 0.1963f);
        uint8_t cx = (uint8_t)(24 + (int)(ac * 72.0f * lfo + e * 24.0f));
        uint8_t cy = (uint8_t)(20 + (int)(c * 88.0f * (1.0f - lfo * 0.4f)));
        if (cx > 127) cx = 127;
        if (cy > 127) cy = 127;
        usb_midi_send_cc(0, 12, cx);
        usb_midi_send_cc(0, 13, cy);
    }
}

static void fuzzy_tick_cb(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_mux, 0) != pdTRUE) return;
    if (!s_st.is_playing) { xSemaphoreGive(s_mux); return; }

    int64_t now_us = esp_timer_get_time();
    flush_offs_locked(now_us);

    if ((s_tick % 4U) == 0) usb_midi_send_clock();

    uint32_t cycle_ticks = 4U * F_TICKS_PER_BAR;
    uint32_t t4 = s_tick % cycle_ticks;
    uint8_t bar0 = (uint8_t)(t4 / F_TICKS_PER_BAR);
    uint32_t in_bar = t4 % F_TICKS_PER_BAR;

    if ((s_tick % F_TICKS_PER_16TH) == 0) {
        s_st.cur_bar = (uint8_t)(bar0 + 1);
        s_st.cur_beat = (uint8_t)((in_bar / F_PPQN) + 1);
        s_st.cur_step16 = (uint8_t)((in_bar / F_TICKS_PER_16TH) + 1);
    }

    /* Momentary snare/clap roll at 32nd notes */
    if (s_st.hold_roll && (s_tick % 12U) == 0) {
        bool strong = (s_tick % 24U) == 0;
        fire_fuzzy_hit_locked(0, strong ? 7 : 8, strong ? 120 : 86, (uint16_t)t4, now_us);
    }

    /* Swing-aware 16th evaluation */
    uint32_t mod48 = in_bar % 48U;
    bool eval_even = (mod48 == 0);
    bool eval_odd  = (mod48 == (uint32_t)(24U + s_st.swing));
    if (eval_even || eval_odd) {
        uint8_t step16 = (uint8_t)((in_bar / 48U) * 2U + (eval_odd ? 1U : 0U));
        if (step16 < 16) {
            fuzzy_eval_step_locked(bar0, step16, (uint16_t)t4, now_us);
        }
    }

    if (s_st.build_active) {
        if (s_build_ticks_left > 0) s_build_ticks_left--;
        if (s_build_ticks_left == 0) {
            s_st.build_active = false;
            usb_midi_send_cc(0, 12, 50);
            usb_midi_send_cc(0, 13, 35);
        }
    }

    s_tick = (s_tick + 1U) % cycle_ticks;
    if (s_tick == 0 && s_st.auto_evolve) {
        /* Evolve groove seed cleanly on every 4-bar phrase boundary so music keeps varying! */
        s_st.seed = (s_st.seed * 1664525U) + 1013904223U;
    }
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_init(void)
{
    if (s_inited) return;
    s_mux = xSemaphoreCreateMutex();
    s_cap_pats = (ko2_pattern_t *)heap_caps_calloc(KO2_GROUPS, sizeof(ko2_pattern_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    memset(&s_st, 0, sizeof(s_st));
    s_st.style = FUZZY_STYLE_BERLIN;
    s_st.bpm = 136.0f;
    s_st.energy = 0.68f;
    s_st.chaos = 0.35f;
    s_st.density = 0.64f;
    s_st.acid = 0.52f;
    s_st.swing = 2;
    s_st.auto_evolve = true;
    s_st.send_fx_cc = true;
    s_st.cur_bar = 1;
    s_st.cur_beat = 1;
    s_st.cur_step16 = 1;
    s_st.seed = 0xC02F0221U;

    esp_timer_create_args_t ta = {
        .callback = fuzzy_tick_cb,
        .name = "fuzzy_tick",
        .dispatch_method = ESP_TIMER_TASK,
    };
    ESP_ERROR_CHECK(esp_timer_create(&ta, &s_timer));
    s_inited = true;
}

void fuzzy_engine_start(void)
{
    fuzzy_engine_init();
    /* Mutually exclusive with KO2 // LIVE sequencer */
    if (ko2_seq_is_playing()) ko2_seq_stop();

    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_st.is_playing) {
        s_st.is_playing = true;
        s_tick = 0;
        if (s_cap_pats) memset(s_cap_pats, 0, KO2_GROUPS * sizeof(ko2_pattern_t));
        /* IMPORTANT: Send STOP (0xFC), NOT START (0xFA), so EP-133 stops its own internal pattern
         * and plays ONLY our live Fuzzy Techno generative MIDI notes! */
        usb_midi_send_stop();
        restart_timer_locked();
    }
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_stop(void)
{
    if (!s_inited) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_st.is_playing) {
        s_st.is_playing = false;
        s_st.build_active = false;
        esp_timer_stop(s_timer);
        memset(s_offs, 0, sizeof(s_offs));
        usb_midi_send_all_notes_off();
    }
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_toggle_play(void) { if (fuzzy_engine_is_playing()) fuzzy_engine_stop(); else fuzzy_engine_start(); }
bool fuzzy_engine_is_playing(void) { return s_inited && s_st.is_playing; }

void fuzzy_engine_set_style(fuzzy_style_t style)
{
    if (style >= FUZZY_STYLE_COUNT) return;
    static const float DEF_BPM[FUZZY_STYLE_COUNT] = { 136.0f, 140.0f, 142.0f, 124.0f, 150.0f, 128.0f };
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.style = style;
    s_st.bpm = DEF_BPM[style];
    if (s_st.is_playing) restart_timer_locked();
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_set_bpm(float bpm)
{
    if (bpm < 80.0f) bpm = 80.0f;
    if (bpm > 180.0f) bpm = 180.0f;
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.bpm = roundf(bpm);
    if (s_st.is_playing) restart_timer_locked();
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_tap_tempo(void)
{
    int64_t now = esp_timer_get_time();
    if (s_last_tap_us > 0) {
        int64_t diff = now - s_last_tap_us;
        if (diff > 280000LL && diff < 1000000LL) fuzzy_engine_set_bpm(60000000.0f / (float)diff);
    }
    s_last_tap_us = now;
}

void fuzzy_engine_set_xy(float energy, float chaos)
{
    if (energy < 0.0f) energy = 0.0f;
    if (energy > 1.0f) energy = 1.0f;
    if (chaos < 0.0f) chaos = 0.0f;
    if (chaos > 1.0f) chaos = 1.0f;
    fuzzy_engine_init();
    bool send_cc = false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.energy = energy;
    s_st.chaos = chaos;
    send_cc = s_st.send_fx_cc;
    xSemaphoreGive(s_mux);

    /* Immediately sweep EP-133 Master FX X/Y (CC12 & CC13) so dragging XY is audibly dramatic! */
    if (send_cc) {
        usb_midi_send_cc(0, 12, (uint8_t)roundf(energy * 127.0f));
        usb_midi_send_cc(0, 13, (uint8_t)roundf(chaos * 127.0f));
    }
}

void fuzzy_engine_set_density(float density)
{
    if (density < 0.0f) density = 0.0f;
    if (density > 1.0f) density = 1.0f;
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.density = density;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_set_acid(float acid)
{
    if (acid < 0.0f) acid = 0.0f;
    if (acid > 1.0f) acid = 1.0f;
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.acid = acid;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_set_swing(uint8_t swing)
{
    if (swing > 12) swing = 12;
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.swing = swing;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_toggle_mute(uint8_t grp)
{
    if (grp >= KO2_GROUPS) return;
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.muted[grp] = !s_st.muted[grp];
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_trigger_group(uint8_t grp)
{
    if (grp >= KO2_GROUPS) return;
    fuzzy_engine_init();
    /* Cycle musical showcase pads for each group so tapping DRUMS/BASS/ACID/ATMOS ALWAYS plays live sound! */
    static const uint8_t HIT_PADS[KO2_GROUPS][4] = {
        { 10, 7, 4, 11 }, /* Group A: Kick, Clap, Open Hat, Sub Kick */
        { 10, 11, 12, 7 },/* Group B: Bass notes */
        { 10, 7, 8, 9 },  /* Group C: Synth / Acid stabs */
        { 10, 11, 7, 8 }, /* Group D: Atmos / FX */
    };
    uint8_t ch = usb_midi_get_target_channel();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    uint8_t pad = HIT_PADS[grp][s_trig_rr[grp]++ & 3U];
    uint8_t note = ko2_pad_to_midi_note(grp, pad);
    s_trig_last_note[grp] = note;
    int64_t now_us = esp_timer_get_time();
    usb_midi_send_note_on(ch, note, 122);
    if (s_st.is_playing) sched_off_locked(note, now_us + 90000LL);
    s_st.grp_flash_ms[grp] = now_ms();
    s_st.last_note = note;
    s_st.last_vel = 122;
    s_st.tx_notes++;
    xSemaphoreGive(s_mux);

    ESP_LOGI(TAG, "Fuzzy manual trigger grp=%u pad=%u -> ch=%u note=%u", (unsigned)grp, (unsigned)pad, (unsigned)(ch + 1), (unsigned)note);

    usb_midi_event_t evt = {
        .type = MIDI_EVT_NOTE_ON,
        .port_idx = 0,
        .channel = 0,
        .data1 = note,
        .data2 = 122,
        .timestamp_ms = now_ms(),
    };
    usb_midi_emit_internal_event(&evt);
}

void fuzzy_engine_release_group(uint8_t grp)
{
    if (grp >= KO2_GROUPS || !s_inited) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    uint8_t note = s_trig_last_note[grp];
    s_trig_last_note[grp] = 0;
    xSemaphoreGive(s_mux);
    if (note > 0) usb_midi_send_note_off(usb_midi_get_target_channel(), note);
}

void fuzzy_engine_toggle_evolve(void)
{
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.auto_evolve = !s_st.auto_evolve;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_toggle_fx_cc(void)
{
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.send_fx_cc = !s_st.send_fx_cc;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_trigger_build(void)
{
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.build_active = true;
    s_build_ticks_left = 4U * F_TICKS_PER_BAR;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_set_roll(bool active)
{
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.hold_roll = active;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_set_kick_drop(bool active)
{
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.hold_kick_drop = active;
    xSemaphoreGive(s_mux);
}

void fuzzy_engine_mutate(void)
{
    fuzzy_engine_init();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.seed = (s_st.seed * 1664525U) + 1013904223U + (uint32_t)esp_timer_get_time();
    if (s_cap_pats) memset(s_cap_pats, 0, KO2_GROUPS * sizeof(ko2_pattern_t));
    xSemaphoreGive(s_mux);
}

esp_err_t fuzzy_engine_save_ppak(char *out_path, size_t out_len)
{
    if (!sd_storage_is_mounted()) return ESP_ERR_INVALID_STATE;
    fuzzy_engine_init();

    static const char *SNAMES[FUZZY_STYLE_COUNT] = { "Berlin", "Detroit", "Acid303", "Dub", "Schranz", "Minimal" };
    char path[SD_PATH_MAX] = { 0 };
    int idx = 1;
    for (; idx < 1000; idx++) {
        snprintf(path, sizeof(path), "%s/Fuzzy_%s_%03d.ppak", sd_storage_packs_dir(), SNAMES[s_st.style % FUZZY_STYLE_COUNT], idx);
        struct stat st;
        if (stat(path, &st) != 0) break;
    }

    char title[48];
    snprintf(title, sizeof(title), "Fuzzy %s #%d", SNAMES[s_st.style % FUZZY_STYLE_COUNT], idx);
    ko2_song_t *song = ko2_song_create_new(title, s_st.bpm, 5, (int)s_st.style % 5);
    if (!song) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_cap_pats) {
        for (int g = 0; g < KO2_GROUPS; g++) {
            if (s_cap_pats[g].event_count > 0) {
                song->patterns[g][1] = s_cap_pats[g];
                song->patterns[g][1].bars = 4;
                song->patterns[g][2] = s_cap_pats[g];
                song->patterns[g][2].bars = 4;
            }
        }
    }
    xSemaphoreGive(s_mux);

    esp_err_t err = ko2_save_song_ppak(song, path);
    free(song);
    if (err == ESP_OK) {
        if (out_path && out_len > 0) snprintf(out_path, out_len, "%s", path);
        ko2_seq_rescan_setlist();
        ESP_LOGI(TAG, "Captured Fuzzy Techno groove -> %s", path);
    }
    return err;
}

void fuzzy_engine_get_snapshot(fuzzy_snapshot_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_inited || !s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_mux);
}
