#include "ko2_sequencer.h"
#include "fuzzy_engine.h"
#include "sd_storage.h"
#include "usb_midi_host.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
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
static ko2_pattern_t *s_orig_group_a = NULL;
static bool s_has_orig_a = false;

static ko2_seq_snapshot_t s_st;
static uint32_t s_tick = 0;
static uint8_t s_song_order_pos = 0;
static int64_t s_last_tap_us = 0;
static pending_note_off_t s_offs[MAX_PENDING_OFF];
static bool s_initialized = false;
static char s_active_pack_label[40] = "ALL SD";

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static ko2_song_t *active_song_locked(void)
{
    if (s_st.active_song_idx < 0 || (size_t)s_st.active_song_idx >= s_setlist.count) return NULL;
    return s_setlist.songs[s_st.active_song_idx];
}

static ko2_section_t *find_section_mut_locked(ko2_song_t *song, uint8_t sec_idx)
{
    if (!song || song->section_count == 0) return NULL;
    for (int i = 0; i < song->section_count; i++) {
        if (song->sections[i].index == sec_idx) return &song->sections[i];
    }
    return &song->sections[0];
}

static const ko2_section_t *find_section_locked(const ko2_song_t *song, uint8_t sec_idx)
{
    if (!song || song->section_count == 0) return NULL;
    for (int i = 0; i < song->section_count; i++) {
        if (song->sections[i].index == sec_idx) return &song->sections[i];
    }
    return &song->sections[0];
}

static ko2_pattern_t *ensure_pattern_locked(ko2_song_t *song, uint8_t sec_1_4, uint8_t grp_0_3)
{
    if (!song || grp_0_3 >= KO2_GROUPS) return NULL;
    ko2_section_t *sec = find_section_mut_locked(song, sec_1_4);
    if (!sec) return NULL;
    uint8_t pidx = sec->patterns[grp_0_3];
    if (pidx == 0 || pidx >= KO2_MAX_PATTERNS) {
        pidx = (sec->index >= 1 && sec->index < KO2_MAX_PATTERNS) ? sec->index : 1;
        sec->patterns[grp_0_3] = pidx;
    }
    ko2_pattern_t *pat = &song->patterns[grp_0_3][pidx];
    if (pat->bars < 1) pat->bars = 4;
    return pat;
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

    if (switched_full) s_tick = 0;
}

static void tick_timer_cb(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_mux, 0) != pdTRUE) return;
    if (!s_st.is_playing) { xSemaphoreGive(s_mux); return; }

    ko2_song_t *song = active_song_locked();
    if (!song) { xSemaphoreGive(s_mux); return; }

    int64_t now_us = esp_timer_get_time();
    flush_due_note_offs_locked(now_us);

    if (s_st.send_midi_clock && (s_tick % 4) == 0) usb_midi_send_clock();

    uint32_t cycle_bars = get_cycle_bars_locked(song);
    uint32_t cycle_ticks = cycle_bars * TICKS_PER_BAR;
    s_st.cycle_bars = (uint8_t)cycle_bars;

    if ((s_tick % TICKS_PER_16TH) == 0) {
        s_st.cur_bar = (uint8_t)((s_tick / TICKS_PER_BAR) + 1);
        s_st.cur_beat = (uint8_t)(((s_tick % TICKS_PER_BAR) / PPQN) + 1);
        s_st.cur_step16 = (uint8_t)(((s_tick % TICKS_PER_BAR) / TICKS_PER_16TH) + 1);
        s_st.phrase_progress = (cycle_ticks > 0) ? ((float)s_tick / (float)cycle_ticks) : 0.0f;
    }

    if (s_st.macros[KO2_MACRO_CLAP_ROLL] && (s_tick % 12) == 0) {
        bool strong = (s_tick % 24) == 0;
        trigger_hit_locked(0, strong ? 7 : 8, strong ? 118 : 86, now_us);
    }
    if (s_st.macros[KO2_MACRO_STUTTER] && (s_tick % 24) == 0) {
        uint8_t vel = ((s_tick % 48) == 0) ? 118 : 88;
        trigger_hit_locked(0, 9, vel, now_us);
        trigger_hit_locked(2, 7, (uint8_t)(vel - 10), now_us);
    }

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

            if (s_st.macros[KO2_MACRO_KICK_DROP] && g == 0 && (ev->pad == 10 || ev->pad == 11)) continue;
            if (s_st.macros[KO2_MACRO_STUTTER] && g == 2 && (ev->pad == 10 || ev->pad == 11)) continue;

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
    if (is_cycle_end) s_tick = 0;
    if (is_bar_boundary) {
        bool allow_cue = (s_st.quantize_bars == 1) || is_cycle_end;
        if (allow_cue) apply_queued_transitions_locked(song, is_cycle_end);
    }

    xSemaphoreGive(s_mux);
}

/* Handles BOTH physical EP-133 pads AND EP-136 K.O.-sidekick USB-MIDI controls! */
static void on_external_midi_rx(const usb_midi_event_t *evt, void *ctx)
{
    (void)ctx;
    if (!evt) return;

    if (evt->type == MIDI_EVT_NOTE_ON) {
        uint8_t g = 0, p = 0;
        if (ko2_midi_note_to_pad(evt->data1, &g, &p)) {
            if (s_mux && xSemaphoreTake(s_mux, 0) == pdTRUE) {
                s_st.pad_flash_ms[g][p - 1] = evt->timestamp_ms;
                xSemaphoreGive(s_mux);
            }
        }
    } else if (evt->type == MIDI_EVT_CC) {
        /* EP-136 Sidekick mapping (Ch 3 CC1 Force Pad -> FX Y, Ch 1/2 CC7 Fader -> Group Energy) */
        if (evt->channel == 2 && evt->data1 == 1) {
            if (s_mux && xSemaphoreTake(s_mux, 0) == pdTRUE) {
                s_st.fx_y = (float)evt->data2 / 127.0f;
                xSemaphoreGive(s_mux);
            }
            usb_midi_send_cc(0, 13, evt->data2);
        } else if (evt->data1 == 7 && evt->channel <= 1) {
            float mult = 0.25f + 1.15f * ((float)evt->data2 / 127.0f);
            if (s_mux && xSemaphoreTake(s_mux, 0) == pdTRUE) {
                if (evt->channel == 0) { s_st.energy[0] = mult; s_st.energy[1] = mult; }
                else { s_st.energy[2] = mult; s_st.energy[3] = mult; }
                xSemaphoreGive(s_mux);
            }
        } else if (evt->data1 == 14 && evt->channel <= 1) {
            ko2_seq_set_macro(evt->channel == 0 ? KO2_MACRO_STUTTER : KO2_MACRO_CLAP_ROLL, evt->data2 >= 64);
        }
    } else if (evt->type == MIDI_EVT_PITCH_BEND && evt->channel == 2) {
        float nx = ((float)evt->pitch_bend + 8192.0f) / 16383.0f;
        if (nx < 0.0f) nx = 0.0f;
        if (nx > 1.0f) nx = 1.0f;
        if (s_mux && xSemaphoreTake(s_mux, 0) == pdTRUE) {
            s_st.fx_x = nx;
            xSemaphoreGive(s_mux);
        }
        usb_midi_send_cc(0, 12, (uint8_t)roundf(nx * 127.0f));
    }
}

void ko2_seq_init(void)
{
    if (s_initialized) return;
    s_mux = xSemaphoreCreateMutex();
    s_orig_group_a = (ko2_pattern_t *)heap_caps_calloc(KO2_MAX_PATTERNS, sizeof(ko2_pattern_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
    if (s_st.is_playing) {
        s_st.is_playing = false;
        esp_timer_stop(s_tick_timer);
    }
    snprintf(s_active_pack_label, sizeof(s_active_pack_label), "ALL SD");
    ko2_setlist_load_all(&s_setlist);
    s_st.setlist_gen++;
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
    }
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "Setlist loaded: %u song(s)", (unsigned)s_setlist.count);
}

size_t ko2_seq_load_pak_file(const char *pak_path)
{
    if (!pak_path || !pak_path[0]) return 0;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_st.is_playing) {
        s_st.is_playing = false;
        esp_timer_stop(s_tick_timer);
    }
    ko2_setlist_free(&s_setlist);
    const char *fname = strrchr(pak_path, '/');
    fname = fname ? (fname + 1) : pak_path;
    ko2_parse_pak_file(pak_path, fname, &s_setlist);

    snprintf(s_active_pack_label, sizeof(s_active_pack_label), "%.34s", fname);
    char *dot = strrchr(s_active_pack_label, '.');
    if (dot) *dot = '\0';

    s_st.setlist_gen++;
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
    }
    size_t loaded = s_setlist.count;
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "Loaded active hardware pack %s (%u songs)", fname, (unsigned)loaded);
    return loaded;
}

void ko2_seq_set_active_song_slot(uint8_t project_slot)
{
    if (project_slot < 1 || project_slot > 9) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    if (song) {
        song->project_num = project_slot;
        s_st.setlist_gen++;
    }
    xSemaphoreGive(s_mux);
}

void ko2_seq_get_active_pack_label(char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    snprintf(out, out_len, "%s", s_active_pack_label);
    xSemaphoreGive(s_mux);
}

bool ko2_seq_is_playing(void) { return s_st.is_playing; }

static void copy_song_info_locked(const ko2_song_t *s, ko2_song_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s) return;
    snprintf(out->title, sizeof(out->title), "%s", s->title);
    snprintf(out->key, sizeof(out->key), "%s", s->key);
    snprintf(out->fx_name, sizeof(out->fx_name), "%s", s->fx_name);
    snprintf(out->source_path, sizeof(out->source_path), "%s", s->source_path);
    out->project_num = s->project_num;
    out->is_builtin = s->is_builtin;
    out->bpm = s->bpm;
    out->section_count = (s->section_count <= 4) ? s->section_count : 4;
    for (int i = 0; i < out->section_count; i++) {
        snprintf(out->section_names[i], sizeof(out->section_names[i]), "%s", s->sections[i].name);
    }
    for (int g = 0; g < KO2_GROUPS; g++) {
        for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
            out->pad_active[g][p] = s->pads[g][p].active;
            snprintf(out->pad_names[g][p], sizeof(out->pad_names[g][p]), "%s", s->pads[g][p].name);
        }
    }
}

size_t ko2_seq_get_song_count(void)
{
    if (!s_mux) return 0;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    size_t c = s_setlist.count;
    xSemaphoreGive(s_mux);
    return c;
}

bool ko2_seq_get_song_info(size_t idx, ko2_song_info_t *out)
{
    if (!out || !s_mux) return false;
    bool ok = false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (idx < s_setlist.count && s_setlist.songs[idx]) {
        copy_song_info_locked(s_setlist.songs[idx], out);
        ok = true;
    }
    xSemaphoreGive(s_mux);
    return ok;
}

bool ko2_seq_get_active_song_info(ko2_song_info_t *out)
{
    if (!out || !s_mux) return false;
    bool ok = false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    const ko2_song_t *s = active_song_locked();
    if (s) {
        copy_song_info_locked(s, out);
        ok = true;
    }
    xSemaphoreGive(s_mux);
    return ok;
}

const ko2_song_t *ko2_seq_get_song(size_t idx) { return (idx < s_setlist.count) ? s_setlist.songs[idx] : NULL; }
const ko2_song_t *ko2_seq_get_active_song(void)
{
    return (s_st.active_song_idx >= 0 && (size_t)s_st.active_song_idx < s_setlist.count)
               ? s_setlist.songs[s_st.active_song_idx] : NULL;
}

void ko2_seq_select_song(int idx)
{
    uint8_t sysex_proj = 0;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (idx < 0 || (size_t)idx >= s_setlist.count) { xSemaphoreGive(s_mux); return; }
    /* Restore original Group A only if the previous song was actually morphed (avoids 65 KB PSRAM copies!) */
    if (s_has_orig_a && s_st.active_morph != KO2_MORPH_ORIGINAL && s_orig_group_a &&
        s_st.active_song_idx >= 0 && (size_t)s_st.active_song_idx < s_setlist.count) {
        memcpy(s_setlist.songs[s_st.active_song_idx]->patterns[0], s_orig_group_a, KO2_MAX_PATTERNS * sizeof(ko2_pattern_t));
    }
    s_has_orig_a = false;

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

    if (s_st.is_playing) restart_timer_locked();
    if (s_st.sysex_auto_switch && song->project_num >= 1 && song->project_num <= 9) sysex_proj = song->project_num;
    xSemaphoreGive(s_mux);

    if (sysex_proj > 0) usb_midi_ep133_open_project(sysex_proj);
}

void ko2_seq_start(void)
{
    if (fuzzy_engine_is_playing()) fuzzy_engine_stop();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_st.is_playing && active_song_locked() != NULL) {
        s_st.is_playing = true;
        s_tick = 0;
        s_st.cur_bar = 1;
        s_st.cur_beat = 1;
        s_st.cur_step16 = 1;
        s_st.phrase_progress = 0.0f;
        /* Stop EP-133 internal sequencer so it acts as a pure sound module without double-triggering */
        usb_midi_send_stop();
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

void ko2_seq_toggle_play(void) { if (s_st.is_playing) ko2_seq_stop(); else ko2_seq_start(); }

void ko2_seq_set_bpm(float bpm)
{
    if (bpm < 60.0f) bpm = 60.0f;
    if (bpm > 200.0f) bpm = 200.0f;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_st.bpm = roundf(bpm * 2.0f) / 2.0f;
    ko2_song_t *song = active_song_locked();
    if (song) song->bpm = s_st.bpm;
    if (s_st.is_playing) restart_timer_locked();
    xSemaphoreGive(s_mux);
}

void ko2_seq_tap_tempo(void)
{
    int64_t now = esp_timer_get_time();
    if (s_last_tap_us > 0) {
        int64_t diff = now - s_last_tap_us;
        if (diff > 250000LL && diff < 1200000LL) ko2_seq_set_bpm(60000000.0f / (float)diff);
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

void ko2_seq_set_perf_mode(ko2_perf_mode_t mode) { xSemaphoreTake(s_mux, portMAX_DELAY); s_st.perf_mode = mode; xSemaphoreGive(s_mux); }
void ko2_seq_set_quantize_bars(uint8_t bars) { xSemaphoreTake(s_mux, portMAX_DELAY); s_st.quantize_bars = (bars == 4) ? 4 : 1; xSemaphoreGive(s_mux); }
void ko2_seq_set_sysex_auto(bool enabled) { xSemaphoreTake(s_mux, portMAX_DELAY); s_st.sysex_auto_switch = enabled; xSemaphoreGive(s_mux); }

void ko2_seq_cue_section(uint8_t sec_1_based)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_st.is_playing) {
        s_st.active_section = sec_1_based;
        for (int g = 0; g < KO2_GROUPS; g++) { s_st.lane_section[g] = sec_1_based; s_st.queued_lane[g] = 0; }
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

void ko2_seq_toggle_mute(uint8_t g) { if (g >= KO2_GROUPS) return; xSemaphoreTake(s_mux, portMAX_DELAY); s_st.muted[g] = !s_st.muted[g]; xSemaphoreGive(s_mux); }
void ko2_seq_toggle_solo(uint8_t g) { if (g >= KO2_GROUPS) return; xSemaphoreTake(s_mux, portMAX_DELAY); s_st.soloed[g] = !s_st.soloed[g]; xSemaphoreGive(s_mux); }
void ko2_seq_cycle_energy(uint8_t g)
{
    if (g >= KO2_GROUPS) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    float e = s_st.energy[g];
    if (e < 0.7f) s_st.energy[g] = 1.0f;
    else if (e < 1.15f) s_st.energy[g] = 1.35f;
    else s_st.energy[g] = 0.55f;
    xSemaphoreGive(s_mux);
}
void ko2_seq_set_macro(ko2_macro_t m, bool active) { if (m >= KO2_MACRO_COUNT) return; xSemaphoreTake(s_mux, portMAX_DELAY); s_st.macros[m] = active; xSemaphoreGive(s_mux); }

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

static void add_pat_ev(ko2_pattern_t *p, uint16_t tick, uint8_t pad, uint8_t vel)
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
    if (!song) { xSemaphoreGive(s_mux); return; }
    s_st.active_morph = genre;
    if (genre == KO2_MORPH_ORIGINAL) {
        if (s_has_orig_a && s_orig_group_a) memcpy(song->patterns[0], s_orig_group_a, KO2_MAX_PATTERNS * sizeof(ko2_pattern_t));
        xSemaphoreGive(s_mux);
        return;
    }

    /* Lazily snapshot original Group A before first morph on this song */
    if (!s_has_orig_a && s_orig_group_a) {
        memcpy(s_orig_group_a, song->patterns[0], KO2_MAX_PATTERNS * sizeof(ko2_pattern_t));
        s_has_orig_a = true;
    }

    for (int si = 0; si < song->section_count; si++) {
        uint8_t sec_idx = song->sections[si].index;
        ko2_pattern_t *p = ensure_pattern_locked(song, sec_idx, 0);
        if (!p) continue;
        memset(p, 0, sizeof(*p));
        p->bars = 4;

        for (int bar = 0; bar < 4; bar++) {
            uint16_t bo = (uint16_t)(bar * 384);
            if (genre == KO2_MORPH_BERLIN_TECHNO) {
                if (sec_idx != 3) {
                    add_pat_ev(p, bo + 0, 10, 127); add_pat_ev(p, bo + 96, 10, 127);
                    add_pat_ev(p, bo + 192, 10, 127); add_pat_ev(p, bo + 288, 10, 127);
                }
                if (sec_idx >= 2) { add_pat_ev(p, bo + 96, 7, 118); add_pat_ev(p, bo + 288, 7, 118); }
                add_pat_ev(p, bo + 48, (sec_idx == 4) ? 4 : 6, 104);
                add_pat_ev(p, bo + 144, (sec_idx == 4) ? 4 : 6, 104);
                add_pat_ev(p, bo + 240, (sec_idx == 4) ? 4 : 6, 104);
                add_pat_ev(p, bo + 336, (sec_idx == 4) ? 4 : 6, 104);
            } else if (genre == KO2_MORPH_DETROIT_ELECTRO || genre == KO2_MORPH_ACID_ELECTRO) {
                if (sec_idx != 3) {
                    add_pat_ev(p, bo + 0, 10, 126); add_pat_ev(p, bo + 144, 10, 126); add_pat_ev(p, bo + 240, 10, 126);
                    if (bar % 2 == 1) add_pat_ev(p, bo + 312, 10, 120);
                }
                add_pat_ev(p, bo + 96, 7, 124); add_pat_ev(p, bo + 288, 7, 124);
                for (int i = 0; i < 16; i += 2) add_pat_ev(p, (uint16_t)(bo + i * 24), (i == 6 || i == 14) ? 6 : 5, 92);
            } else if (genre == KO2_MORPH_DUB_TECHNO) {
                if (sec_idx != 3) {
                    add_pat_ev(p, bo + 0, 10, 118); add_pat_ev(p, bo + 96, 10, 118);
                    add_pat_ev(p, bo + 192, 10, 118); add_pat_ev(p, bo + 288, 10, 118);
                }
                add_pat_ev(p, bo + 288, 7, 104);
                add_pat_ev(p, bo + 48, 5, 78); add_pat_ev(p, bo + 144, 5, 78);
                add_pat_ev(p, bo + 240, 5, 78); add_pat_ev(p, bo + 336, 5, 78);
            } else {
                if (sec_idx != 3) {
                    add_pat_ev(p, bo + 0, 10, 124); add_pat_ev(p, bo + 144, 10, 120);
                    add_pat_ev(p, bo + 216, 10, 124); add_pat_ev(p, bo + 336, 10, 116);
                }
                add_pat_ev(p, bo + 96, 7, 122); add_pat_ev(p, bo + 288, 7, 122);
                add_pat_ev(p, bo + 168, 8, 88); add_pat_ev(p, bo + 360, 8, 88);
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

/* -------------------- Android 16-Step Inline Editor & Composer -------------------- */

bool ko2_seq_get_step_hit(uint8_t sec_1_4, uint8_t grp_0_3, uint8_t bar_0_3, uint8_t pad_1_12, uint8_t step_0_15)
{
    if (grp_0_3 >= KO2_GROUPS || bar_0_3 >= 4 || pad_1_12 < 1 || pad_1_12 > 12 || step_0_15 >= 16) return false;
    bool found = false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    if (song) {
        const ko2_section_t *sec = find_section_locked(song, sec_1_4);
        if (sec) {
            uint8_t pidx = sec->patterns[grp_0_3];
            if (pidx > 0 && pidx < KO2_MAX_PATTERNS) {
                const ko2_pattern_t *pat = &song->patterns[grp_0_3][pidx];
                uint16_t target = (uint16_t)(bar_0_3 * TICKS_PER_BAR + step_0_15 * TICKS_PER_16TH);
                for (uint16_t i = 0; i < pat->event_count; i++) {
                    if (pat->events[i].pad == pad_1_12 &&
                        pat->events[i].tick >= target && pat->events[i].tick < target + TICKS_PER_16TH) {
                        found = true;
                        break;
                    }
                }
            }
        }
    }
    xSemaphoreGive(s_mux);
    return found;
}

bool ko2_seq_toggle_step_hit(uint8_t sec_1_4, uint8_t grp_0_3, uint8_t bar_0_3, uint8_t pad_1_12, uint8_t step_0_15)
{
    if (grp_0_3 >= KO2_GROUPS || bar_0_3 >= 4 || pad_1_12 < 1 || pad_1_12 > 12 || step_0_15 >= 16) return false;
    bool now_on = false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    ko2_pattern_t *pat = ensure_pattern_locked(song, sec_1_4, grp_0_3);
    if (pat) {
        uint16_t target = (uint16_t)(bar_0_3 * TICKS_PER_BAR + step_0_15 * TICKS_PER_16TH);
        int found_idx = -1;
        for (uint16_t i = 0; i < pat->event_count; i++) {
            if (pat->events[i].pad == pad_1_12 &&
                pat->events[i].tick >= target && pat->events[i].tick < target + TICKS_PER_16TH) {
                found_idx = (int)i;
                break;
            }
        }
        if (found_idx >= 0) {
            for (uint16_t j = (uint16_t)found_idx; j + 1 < pat->event_count; j++) {
                pat->events[j] = pat->events[j + 1];
            }
            pat->event_count--;
            now_on = false;
        } else if (pat->event_count < KO2_MAX_EVENTS) {
            add_pat_ev(pat, target, pad_1_12, 118);
            now_on = true;
            if (grp_0_3 == 0 && s_has_orig_a && s_orig_group_a) memcpy(s_orig_group_a, song->patterns[0], KO2_MAX_PATTERNS * sizeof(ko2_pattern_t));
        }
    }
    xSemaphoreGive(s_mux);
    return now_on;
}

void ko2_seq_copy_bar1_to_all(uint8_t sec_1_4, uint8_t grp_0_3)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    ko2_pattern_t *pat = ensure_pattern_locked(song, sec_1_4, grp_0_3);
    if (pat) {
        ko2_note_event_t bar0[64];
        uint16_t b0_cnt = 0;
        for (uint16_t i = 0; i < pat->event_count && b0_cnt < 64; i++) {
            if (pat->events[i].tick < TICKS_PER_BAR) bar0[b0_cnt++] = pat->events[i];
        }
        pat->event_count = 0;
        pat->bars = 4;
        for (int b = 0; b < 4; b++) {
            for (uint16_t i = 0; i < b0_cnt && pat->event_count < KO2_MAX_EVENTS; i++) {
                ko2_note_event_t ev = bar0[i];
                ev.tick = (uint16_t)(ev.tick + b * TICKS_PER_BAR);
                pat->events[pat->event_count++] = ev;
            }
        }
    }
    xSemaphoreGive(s_mux);
}

void ko2_seq_clear_bar(uint8_t sec_1_4, uint8_t grp_0_3, uint8_t bar_0_3)
{
    if (bar_0_3 >= 4) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    ko2_pattern_t *pat = ensure_pattern_locked(song, sec_1_4, grp_0_3);
    if (pat) {
        uint16_t lo = (uint16_t)(bar_0_3 * TICKS_PER_BAR);
        uint16_t hi = (uint16_t)(lo + TICKS_PER_BAR);
        uint16_t w = 0;
        for (uint16_t i = 0; i < pat->event_count; i++) {
            if (pat->events[i].tick < lo || pat->events[i].tick >= hi) {
                pat->events[w++] = pat->events[i];
            }
        }
        pat->event_count = w;
    }
    xSemaphoreGive(s_mux);
}

/* -------------------- Bjorklund Euclidean & Strudel Live Presets -------------------- */

static bool euclid_hit(int step, int pulses, int steps, int rot)
{
    if (pulses <= 0 || steps <= 0) return false;
    if (pulses >= steps) return true;
    int s = (step + steps - (rot % steps)) % steps;
    return (((s * pulses) % steps) < pulses);
}

void ko2_seq_apply_euclidean(uint8_t sec_1_4,
                             uint8_t kick_k, uint8_t clap_k, uint8_t hat_k,
                             uint8_t bass_k, uint8_t synth_k, uint8_t rot)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    if (!song) { xSemaphoreGive(s_mux); return; }

    ko2_pattern_t *pa = ensure_pattern_locked(song, sec_1_4, 0);
    ko2_pattern_t *pb = ensure_pattern_locked(song, sec_1_4, 1);
    ko2_pattern_t *pc = ensure_pattern_locked(song, sec_1_4, 2);
    if (pa) { memset(pa, 0, sizeof(*pa)); pa->bars = 4; }
    if (pb) { memset(pb, 0, sizeof(*pb)); pb->bars = 4; }
    if (pc) { memset(pc, 0, sizeof(*pc)); pc->bars = 4; }

    for (int bar = 0; bar < 4; bar++) {
        uint16_t bo = (uint16_t)(bar * TICKS_PER_BAR);
        for (int st = 0; st < 16; st++) {
            uint16_t t = (uint16_t)(bo + st * TICKS_PER_16TH);
            if (pa) {
                if (euclid_hit(st, kick_k, 16, 0)) add_pat_ev(pa, t, 10, 126);
                if (euclid_hit(st, clap_k, 16, 4)) add_pat_ev(pa, t, 7, 118);
                if (euclid_hit(st, hat_k, 16, rot)) add_pat_ev(pa, t, (st % 4 == 2) ? 6 : 5, 92);
            }
            if (pb && euclid_hit(st, bass_k, 16, rot)) {
                add_pat_ev(pb, t, (uint8_t)(10 + ((st + bar) % 3)), 114);
            }
            if (pc && euclid_hit(st, synth_k, 16, (rot + 2) % 16)) {
                add_pat_ev(pc, t, (uint8_t)(7 + ((st + bar) % 3)), 106);
            }
        }
    }
    xSemaphoreGive(s_mux);
}

void ko2_seq_apply_strudel_preset(uint8_t sec_1_4, int preset_id)
{
    switch (preset_id) {
    case 0: ko2_seq_apply_euclidean(sec_1_4, 4, 2, 8, 5, 3, 2); ko2_seq_set_bpm(136.0f); break; /* Berlin 4x4 */
    case 1: ko2_seq_apply_euclidean(sec_1_4, 3, 2, 11, 5, 4, 1); ko2_seq_set_bpm(140.0f); break; /* Detroit */
    case 2: ko2_seq_apply_euclidean(sec_1_4, 4, 2, 12, 7, 5, 3); ko2_seq_set_bpm(142.0f); break; /* Acid 303 */
    case 3: ko2_seq_apply_euclidean(sec_1_4, 5, 3, 7, 5, 3, 2); ko2_seq_set_bpm(132.0f); break;  /* Poly Euclid */
    case 4: ko2_seq_apply_euclidean(sec_1_4, 5, 4, 13, 4, 3, 5); ko2_seq_set_bpm(152.0f); break; /* Jungle Break */
    default: ko2_seq_apply_euclidean(sec_1_4, 4, 1, 6, 3, 2, 2); ko2_seq_set_bpm(124.0f); break; /* Dub Minimal */
    }
}

int ko2_seq_create_new_song(const char *title, float bpm, uint8_t proj_num, int style)
{
    ko2_song_t *s = ko2_song_create_new(title, bpm, proj_num, style);
    if (!s) return -1;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_setlist.count >= KO2_MAX_SONGS) {
        free(s);
        xSemaphoreGive(s_mux);
        return -1;
    }
    int idx = (int)s_setlist.count;
    s_setlist.songs[s_setlist.count++] = s;
    s_st.setlist_gen++;
    xSemaphoreGive(s_mux);
    ko2_seq_select_song(idx);
    return idx;
}

esp_err_t ko2_seq_save_active_song_to_sd(char *out_path, size_t out_len)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ko2_song_t *song = active_song_locked();
    if (!song) { xSemaphoreGive(s_mux); return ESP_ERR_INVALID_STATE; }

    char safe[48] = { 0 };
    size_t j = 0;
    for (size_t i = 0; song->title[i] != '\0' && j + 1 < sizeof(safe); i++) {
        char c = song->title[i];
        safe[j++] = (isalnum((unsigned char)c) || c == '-' || c == '_') ? c : '_';
    }
    if (j == 0) snprintf(safe, sizeof(safe), "KO2_Song");

    char path[SD_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s.ppak", sd_storage_packs_dir(), safe);
    esp_err_t err = ko2_save_song_ppak(song, path);
    if (err == ESP_OK && out_path && out_len > 0) {
        snprintf(out_path, out_len, "%s", path);
    }
    xSemaphoreGive(s_mux);
    return err;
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
