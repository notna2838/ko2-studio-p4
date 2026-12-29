#include "ko2_sequencer.h"
#include "usb_midi_host.h"

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "ko2_seq";

#define PPQN            96
#define TICKS_PER_BAR   384
#define TICKS_PER_16TH  24
#define MAX_PENDING_OFF 24

typedef struct {
    bool active;
    uint8_t note;
    int64_t off_us;
} pending_note_off_t;

static SemaphoreHandle_t s_mux = NULL;
static esp_timer_handle_t s_tick_timer = NULL;
static ko2_setlist_t s_setlist;
static ko2_pattern_t s_orig_group_a[KO2_MAX_PATTERNS];
static bool s_has_orig_a = false;

static ko2_seq_snapshot_t s_st;
static uint32_t s_tick = 0;
static uint8_t s_song_order_pos = 0;
static int64_t s_last_tap_us = 0;
static pending_note_off_t s_offs[MAX_PENDING_OFF];
static bool s_initialized = false;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static ko2_song_t *active_song_locked(void)
{
    if (s_st.active_song_idx < 0 || (size_t)s_st.active_song_idx >= s_setlist.count) {
        return NULL;
    }
    return s_setlist.songs[s_st.active_song_idx];
}

static const ko2_section_t *find_section_locked(const ko2_song_t *song, uint8_t sec_idx)
{
    if (!song || song->section_count == 0) return NULL;
    for (int i = 0; i < song->section_count; i++) {
        if (song->sections[i].index == sec_idx) return &song->sections[i];
    }
    return &song->sections[0];
}

static uint8_t get_cycle_bars_locked(const ko2_song_t *song)
{
    const ko2_section_t *sec = find_section_locked(song, s_st.active_section);
    return (sec && sec->bars >= 1) ? sec->bars : 4;
}

static bool is_lane_audible_locked(uint8_t g)
{
    if (s_st.macros[KO2_MACRO_BREAK] && (g == 0 || g == 1)) return false;
    bool any_solo = false;
    for (int i = 0; i < KO2_GROUPS; i++) {
        if (s_st.soloed[i]) { any_solo = true; break; }
    }
    if (any_solo) return s_st.soloed[g];
    return !s_st.muted[g];
}

static void schedule_note_off_locked(uint8_t note, int64_t off_us)
{
    for (int i = 0; i < MAX_PENDING_OFF; i++) {
        if (!s_offs[i].active) {
            s_offs[i].active = true;
            s_offs[i].note = note;
            s_offs[i].off_us = off_us;
            return;
        }
    }
}

static void flush_due_note_offs_locked(int64_t now_us)
{
    for (int i = 0; i < MAX_PENDING_OFF; i++) {
        if (s_offs[i].active && now_us >= s_offs[i].off_us) {
            uint8_t n = s_offs[i].note;
            s_offs[i].active = false;
            usb_midi_send_note_off(0, n);
        }
    }
}

static void trigger_hit_locked(uint8_t g, uint8_t pad_1_12, uint8_t vel, int64_t now_us)
{
    uint8_t midi_note = ko2_pad_to_midi_note(g, pad_1_12);
    usb_midi_send_note_on(0, midi_note, vel);
    schedule_note_off_locked(midi_note, now_us + 75000LL);

    if (g < KO2_GROUPS && pad_1_12 >= 1 && pad_1_12 <= 12) {
        s_st.pad_flash_ms[g][pad_1_12 - 1] = now_ms();
    }

    /* Also feed internal MIDI event bus so VJ Clips visualizes live beats! */
    usb_midi_event_t evt = {
        .type = MIDI_EVT_NOTE_ON,
        .port_idx = 0,
        .channel = 0,
        .data1 = midi_note,
        .data2 = vel,
        .timestamp_ms = now_ms(),
    };
    usb_midi_emit_internal_event(&evt);
}

static void restart_timer_locked(void)
{
    if (!s_tick_timer) return;
    esp_timer_stop(s_tick_timer);
    if (!s_st.is_playing) return;
    /* 1 internal tick = 60,000,000 / (bpm * 96) microseconds */
    uint64_t us_per_tick = (uint64_t)(60000000.0 / ((double)s_st.bpm * (double)PPQN));
    if (us_per_tick < 1500) us_per_tick = 1500;
    esp_timer_start_periodic(s_tick_timer, us_per_tick);
}

static void sync_active_sec_if_uniform_locked(void)
{
    uint8_t a = s_st.lane_section[0];
    if (s_st.lane_section[1] == a && s_st.lane_section[2] == a && s_st.lane_section[3] == a) {
        s_st.active_section = a;
    }
}

static void apply_queued_transitions_locked(ko2_song_t *song, bool is_cycle_end)
{
    bool changed = false;
    bool switched_full = false;

    if (s_st.queued_section != 0) {
        uint8_t t = s_st.queued_section;
        s_st.active_section = t;
        for (int g = 0; g < KO2_GROUPS; g++) s_st.lane_section[g] = t;
        s_st.queued_section = 0;
        switched_full = true;
        changed = true;
    } else {
        for (int g = 0; g < KO2_GROUPS; g++) {
            if (s_st.queued_lane[g] != 0) {
                s_st.lane_section[g] = s_st.queued_lane[g];
                s_st.queued_lane[g] = 0;
                changed = true;
            }
        }
        if (changed) sync_active_sec_if_uniform_locked();
    }

    if (!changed && is_cycle_end && s_st.perf_mode == KO2_PERF_AUTOFLOW && song->song_order_len > 1) {
        s_song_order_pos = (uint8_t)((s_song_order_pos + 1) % song->song_order_len);
        uint8_t next_s = song->song_order[s_song_order_pos];
        s_st.active_section = next_s;
        for (int g = 0; g < KO2_GROUPS; g++) s_st.lane_section[g] = next_s;
    }

    if (switched_full) {
        s_tick = 0;
    }
}

static void tick_timer_cb(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_mux, 0) != pdTRUE) {
        return;
    }
    if (!s_st.is_playing) {
        xSemaphoreGive(s_mux);
        return;
    }

    ko2_song_t *song = active_song_locked();
    if (!song) {
        xSemaphoreGive(s_mux);
        return;
    }

    int64_t now_us = esp_timer_get_time();
    flush_due_note_offs_locked(now_us);

    /* 24 PPQN MIDI clock = every 4 internal ticks (96 / 24 = 4) */
    if (s_st.send_midi_clock && (s_tick % 4) == 0) {
        usb_midi_send_clock();
    }

    uint32_t cycle_bars = get_cycle_bars_locked(song);
    uint32_t cycle_ticks = cycle_bars * TICKS_PER_BAR;
    s_st.cycle_bars = (uint8_t)cycle_bars;

    if ((s_tick % TICKS_PER_16TH) == 0) {
        s_st.cur_bar = (uint8_t)((s_tick / TICKS_PER_BAR) + 1);
        s_st.cur_beat = (uint8_t)(((s_tick % TICKS_PER_BAR) / PPQN) + 1);
        s_st.cur_step16 = (uint8_t)(((s_tick % TICKS_PER_BAR) / TICKS_PER_16TH) + 1);
        s_st.phrase_progress = (cycle_ticks > 0) ? ((float)s_tick / (float)cycle_ticks) : 0.0f;
    }

    /* Momentary Clap Roll macro (1/16th + 1/32nd) */
    if (s_st.macros[KO2_MACRO_CLAP_ROLL] && (s_tick % 12) == 0) {
        bool strong = (s_tick % 24) == 0;
        trigger_hit_locked(0, strong ? 7 : 8, strong ? 118 : 86, now_us);
    }

    /* Momentary 1/16th Stutter macro */
    if (s_st.macros[KO2_MACRO_STUTTER] && (s_tick % 24) == 0) {
        uint8_t vel = ((s_tick % 48) == 0) ? 118 : 88;
        trigger_hit_locked(0, 9, vel, now_us);
        trigger_hit_locked(2, 7, (uint8_t)(vel - 10), now_us);
    }

    /* Fire scheduled events for each Group Lane A..D */
    for (uint8_t g = 0; g < KO2_GROUPS; g++) {
        if (!is_lane_audible_locked(g)) continue;
        const ko2_section_t *sec = find_section_locked(song, s_st.lane_section[g]);
        if (!sec) continue;
        uint8_t pat_idx = sec->patterns[g];
        if (pat_idx == 0 || pat_idx >= KO2_MAX_PATTERNS) continue;
        const ko2_pattern_t *pat = &song->patterns[g][pat_idx];
        if (pat->event_count == 0) continue;

        uint32_t pat_ticks = (uint32_t)(pat->bars >= 1 ? pat->bars : 4) * TICKS_PER_BAR;
        uint32_t local_tick = s_tick % pat_ticks;

        for (uint16_t i = 0; i < pat->event_count; i++) {
            const ko2_note_event_t *ev = &pat->events[i];
            uint32_t eff_tick = ev->tick;
            if (s_st.swing_ticks > 0 && (ev->tick % 48) == 24) {
                eff_tick = (eff_tick + s_st.swing_ticks) % pat_ticks;
            }
            if (eff_tick != local_tick) continue;

            if (s_st.macros[KO2_MACRO_KICK_DROP] && g == 0 && (ev->pad == 10 || ev->pad == 11)) {
                continue;
            }
            if (s_st.macros[KO2_MACRO_STUTTER] && g == 2 && (ev->pad == 10 || ev->pad == 11)) {
                continue;
            }

            float v = (float)ev->velocity * s_st.energy[g];
            if (s_st.macros[KO2_MACRO_KICK_DROP] && g == 1) v *= 0.55f;
            int vi = (int)roundf(v);
            if (vi < 1) vi = 1;
            if (vi > 127) vi = 127;

            trigger_hit_locked(g, ev->pad, (uint8_t)vi, now_us);
        }
    }

    s_tick++;
    bool is_bar_boundary = (s_tick % TICKS_PER_BAR) == 0;
    bool is_cycle_end = (s_tick >= cycle_ticks);
    if (is_cycle_end) {
        s_tick = 0;
    }
    if (is_bar_boundary) {
        bool allow_cue = (s_st.quantize_bars == 1) || is_cycle_end;
        if (allow_cue) {
            apply_queued_transitions_locked(song, is_cycle_end);
        }
    }

    xSemaphoreGive(s_mux);
}

static void on_external_midi_rx(const usb_midi_event_t *evt, void *ctx)
{
    (void)ctx;
    if (!evt || evt->type != MIDI_EVT_NOTE_ON) return;
    uint8_t g = 0, p = 0;
    if (ko2_midi_note_to_pad(evt->data1, &g, &p)) {
        if (s_mux && xSemaphoreTake(s_mux, 0) == pdTRUE) {
            s_st.pad_flash_ms[g][p - 1] = evt->timestamp_ms;
            xSemaphoreGive(s_mux);
        }
    }
}

void ko2_seq_init(void)
{
    if (s_initialized) return;
    s_mux = xSemaphoreCreateMutex();
    ko2_setlist_init(&s_setlist);

    memset(&s_st, 0, sizeof(s_st));
    s_st.bpm = 135.0f;
    s_st.quantize_bars = 1;
    s_st.perf_mode = KO2_PERF_LOOP;
    s_st.sysex_auto_switch = true;
    s_st.send_midi_clock = true;
    s_st.active_section = 1;
    s_st.cycle_bars = 4;
    s_st.cur_bar = 1;
    s_st.cur_beat = 1;
    s_st.cur_step16 = 1;
    s_st.fx_x = 0.5f;
    s_st.fx_y = 0.5f;
    for (int g = 0; g < KO2_GROUPS; g++) {
        s_st.lane_section[g] = 1;
        s_st.energy[g] = 1.0f;
    }

    esp_timer_create_args_t targs = {
        .callback = tick_timer_cb,
        .name = "ko2_seq_tick",
        .dispatch_method = ESP_TIMER_TASK,
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_tick_timer));

    usb_midi_register_rx_callback(on_external_midi_rx, NULL);

    s_initialized = true;
    ko2_seq_rescan_setlist();
}

void ko2_seq_rescan_setlist(void)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    bool was_playing = s_st.is_playing;
    if (was_playing) {
        s_st.is_playing = false;
        esp_timer_stop(s_tick_timer);
    }
    ko2_setlist_load_all(&s_setlist);
    s_st.active_song_idx = (s_setlist.count > 0) ? 0 : -1;
    s_has_orig_a = false;
    if (s_st.active_song_idx >= 0) {
        ko2_song_t *song = s_setlist.songs[0];
        s_st.bpm = song->bpm;
        s_st.fx_x = song->fx_x;
        s_st.fx_y = song->fx_y;
        uint8_t first = (song->section_count > 0) ? song->sections[0].index : 1;
        s_st.active_section = first;
        for (int g = 0; g < KO2_GROUPS; g++) {
            s_st.lane_section[g] = first;
            s_st.queued_lane[g] = 0;
        }
        s_st.queued_section = 0;
        s_st.active_morph = KO2_MORPH_ORIGINAL;
        memcpy(s_orig_group_a, song->patterns[0], sizeof(s_orig_group_a));
        s_has_orig_a = true;
    }
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "Setlist loaded: %u song(s)", (unsigned)s_setlist.count);
}

size_t ko2_seq_get_song_count(void)
{
    return s_setlist.count;
}

const ko2_song_t *ko2_seq_get_song(size_t idx)
{
    if (idx >= s_setlist.count) return NULL;
    return s_setlist.songs[idx];
}

const ko2_song_t *ko2_seq_get_active_song(void)
{
    if (s_st.active_song_idx < 0 || (size_t)s_st.active_song_idx >= s_setlist.count) return NULL;
    return s_setlist.songs[s_st.active_song_idx];
}

void ko2_seq_select_song(int idx)
{
    uint8_t sysex_proj = 0;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (idx < 0 || (size_t)idx >= s_setlist.count) {
        xSemaphoreGive(s_mux);
        return;
    }
    /* Restore previous song's original Group A patterns if morphed */
    if (s_has_orig_a && s_st.active_song_idx >= 0 && (size_t)s_st.active_song_idx < s_setlist.count) {
        memcpy(s_setlist.songs[s_st.active_song_idx]->patterns[0], s_orig_group_a, sizeof(s_orig_group_a));
    }

    s_st.active_song_idx = idx;
    ko2_song_t *song = s_setlist.songs[idx];
    s_st.bpm = song->bpm;
    s_st.fx_x = song->fx_x;
    s_st.fx_y = song->fx_y;
    uint8_t first = (song->section_count > 0) ? song->sections[0].index : 1;
    s_st.active_section = first;
    for (int g = 0; g < KO2_GROUPS; g++) {
        s_st.lane_section[g] = first;
        s_st.queued_lane[g] = 0;
    }
    s_st.queued_section = 0;
    s_st.active_morph = KO2_MORPH_ORIGINAL;
    s_song_order_pos = 0;
    s_tick = 0;
    memcpy(s_orig_group_a, song->patterns[0], sizeof(s_orig_group_a));
    s_has_orig_a = true;

    if (s_st.is_playing) {
        restart_timer_locked();
    }
    if (s_st.sysex_auto_switch && song->project_num >= 1 && song->project_num <= 9) {
        sysex_proj = song->project_num;
    }
    xSemaphoreGive(s_mux);

    if (sysex_proj > 0) {
        usb_midi_ep133_open_project(sysex_proj);
    }
}

void ko2_seq_start(void)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_st.is_playing && active_song_locked() != NULL) {
        s_st.is_playing = true;
        s_tick = 0;
        s_st.cur_bar = 1;
        s_st.cur_beat = 1;
        s_st.cur_step16 = 1;
        s_st.phrase_progress = 0.0f;
        usb_midi_send_start();
        restart_timer_locked();
    }
    xSemaphoreGive(s_mux);
}

void ko2_seq_stop(void)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_st.is_playing) {
        s_st.is_playing = false;
        esp_timer_stop(s_tick_timer);
        memset(s_offs, 0, sizeof(s_offs));
        usb_midi_send_all_notes_off();
    }
    xSemaphoreGive(s_mux);
}

void ko2_seq_toggle_play(void)
{
    if (s_st.is_playing) ko2_seq_stop();
    else ko2_seq_start();
}

void ko2_seq_set_bpm(float bpm)
{
    if (bpm < 60.0f) bpm = 60.0f;
    if (bpm > 200.0f) bpm = 200.0f;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.bpm = roundf(bpm * 2.0f) / 2.0f;
    if (s_st.is_playing) restart_timer_locked();
    xSemaphoreGive(s_mux);
}

void ko2_seq_tap_tempo(void)
{
    int64_t now = esp_timer_get_time();
    if (s_last_tap_us > 0) {
        int64_t diff = now - s_last_tap_us;
        if (diff > 250000LL && diff < 1200000LL) {
            float bpm = 60000000.0f / (float)diff;
            ko2_seq_set_bpm(bpm);
        }
    }
    s_last_tap_us = now;
}

void ko2_seq_set_swing(uint8_t swing_ticks)
{
    if (swing_ticks > 12) swing_ticks = 12;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.swing_ticks = swing_ticks;
    xSemaphoreGive(s_mux);
}

void ko2_seq_set_perf_mode(ko2_perf_mode_t mode)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.perf_mode = mode;
    xSemaphoreGive(s_mux);
}

void ko2_seq_set_quantize_bars(uint8_t bars)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.quantize_bars = (bars == 4) ? 4 : 1;
    xSemaphoreGive(s_mux);
}

void ko2_seq_set_sysex_auto(bool enabled)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.sysex_auto_switch = enabled;
    xSemaphoreGive(s_mux);
}

void ko2_seq_cue_section(uint8_t sec_1_based)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_st.is_playing) {
        s_st.active_section = sec_1_based;
        for (int g = 0; g < KO2_GROUPS; g++) {
            s_st.lane_section[g] = sec_1_based;
            s_st.queued_lane[g] = 0;
        }
        s_st.queued_section = 0;
    } else {
        s_st.queued_section = sec_1_based;
        for (int g = 0; g < KO2_GROUPS; g++) s_st.queued_lane[g] = 0;
    }
    xSemaphoreGive(s_mux);
}

void ko2_seq_cue_lane(uint8_t group_idx, uint8_t sec_1_based)
{
    if (group_idx >= KO2_GROUPS) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_st.is_playing) {
        s_st.lane_section[group_idx] = sec_1_based;
        sync_active_sec_if_uniform_locked();
    } else {
        s_st.queued_section = 0;
        s_st.queued_lane[group_idx] = sec_1_based;
    }
    xSemaphoreGive(s_mux);
}

void ko2_seq_toggle_mute(uint8_t group_idx)
{
    if (group_idx >= KO2_GROUPS) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.muted[group_idx] = !s_st.muted[group_idx];
    xSemaphoreGive(s_mux);
}

void ko2_seq_toggle_solo(uint8_t group_idx)
{
    if (group_idx >= KO2_GROUPS) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.soloed[group_idx] = !s_st.soloed[group_idx];
    xSemaphoreGive(s_mux);
}

void ko2_seq_cycle_energy(uint8_t group_idx)
{
    if (group_idx >= KO2_GROUPS) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    float e = s_st.energy[group_idx];
    if (e < 0.7f) s_st.energy[group_idx] = 1.0f;
    else if (e < 1.15f) s_st.energy[group_idx] = 1.35f;
    else s_st.energy[group_idx] = 0.55f;
    xSemaphoreGive(s_mux);
}

void ko2_seq_set_macro(ko2_macro_t macro, bool active)
{
    if (macro >= KO2_MACRO_COUNT) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.macros[macro] = active;
    xSemaphoreGive(s_mux);
}

void ko2_seq_set_fx_xy(float x, float y)
{
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;
    if (y < 0.0f) y = 0.0f;
    if (y > 1.0f) y = 1.0f;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.fx_x = x;
    s_st.fx_y = y;
    xSemaphoreGive(s_mux);

    uint8_t ccx = (uint8_t)roundf(x * 127.0f);
    uint8_t ccy = (uint8_t)roundf(y * 127.0f);
    usb_midi_send_cc(0, 12, ccx);
    usb_midi_send_cc(0, 13, ccy);

    usb_midi_event_t ex = { .type = MIDI_EVT_CC, .data1 = 12, .data2 = ccx, .timestamp_ms = now_ms() };
    usb_midi_event_t ey = { .type = MIDI_EVT_CC, .data1 = 13, .data2 = ccy, .timestamp_ms = now_ms() };
    usb_midi_emit_internal_event(&ex);
    usb_midi_emit_internal_event(&ey);
}

static void add_morph_ev(ko2_pattern_t *p, uint16_t tick, uint8_t pad, uint8_t vel)
{
    if (p->event_count >= KO2_MAX_EVENTS) return;
    ko2_note_event_t *e = &p->events[p->event_count++];
    e->tick = tick;
    e->pad = pad;
    e->note = 60;
    e->velocity = vel;
    e->duration = 16;
}

void ko2_seq_morph_genre(ko2_genre_morph_t genre)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    if (!song) {
        xSemaphoreGive(s_mux);
        return;
    }
    s_st.active_morph = genre;
    if (genre == KO2_MORPH_ORIGINAL) {
        if (s_has_orig_a) {
            memcpy(song->patterns[0], s_orig_group_a, sizeof(s_orig_group_a));
        }
        xSemaphoreGive(s_mux);
        return;
    }

    for (int si = 0; si < song->section_count; si++) {
        uint8_t sec_idx = song->sections[si].index;
        uint8_t pat_num = song->sections[si].patterns[0];
        if (pat_num == 0 || pat_num >= KO2_MAX_PATTERNS) {
            pat_num = (sec_idx < KO2_MAX_PATTERNS) ? sec_idx : 1;
            song->sections[si].patterns[0] = pat_num;
        }
        ko2_pattern_t *p = &song->patterns[0][pat_num];
        memset(p, 0, sizeof(*p));
        p->bars = 4;

        for (int bar = 0; bar < 4; bar++) {
            uint16_t bo = (uint16_t)(bar * 384);
            if (genre == KO2_MORPH_BERLIN_TECHNO) {
                if (sec_idx != 3) {
                    add_morph_ev(p, bo + 0, 10, 127);
                    add_morph_ev(p, bo + 96, 10, 127);
                    add_morph_ev(p, bo + 192, 10, 127);
                    add_morph_ev(p, bo + 288, 10, 127);
                }
                if (sec_idx >= 2) {
                    add_morph_ev(p, bo + 96, 7, 118);
                    add_morph_ev(p, bo + 288, 7, 118);
                }
                add_morph_ev(p, bo + 48, (sec_idx == 4) ? 4 : 6, 104);
                add_morph_ev(p, bo + 144, (sec_idx == 4) ? 4 : 6, 104);
                add_morph_ev(p, bo + 240, (sec_idx == 4) ? 4 : 6, 104);
                add_morph_ev(p, bo + 336, (sec_idx == 4) ? 4 : 6, 104);
            } else if (genre == KO2_MORPH_DETROIT_ELECTRO || genre == KO2_MORPH_ACID_ELECTRO) {
                if (sec_idx != 3) {
                    add_morph_ev(p, bo + 0, 10, 126);
                    add_morph_ev(p, bo + 144, 10, 126);
                    add_morph_ev(p, bo + 240, 10, 126);
                    if (bar % 2 == 1) add_morph_ev(p, bo + 312, 10, 120);
                }
                add_morph_ev(p, bo + 96, 7, 124);
                add_morph_ev(p, bo + 288, 7, 124);
                for (int i = 0; i < 16; i += 2) {
                    add_morph_ev(p, (uint16_t)(bo + i * 24), (i == 6 || i == 14) ? 6 : 5, 92);
                }
            } else if (genre == KO2_MORPH_DUB_TECHNO) {
                if (sec_idx != 3) {
                    add_morph_ev(p, bo + 0, 10, 118);
                    add_morph_ev(p, bo + 96, 10, 118);
                    add_morph_ev(p, bo + 192, 10, 118);
                    add_morph_ev(p, bo + 288, 10, 118);
                }
                add_morph_ev(p, bo + 288, 7, 104);
                add_morph_ev(p, bo + 48, 5, 78);
                add_morph_ev(p, bo + 144, 5, 78);
                add_morph_ev(p, bo + 240, 5, 78);
                add_morph_ev(p, bo + 336, 5, 78);
            } else { /* BREAKBEAT */
                if (sec_idx != 3) {
                    add_morph_ev(p, bo + 0, 10, 124);
                    add_morph_ev(p, bo + 144, 10, 120);
                    add_morph_ev(p, bo + 216, 10, 124);
                    add_morph_ev(p, bo + 336, 10, 116);
                }
                add_morph_ev(p, bo + 96, 7, 122);
                add_morph_ev(p, bo + 288, 7, 122);
                add_morph_ev(p, bo + 168, 8, 88);
                add_morph_ev(p, bo + 360, 8, 88);
            }
        }
    }

    if (genre == KO2_MORPH_DETROIT_ELECTRO || genre == KO2_MORPH_ACID_ELECTRO) {
        if (s_st.bpm < 140.0f) s_st.bpm = 140.0f;
    } else if (genre == KO2_MORPH_DUB_TECHNO) {
        if (s_st.bpm > 124.0f) s_st.bpm = 124.0f;
    } else if (genre == KO2_MORPH_BERLIN_TECHNO) {
        s_st.bpm = 136.0f;
    }
    if (s_st.is_playing) restart_timer_locked();

    xSemaphoreGive(s_mux);
}

void ko2_seq_fire_manual_pad(uint8_t group_idx, uint8_t pad_1_to_12, uint8_t velocity)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    trigger_hit_locked(group_idx, pad_1_to_12, velocity, esp_timer_get_time());
    xSemaphoreGive(s_mux);
}

void ko2_seq_panic(void)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    memset(s_offs, 0, sizeof(s_offs));
    usb_midi_send_all_notes_off();
    xSemaphoreGive(s_mux);
}

void ko2_seq_get_snapshot(ko2_seq_snapshot_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_mux);
}
