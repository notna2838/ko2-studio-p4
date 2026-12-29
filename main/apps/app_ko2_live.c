#include "app_registry.h"
#include "ui_theme.h"
#include "core/ko2_sequencer.h"
#include "core/usb_midi_host.h"
#include "core/wifi_manager.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"

static const uint32_t LANE_COLORS[KO2_GROUPS] = {
    0xFF5722, /* A: Drums (TE Orange) */
    0x00E5FF, /* B: Bass (Cyan) */
    0xE040FB, /* C: Synths (Magenta) */
    0xFFB300, /* D: Atmos/FX (Amber) */
};
static const char *LANE_NAMES[KO2_GROUPS] = { "A DRUMS", "B BASS", "C SYNTH", "D ATMOS" };
static const char *MORPH_LABELS[5] = { "ORIG", "BERLIN", "DETROIT", "DUB", "BREAK" };
static const ko2_genre_morph_t MORPH_VALUES[5] = {
    KO2_MORPH_ORIGINAL, KO2_MORPH_BERLIN_TECHNO, KO2_MORPH_DETROIT_ELECTRO,
    KO2_MORPH_DUB_TECHNO, KO2_MORPH_BREAKBEAT
};
static const char *MACRO_LABELS[KO2_MACRO_COUNT] = { "KICK DROP", "CLAP ROLL", "STUTTER", "BREAK" };

static lv_timer_t *s_ui_timer = NULL;
static uint8_t s_selected_pad_group = 0;

/* Transport widgets */
static lv_obj_t *s_btn_play = NULL;
static lv_obj_t *s_lbl_play = NULL;
static lv_obj_t *s_lbl_clock = NULL;
static lv_obj_t *s_bar_phrase = NULL;
static lv_obj_t *s_lbl_bpm = NULL;
static lv_obj_t *s_btn_swing = NULL;
static lv_obj_t *s_btn_mode = NULL;
static lv_obj_t *s_btn_quant = NULL;
static lv_obj_t *s_btn_sysex = NULL;

/* Left panel: setlist & morph */
static lv_obj_t *s_setlist_box = NULL;
static lv_obj_t *s_song_btns[KO2_MAX_SONGS];
static lv_obj_t *s_btn_morph[5];
static lv_obj_t *s_lbl_song_hdr = NULL;

/* Center panel: 4x4 matrix + mixer + macros */
static lv_obj_t *s_sec_btns[4];
static lv_obj_t *s_sec_lbls[4];
static lv_obj_t *s_lane_cells[4][KO2_GROUPS];
static lv_obj_t *s_btn_mute[KO2_GROUPS];
static lv_obj_t *s_btn_solo[KO2_GROUPS];
static lv_obj_t *s_btn_energy[KO2_GROUPS];
static lv_obj_t *s_btn_macro[KO2_MACRO_COUNT];

/* Right panel: FX XY + 12-pad grid */
static lv_obj_t *s_xy_pad = NULL;
static lv_obj_t *s_xy_dot = NULL;
static lv_obj_t *s_lbl_xy = NULL;
static lv_obj_t *s_btn_grp_tab[KO2_GROUPS];
static lv_obj_t *s_pad_btns[KO2_PADS_PER_GROUP];
static lv_obj_t *s_pad_lbls[KO2_PADS_PER_GROUP];

static void refresh_setlist_ui(void);
static void refresh_pad_labels(void);

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, int w, int h,
                          uint32_t bg, uint32_t border, uint32_t txt_col,
                          const lv_font_t *font, lv_event_cb_t cb, lv_event_code_t filter, void *udata)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    lv_obj_set_style_border_width(b, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(b, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(b, 2, LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, filter, udata);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(txt_col), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_center(l);
    return b;
}

/* -------------------- Callbacks -------------------- */

static void on_play_click(lv_event_t *e) { (void)e; ko2_seq_toggle_play(); }
static void on_bpm_delta(lv_event_t *e)
{
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    ko2_seq_set_bpm(st.bpm + (float)d);
}
static void on_tap_click(lv_event_t *e) { (void)e; ko2_seq_tap_tempo(); }
static void on_swing_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    uint8_t next = (st.swing_ticks < 4) ? 4 : (st.swing_ticks < 8) ? 8 : (st.swing_ticks < 12) ? 12 : 0;
    ko2_seq_set_swing(next);
}
static void on_mode_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    ko2_seq_set_perf_mode(st.perf_mode == KO2_PERF_LOOP ? KO2_PERF_AUTOFLOW : KO2_PERF_LOOP);
}
static void on_quant_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    ko2_seq_set_quantize_bars(st.quantize_bars == 1 ? 4 : 1);
}
static void on_sysex_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    ko2_seq_set_sysex_auto(!st.sysex_auto_switch);
}
static void on_panic_click(lv_event_t *e) { (void)e; ko2_seq_panic(); }

static void on_song_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    ko2_seq_select_song(idx);
    refresh_pad_labels();
}

static void on_rescan_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_rescan_setlist();
    refresh_setlist_ui();
    refresh_pad_labels();
}

static void on_sync_nas_click(lv_event_t *e)
{
    (void)e;
    wifi_manager_sync_synology_packs();
}

static void on_morph_click(lv_event_t *e)
{
    int m = (int)(intptr_t)lv_event_get_user_data(e);
    ko2_seq_morph_genre(MORPH_VALUES[m]);
}

static void on_sec_click(lv_event_t *e)
{
    uint8_t sec = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    ko2_seq_cue_section(sec);
}

static void on_lane_cell_click(lv_event_t *e)
{
    uintptr_t packed = (uintptr_t)lv_event_get_user_data(e);
    uint8_t sec = (uint8_t)((packed >> 4) & 0x0F);
    uint8_t grp = (uint8_t)(packed & 0x0F);
    ko2_seq_cue_lane(grp, sec);
}

static void on_mute_click(lv_event_t *e) { ko2_seq_toggle_mute((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }
static void on_solo_click(lv_event_t *e) { ko2_seq_toggle_solo((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }
static void on_energy_click(lv_event_t *e) { ko2_seq_cycle_energy((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }

static void on_macro_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    ko2_macro_t m = (ko2_macro_t)(uintptr_t)lv_event_get_user_data(e);
    if (code == LV_EVENT_PRESSED) {
        ko2_seq_set_macro(m, true);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        ko2_seq_set_macro(m, false);
    }
}

static void on_xy_pad_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev || !s_xy_pad) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    lv_area_t area;
    lv_obj_get_coords(s_xy_pad, &area);
    int32_t w = lv_area_get_width(&area);
    int32_t h = lv_area_get_height(&area);
    if (w <= 0 || h <= 0) return;

    float nx = (float)(pt.x - area.x1) / (float)w;
    float ny = 1.0f - ((float)(pt.y - area.y1) / (float)h);
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    ko2_seq_set_fx_xy(nx, ny);
}

static void on_grp_tab_click(lv_event_t *e)
{
    s_selected_pad_group = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    refresh_pad_labels();
}

static void on_pad_press(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_PRESSED) return;
    uint8_t pad = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    ko2_seq_fire_manual_pad(s_selected_pad_group, pad, 118);
}

/* -------------------- Dynamic UI Refresh -------------------- */

static void refresh_setlist_ui(void)
{
    if (!s_setlist_box) return;
    lv_obj_clean(s_setlist_box);
    memset(s_song_btns, 0, sizeof(s_song_btns));

    size_t cnt = ko2_seq_get_song_count();
    for (size_t i = 0; i < cnt && i < KO2_MAX_SONGS; i++) {
        const ko2_song_t *s = ko2_seq_get_song(i);
        if (!s) continue;
        lv_obj_t *btn = lv_button_create(s_setlist_box);
        lv_obj_set_size(btn, 200, 44);
        lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(btn, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_border_width(btn, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(btn, 8, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(btn, 8, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(btn, 4, LV_PART_MAIN);
        lv_obj_add_event_cb(btn, on_song_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *lbl = lv_label_create(btn);
        char buf[64];
        snprintf(buf, sizeof(buf), "P0%u %s\n%s  %.0f BPM",
                 (unsigned)s->project_num, s->title, s->key, s->bpm);
        lv_label_set_text(lbl, buf);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lbl, 184);
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

        s_song_btns[i] = btn;
    }
}

static void refresh_pad_labels(void)
{
    const ko2_song_t *song = ko2_seq_get_active_song();
    for (int g = 0; g < KO2_GROUPS; g++) {
        if (!s_btn_grp_tab[g]) continue;
        bool sel = (g == s_selected_pad_group);
        lv_obj_set_style_bg_color(s_btn_grp_tab[g],
                                  lv_color_hex(sel ? LANE_COLORS[g] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }
    for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
        if (!s_pad_lbls[p]) continue;
        const char *k = ko2_pad_key_label((uint8_t)(p + 1));
        const char *nm = (song && song->pads[s_selected_pad_group][p].active)
                             ? song->pads[s_selected_pad_group][p].name : "";
        char buf[36];
        snprintf(buf, sizeof(buf), "%s\n%s", k, nm);
        lv_label_set_text(s_pad_lbls[p], buf);
    }
}

static void ui_sync_timer_cb(lv_timer_t *t)
{
    (void)t;
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    const ko2_song_t *song = ko2_seq_get_active_song();
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);

    /* Transport */
    if (s_btn_play && s_lbl_play) {
        lv_obj_set_style_bg_color(s_btn_play,
                                  lv_color_hex(st.is_playing ? UI_ACCENT_SETUP : UI_ACCENT_VJ), LV_PART_MAIN);
        lv_label_set_text(s_lbl_play, st.is_playing ? LV_SYMBOL_STOP " STOP" : LV_SYMBOL_PLAY " PLAY");
    }
    if (s_lbl_clock) {
        char cbuf[32];
        snprintf(cbuf, sizeof(cbuf), "BAR %u.%u  S%02u", st.cur_bar, st.cur_beat, st.cur_step16);
        lv_label_set_text(s_lbl_clock, cbuf);
    }
    if (s_bar_phrase) {
        lv_bar_set_value(s_bar_phrase, (int32_t)(st.phrase_progress * 100.0f), LV_ANIM_OFF);
    }
    if (s_lbl_bpm) {
        char bbuf[16];
        snprintf(bbuf, sizeof(bbuf), "%.1f", st.bpm);
        lv_label_set_text(s_lbl_bpm, bbuf);
    }
    if (s_btn_swing) {
        char swb[16];
        snprintf(swb, sizeof(swb), "SWG %u", st.swing_ticks);
        lv_label_set_text(lv_obj_get_child(s_btn_swing, 0), swb);
    }
    if (s_btn_mode) {
        lv_label_set_text(lv_obj_get_child(s_btn_mode, 0), st.perf_mode == KO2_PERF_LOOP ? "LOOP" : "FLOW");
        lv_obj_set_style_border_color(s_btn_mode,
                                      lv_color_hex(st.perf_mode == KO2_PERF_AUTOFLOW ? UI_ACCENT_FUZZY : UI_COL_BORDER),
                                      LV_PART_MAIN);
    }
    if (s_btn_quant) {
        lv_label_set_text(lv_obj_get_child(s_btn_quant, 0), st.quantize_bars == 4 ? "Q:4B" : "Q:1B");
    }
    if (s_btn_sysex) {
        lv_obj_set_style_border_color(s_btn_sysex,
                                      lv_color_hex(st.sysex_auto_switch ? UI_ACCENT_SETUP : UI_COL_BORDER),
                                      LV_PART_MAIN);
    }

    /* Setlist active highlight + header */
    size_t cnt = ko2_seq_get_song_count();
    for (size_t i = 0; i < cnt && i < KO2_MAX_SONGS; i++) {
        if (!s_song_btns[i]) continue;
        bool act = ((int)i == st.active_song_idx);
        lv_obj_set_style_border_color(s_song_btns[i],
                                      lv_color_hex(act ? UI_ACCENT_VJ : UI_COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_song_btns[i],
                                  lv_color_hex(act ? 0x291E1B : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }
    if (s_lbl_song_hdr && song) {
        char hbuf[80];
        snprintf(hbuf, sizeof(hbuf), "P0%u  %s  |  %s  |  FX:%s",
                 song->project_num, song->title, song->key, song->fx_name);
        lv_label_set_text(s_lbl_song_hdr, hbuf);
    }

    /* Morph buttons */
    for (int i = 0; i < 5; i++) {
        if (!s_btn_morph[i]) continue;
        bool act = (st.active_morph == MORPH_VALUES[i]);
        lv_obj_set_style_bg_color(s_btn_morph[i],
                                  lv_color_hex(act ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }

    /* 4x4 Section x Lane Matrix */
    for (int si = 0; si < 4; si++) {
        uint8_t sidx = (uint8_t)(si + 1);
        if (s_sec_lbls[si] && song && si < song->section_count) {
            char sn[28];
            snprintf(sn, sizeof(sn), "S%u\n%s", sidx, song->sections[si].name);
            lv_label_set_text(s_sec_lbls[si], sn);
        }
        bool sec_act = (st.active_section == sidx);
        bool sec_cue = (st.queued_section == sidx);
        if (s_sec_btns[si]) {
            lv_obj_set_style_bg_color(s_sec_btns[si],
                                      lv_color_hex(sec_act ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_border_color(s_sec_btns[si],
                                          lv_color_hex(sec_cue ? UI_ACCENT_PHOTO : (sec_act ? UI_ACCENT_VJ : UI_COL_BORDER)),
                                          LV_PART_MAIN);
            lv_obj_set_style_border_width(s_sec_btns[si], sec_cue ? 2 : 1, LV_PART_MAIN);
        }

        for (int g = 0; g < KO2_GROUPS; g++) {
            lv_obj_t *cell = s_lane_cells[si][g];
            if (!cell) continue;
            bool act = (st.lane_section[g] == sidx);
            bool cue = (st.queued_lane[g] == sidx || st.queued_section == sidx);
            lv_obj_set_style_bg_color(cell,
                                      lv_color_hex(act ? LANE_COLORS[g] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(cell, act ? LV_OPA_80 : LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_color(cell,
                                          lv_color_hex(cue ? UI_ACCENT_PHOTO : (act ? LANE_COLORS[g] : UI_COL_BORDER)),
                                          LV_PART_MAIN);
            lv_obj_set_style_border_width(cell, cue ? 2 : 1, LV_PART_MAIN);
        }
    }

    /* Mixer buttons */
    for (int g = 0; g < KO2_GROUPS; g++) {
        if (s_btn_mute[g]) {
            lv_obj_set_style_bg_color(s_btn_mute[g],
                                      lv_color_hex(st.muted[g] ? 0xD32F2F : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
        if (s_btn_solo[g]) {
            lv_obj_set_style_bg_color(s_btn_solo[g],
                                      lv_color_hex(st.soloed[g] ? UI_ACCENT_PHOTO : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
        if (s_btn_energy[g]) {
            char eb[12];
            snprintf(eb, sizeof(eb), "%d%%", (int)roundf(st.energy[g] * 100.0f));
            lv_label_set_text(lv_obj_get_child(s_btn_energy[g], 0), eb);
        }
    }

    /* Macros */
    for (int m = 0; m < KO2_MACRO_COUNT; m++) {
        if (!s_btn_macro[m]) continue;
        lv_obj_set_style_bg_color(s_btn_macro[m],
                                  lv_color_hex(st.macros[m] ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }

    /* FX XY Pad dot */
    if (s_xy_pad && s_xy_dot) {
        int32_t pw = lv_obj_get_width(s_xy_pad);
        int32_t ph = lv_obj_get_height(s_xy_pad);
        int32_t dx = (int32_t)(st.fx_x * (float)(pw - 18));
        int32_t dy = (int32_t)((1.0f - st.fx_y) * (float)(ph - 18));
        lv_obj_set_pos(s_xy_dot, dx, dy);
    }
    if (s_lbl_xy) {
        char xyb[40];
        snprintf(xyb, sizeof(xyb), "FX XY  CC12:%u  CC13:%u",
                 (unsigned)roundf(st.fx_x * 127.0f), (unsigned)roundf(st.fx_y * 127.0f));
        lv_label_set_text(s_lbl_xy, xyb);
    }

    /* Live 12-Pad Flash Visualization */
    for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
        if (!s_pad_btns[p]) continue;
        uint32_t age = now - st.pad_flash_ms[s_selected_pad_group][p];
        bool lit = (st.pad_flash_ms[s_selected_pad_group][p] > 0 && age < 130);
        lv_obj_set_style_bg_color(s_pad_btns[p],
                                  lv_color_hex(lit ? LANE_COLORS[s_selected_pad_group] : UI_COL_SURFACE_ALT),
                                  LV_PART_MAIN);
    }
}

/* -------------------- Open / Build Cockpit Layout -------------------- */

static void ko2_live_open(lv_obj_t *parent)
{
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    /* ===== TOP TRANSPORT BAR (1024 x 52) ===== */
    lv_obj_t *tbar = lv_obj_create(parent);
    lv_obj_remove_flag(tbar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(tbar, 8, 6);
    lv_obj_set_size(tbar, 1008, 50);
    lv_obj_set_style_bg_color(tbar, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(tbar, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(tbar, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(tbar, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(tbar, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(tbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tbar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_btn_play = make_btn(tbar, LV_SYMBOL_PLAY " PLAY", 96, 36, UI_ACCENT_VJ, UI_ACCENT_VJ,
                          UI_COL_TEXT, &lv_font_montserrat_14, on_play_click, LV_EVENT_CLICKED, NULL);
    s_lbl_play = lv_obj_get_child(s_btn_play, 0);

    /* LCD clock + phrase bar */
    lv_obj_t *lcd = lv_obj_create(tbar);
    lv_obj_remove_flag(lcd, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(lcd, 140, 38);
    lv_obj_set_style_bg_color(lcd, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(lcd, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(lcd, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(lcd, 6, LV_PART_MAIN);
    lv_obj_set_style_pad_all(lcd, 4, LV_PART_MAIN);

    s_lbl_clock = lv_label_create(lcd);
    lv_label_set_text(s_lbl_clock, "BAR 1.1  S01");
    lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_clock, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_align(s_lbl_clock, LV_ALIGN_TOP_MID, 0, 0);

    s_bar_phrase = lv_bar_create(lcd);
    lv_obj_set_size(s_bar_phrase, 126, 8);
    lv_obj_align(s_bar_phrase, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_bar_set_range(s_bar_phrase, 0, 100);
    lv_obj_set_style_bg_color(s_bar_phrase, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_phrase, lv_color_hex(UI_ACCENT_VJ), LV_PART_INDICATOR);

    /* BPM cluster */
    make_btn(tbar, "-", 34, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_16,
             on_bpm_delta, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    s_lbl_bpm = lv_label_create(tbar);
    lv_label_set_text(s_lbl_bpm, "135.0");
    lv_obj_set_style_text_color(s_lbl_bpm, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_bpm, &lv_font_montserrat_16, LV_PART_MAIN);
    make_btn(tbar, "+", 34, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_16,
             on_bpm_delta, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    make_btn(tbar, "TAP", 52, 34, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, &lv_font_montserrat_12,
             on_tap_click, LV_EVENT_CLICKED, NULL);

    s_btn_swing = make_btn(tbar, "SWG 0", 68, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12,
                           on_swing_click, LV_EVENT_CLICKED, NULL);
    s_btn_mode = make_btn(tbar, "LOOP", 62, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12,
                          on_mode_click, LV_EVENT_CLICKED, NULL);
    s_btn_quant = make_btn(tbar, "Q:1B", 54, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12,
                           on_quant_click, LV_EVENT_CLICKED, NULL);
    s_btn_sysex = make_btn(tbar, "SYSEX", 64, 34, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_COL_TEXT, &lv_font_montserrat_12,
                           on_sysex_click, LV_EVENT_CLICKED, NULL);
    make_btn(tbar, "PANIC", 62, 34, 0x3A1818, 0xD32F2F, 0xFF8A80, &lv_font_montserrat_12,
             on_panic_click, LV_EVENT_CLICKED, NULL);

    /* ===== LEFT PANEL: SETLIST & LIVE GENRE MORPH (224 x 470) ===== */
    lv_obj_t *left = lv_obj_create(parent);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(left, 8, 62);
    lv_obj_set_size(left, 224, 470);
    lv_obj_set_style_bg_color(left, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(left, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(left, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(left, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(left, 8, LV_PART_MAIN);

    lv_obj_t *l_hdr = lv_label_create(left);
    lv_label_set_text(l_hdr, "SETLIST (.PPAK / SD)");
    lv_obj_set_pos(l_hdr, 2, 0);
    lv_obj_set_style_text_color(l_hdr, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(l_hdr, &lv_font_montserrat_12, LV_PART_MAIN);

    s_setlist_box = lv_obj_create(left);
    lv_obj_set_pos(s_setlist_box, 0, 20);
    lv_obj_set_size(s_setlist_box, 206, 266);
    lv_obj_set_style_bg_opa(s_setlist_box, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_setlist_box, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_setlist_box, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_setlist_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_setlist_box, 6, LV_PART_MAIN);

    lv_obj_t *sd_row = lv_obj_create(left);
    lv_obj_remove_flag(sd_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(sd_row, 0, 294);
    lv_obj_set_size(sd_row, 206, 34);
    lv_obj_set_style_bg_opa(sd_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(sd_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(sd_row, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(sd_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(sd_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    make_btn(sd_row, "RESCAN SD", 98, 32, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_ACCENT_SETUP,
             &lv_font_montserrat_12, on_rescan_click, LV_EVENT_CLICKED, NULL);
    make_btn(sd_row, "SYNC NAS", 98, 32, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY,
             &lv_font_montserrat_12, on_sync_nas_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *m_hdr = lv_label_create(left);
    lv_label_set_text(m_hdr, "LIVE GENRE MORPH");
    lv_obj_set_pos(m_hdr, 2, 336);
    lv_obj_set_style_text_color(m_hdr, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(m_hdr, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *m_grid = lv_obj_create(left);
    lv_obj_remove_flag(m_grid, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(m_grid, 0, 356);
    lv_obj_set_size(m_grid, 206, 98);
    lv_obj_set_style_bg_opa(m_grid, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(m_grid, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(m_grid, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(m_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(m_grid, 6, LV_PART_MAIN);
    lv_obj_set_style_pad_row(m_grid, 6, LV_PART_MAIN);
    for (int i = 0; i < 5; i++) {
        s_btn_morph[i] = make_btn(m_grid, MORPH_LABELS[i], (i == 0) ? 98 : 98, 28,
                                  UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                  &lv_font_montserrat_12, on_morph_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }

    /* ===== CENTER PANEL: SECTION x GROUP MATRIX + MIXER + MACROS (474 x 470) ===== */
    lv_obj_t *center = lv_obj_create(parent);
    lv_obj_remove_flag(center, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(center, 240, 62);
    lv_obj_set_size(center, 474, 470);
    lv_obj_set_style_bg_color(center, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(center, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(center, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(center, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(center, 10, LV_PART_MAIN);

    s_lbl_song_hdr = lv_label_create(center);
    lv_label_set_text(s_lbl_song_hdr, "KO2 // LIVE");
    lv_obj_set_pos(s_lbl_song_hdr, 0, 0);
    lv_obj_set_style_text_color(s_lbl_song_hdr, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_song_hdr, &lv_font_montserrat_14, LV_PART_MAIN);

    /* Column Headers */
    const int sec_w = 104, lane_w = 82, gap = 6;
    for (int g = 0; g < KO2_GROUPS; g++) {
        lv_obj_t *lh = lv_label_create(center);
        lv_label_set_text(lh, LANE_NAMES[g]);
        lv_obj_set_pos(lh, sec_w + gap + g * (lane_w + gap), 24);
        lv_obj_set_style_text_color(lh, lv_color_hex(LANE_COLORS[g]), LV_PART_MAIN);
        lv_obj_set_style_text_font(lh, &lv_font_montserrat_12, LV_PART_MAIN);
    }

    /* 4 Section Rows */
    for (int si = 0; si < 4; si++) {
        int y = 44 + si * 58;
        char sn[20];
        snprintf(sn, sizeof(sn), "S%d", si + 1);
        s_sec_btns[si] = make_btn(center, sn, sec_w, 50, UI_COL_SURFACE_ALT, UI_COL_BORDER,
                                  UI_COL_TEXT, &lv_font_montserrat_12, on_sec_click,
                                  LV_EVENT_CLICKED, (void *)(uintptr_t)(si + 1));
        lv_obj_set_pos(s_sec_btns[si], 0, y);
        s_sec_lbls[si] = lv_obj_get_child(s_sec_btns[si], 0);

        for (int g = 0; g < KO2_GROUPS; g++) {
            char cn[8];
            snprintf(cn, sizeof(cn), "%c%d", 'A' + g, si + 1);
            uintptr_t packed = ((uintptr_t)(si + 1) << 4) | (uintptr_t)g;
            s_lane_cells[si][g] = make_btn(center, cn, lane_w, 50, UI_COL_SURFACE_ALT, UI_COL_BORDER,
                                           UI_COL_TEXT, &lv_font_montserrat_14, on_lane_cell_click,
                                           LV_EVENT_CLICKED, (void *)packed);
            lv_obj_set_pos(s_lane_cells[si][g], sec_w + gap + g * (lane_w + gap), y);
        }
    }

    /* Per-lane Mixer (MUTE / SOLO / ENERGY) */
    lv_obj_t *mix_lbl = lv_label_create(center);
    lv_label_set_text(mix_lbl, "LANE MIX");
    lv_obj_set_pos(mix_lbl, 0, 294);
    lv_obj_set_style_text_color(mix_lbl, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(mix_lbl, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int g = 0; g < KO2_GROUPS; g++) {
        int x = sec_w + gap + g * (lane_w + gap);
        s_btn_mute[g] = make_btn(center, "M", 38, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER,
                                 UI_COL_TEXT, &lv_font_montserrat_12, on_mute_click,
                                 LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_mute[g], x, 282);

        s_btn_solo[g] = make_btn(center, "S", 38, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER,
                                 UI_COL_TEXT, &lv_font_montserrat_12, on_solo_click,
                                 LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_solo[g], x + 44, 282);

        s_btn_energy[g] = make_btn(center, "100%", lane_w, 32, UI_COL_SURFACE_ALT, LANE_COLORS[g],
                                   UI_COL_TEXT, &lv_font_montserrat_12, on_energy_click,
                                   LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_energy[g], x, 322);
    }

    /* Momentary Performance Macros (Hold) */
    lv_obj_t *mac_hdr = lv_label_create(center);
    lv_label_set_text(mac_hdr, "HOLD PERFORMANCE MACROS");
    lv_obj_set_pos(mac_hdr, 0, 366);
    lv_obj_set_style_text_color(mac_hdr, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(mac_hdr, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int m = 0; m < KO2_MACRO_COUNT; m++) {
        s_btn_macro[m] = make_btn(center, MACRO_LABELS[m], 108, 60, UI_COL_SURFACE_ALT, UI_ACCENT_VJ,
                                  UI_COL_TEXT, &lv_font_montserrat_12, on_macro_event,
                                  LV_EVENT_ALL, (void *)(uintptr_t)m);
        lv_obj_set_pos(s_btn_macro[m], m * 114, 386);
    }

    /* ===== RIGHT PANEL: MASTER FX XY + 4x3 EP-133 PAD GRID (294 x 470) ===== */
    lv_obj_t *right = lv_obj_create(parent);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(right, 722, 62);
    lv_obj_set_size(right, 294, 470);
    lv_obj_set_style_bg_color(right, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(right, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(right, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(right, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(right, 10, LV_PART_MAIN);

    s_lbl_xy = lv_label_create(right);
    lv_label_set_text(s_lbl_xy, "FX XY  CC12:64  CC13:64");
    lv_obj_set_pos(s_lbl_xy, 0, 0);
    lv_obj_set_style_text_color(s_lbl_xy, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_xy, &lv_font_montserrat_12, LV_PART_MAIN);

    s_xy_pad = lv_obj_create(right);
    lv_obj_remove_flag(s_xy_pad, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_xy_pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_xy_pad, 0, 20);
    lv_obj_set_size(s_xy_pad, 272, 146);
    lv_obj_set_style_bg_color(s_xy_pad, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_xy_pad, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_xy_pad, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_xy_pad, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_xy_pad, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(s_xy_pad, on_xy_pad_event, LV_EVENT_ALL, NULL);

    /* Subtle crosshairs */
    lv_obj_t *ch_h = lv_obj_create(s_xy_pad);
    lv_obj_remove_flag(ch_h, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(ch_h, 270, 1);
    lv_obj_set_pos(ch_h, 0, 73);
    lv_obj_set_style_bg_color(ch_h, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(ch_h, 0, LV_PART_MAIN);

    lv_obj_t *ch_v = lv_obj_create(s_xy_pad);
    lv_obj_remove_flag(ch_v, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(ch_v, 1, 144);
    lv_obj_set_pos(ch_v, 136, 0);
    lv_obj_set_style_bg_color(ch_v, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(ch_v, 0, LV_PART_MAIN);

    s_xy_dot = lv_obj_create(s_xy_pad);
    lv_obj_remove_flag(s_xy_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_xy_dot, 18, 18);
    lv_obj_set_style_radius(s_xy_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_xy_dot, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_xy_dot, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_xy_dot, 2, LV_PART_MAIN);

    /* Group A..D selector tabs */
    static const char *G_TABS[4] = { "GRP A", "GRP B", "GRP C", "GRP D" };
    for (int g = 0; g < KO2_GROUPS; g++) {
        s_btn_grp_tab[g] = make_btn(right, G_TABS[g], 64, 30, UI_COL_SURFACE_ALT, LANE_COLORS[g],
                                    UI_COL_TEXT, &lv_font_montserrat_12, on_grp_tab_click,
                                    LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_grp_tab[g], g * 69, 176);
    }

    /* 4x3 EP-133 Physical Keypad Grid */
    for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
        int row = p / 3;
        int col = p % 3;
        s_pad_btns[p] = make_btn(right, ko2_pad_key_label((uint8_t)(p + 1)), 86, 54,
                                 UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                 &lv_font_montserrat_12, on_pad_press,
                                 LV_EVENT_PRESSED, (void *)(uintptr_t)(p + 1));
        lv_obj_set_pos(s_pad_btns[p], col * 93, 214 + row * 60);
        s_pad_lbls[p] = lv_obj_get_child(s_pad_btns[p], 0);
        lv_obj_set_style_text_align(s_pad_lbls[p], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    }

    refresh_setlist_ui();
    refresh_pad_labels();

    s_ui_timer = lv_timer_create(ui_sync_timer_cb, 45, NULL);
}

static void ko2_live_close(void)
{
    if (s_ui_timer) {
        lv_timer_delete(s_ui_timer);
        s_ui_timer = NULL;
    }
    s_btn_play = s_lbl_play = s_lbl_clock = s_bar_phrase = s_lbl_bpm = NULL;
    s_btn_swing = s_btn_mode = s_btn_quant = s_btn_sysex = NULL;
    s_setlist_box = s_lbl_song_hdr = s_xy_pad = s_xy_dot = s_lbl_xy = NULL;
    memset(s_song_btns, 0, sizeof(s_song_btns));
    memset(s_btn_morph, 0, sizeof(s_btn_morph));
    memset(s_sec_btns, 0, sizeof(s_sec_btns));
    memset(s_sec_lbls, 0, sizeof(s_sec_lbls));
    memset(s_lane_cells, 0, sizeof(s_lane_cells));
    memset(s_btn_mute, 0, sizeof(s_btn_mute));
    memset(s_btn_solo, 0, sizeof(s_btn_solo));
    memset(s_btn_energy, 0, sizeof(s_btn_energy));
    memset(s_btn_macro, 0, sizeof(s_btn_macro));
    memset(s_btn_grp_tab, 0, sizeof(s_btn_grp_tab));
    memset(s_pad_btns, 0, sizeof(s_pad_btns));
    memset(s_pad_lbls, 0, sizeof(s_pad_lbls));
}

static const app_desc_t s_desc = {
    .id = APP_ID_KO2_LIVE,
    .title = "KO2 // LIVE",
    .subtitle = "Full EP-133 MIDI cockpit, .ppak setlist, FX XY & macros",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_PLAY,
    .accent_hex = UI_ACCENT_VJ,
    .on_open = ko2_live_open,
    .on_close = ko2_live_close,
};

const app_desc_t *app_ko2_live_desc(void)
{
    return &s_desc;
}
