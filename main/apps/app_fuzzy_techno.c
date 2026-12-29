#include "app_registry.h"
#include "ui_theme.h"
#include "core/fuzzy_engine.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"

static const char *STYLE_NAMES[FUZZY_STYLE_COUNT] = {
    "BERLIN", "DETROIT", "ACID 303", "DUB", "SCHRANZ", "MINIMAL"
};
static const char *GRP_NAMES[KO2_GROUPS] = { "A DRUMS", "B BASS", "C ACID", "D ATMOS" };
static const uint32_t GRP_COLS[KO2_GROUPS] = { 0xFF5722, 0x00E5FF, 0xE040FB, 0xFFB300 };

static bool s_st_ready = false;
static lv_style_t s_card_st;
static lv_style_t s_btn_st;

static lv_timer_t *s_timer = NULL;
static lv_obj_t *s_btn_play = NULL;
static lv_obj_t *s_lbl_play = NULL;
static lv_obj_t *s_lbl_clock = NULL;
static lv_obj_t *s_lbl_bpm = NULL;
static lv_obj_t *s_btn_swing = NULL;
static lv_obj_t *s_step_leds[16];
static lv_obj_t *s_btn_styles[FUZZY_STYLE_COUNT];
static lv_obj_t *s_btn_trigs[KO2_GROUPS];
static lv_obj_t *s_btn_mutes[KO2_GROUPS];
static lv_obj_t *s_btn_evolve = NULL;
static lv_obj_t *s_btn_fxcc = NULL;
static lv_obj_t *s_xy_pad = NULL;
static lv_obj_t *s_xy_dot = NULL;
static lv_obj_t *s_lbl_xy = NULL;
static lv_obj_t *s_sl_dens = NULL;
static lv_obj_t *s_sl_acid = NULL;
static lv_obj_t *s_lbl_dens = NULL;
static lv_obj_t *s_lbl_acid = NULL;
static lv_obj_t *s_btn_build = NULL;
static lv_obj_t *s_btn_roll = NULL;
static lv_obj_t *s_btn_kdrop = NULL;
static lv_obj_t *s_lbl_status = NULL;

static fuzzy_snapshot_t s_prev;
static bool s_prev_valid = false;
static bool s_grp_lit[KO2_GROUPS];

static void init_styles(void)
{
    if (s_st_ready) return;
    lv_style_init(&s_card_st);
    lv_style_set_bg_color(&s_card_st, lv_color_hex(UI_COL_SURFACE));
    lv_style_set_bg_opa(&s_card_st, LV_OPA_COVER);
    lv_style_set_border_color(&s_card_st, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_card_st, 1);
    lv_style_set_radius(&s_card_st, 10);
    lv_style_set_pad_all(&s_card_st, 10);

    lv_style_init(&s_btn_st);
    lv_style_set_bg_color(&s_btn_st, lv_color_hex(UI_COL_SURFACE_ALT));
    lv_style_set_bg_opa(&s_btn_st, LV_OPA_COVER);
    lv_style_set_border_color(&s_btn_st, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_btn_st, 1);
    lv_style_set_radius(&s_btn_st, 8);
    lv_style_set_pad_all(&s_btn_st, 2);
    lv_style_set_shadow_width(&s_btn_st, 0);
    s_st_ready = true;
}

static lv_obj_t *make_fbtn(lv_obj_t *p, const char *txt, int w, int h, uint32_t bg, uint32_t bdr, uint32_t tc,
                           lv_event_cb_t cb, lv_event_code_t flt, void *ud)
{
    lv_obj_t *b = lv_button_create(p);
    lv_obj_add_style(b, &s_btn_st, LV_PART_MAIN);
    lv_obj_set_size(b, w, h);
    if (bg != UI_COL_SURFACE_ALT) lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    if (bdr != UI_COL_BORDER) lv_obj_set_style_border_color(b, lv_color_hex(bdr), LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, flt, ud);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(tc), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(l);
    return b;
}

/* -------------------- Event Handlers -------------------- */

static void on_play(lv_event_t *e) { (void)e; fuzzy_engine_toggle_play(); }
static void on_bpm(lv_event_t *e)
{
    fuzzy_snapshot_t st = { 0 };
    fuzzy_engine_get_snapshot(&st);
    fuzzy_engine_set_bpm(st.bpm + (float)(int)(intptr_t)lv_event_get_user_data(e));
}
static void on_tap(lv_event_t *e) { (void)e; fuzzy_engine_tap_tempo(); }
static void on_swing(lv_event_t *e)
{
    (void)e;
    fuzzy_snapshot_t st = { 0 };
    fuzzy_engine_get_snapshot(&st);
    fuzzy_engine_set_swing((st.swing < 4) ? 4 : (st.swing < 8) ? 8 : 0);
}
static void on_style(lv_event_t *e) { fuzzy_engine_set_style((fuzzy_style_t)(int)(intptr_t)lv_event_get_user_data(e)); }
static void on_mute(lv_event_t *e) { fuzzy_engine_toggle_mute((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }
static void on_trig_grp(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    uint8_t g = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    if (c == LV_EVENT_PRESSED) fuzzy_engine_trigger_group(g);
    else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) fuzzy_engine_release_group(g);
}
static void on_evolve(lv_event_t *e) { (void)e; fuzzy_engine_toggle_evolve(); }
static void on_fxcc(lv_event_t *e)   { (void)e; fuzzy_engine_toggle_fx_cc(); }
static void on_build(lv_event_t *e)  { (void)e; fuzzy_engine_trigger_build(); }
static void on_mutate(lv_event_t *e)
{
    (void)e;
    fuzzy_engine_mutate();
    if (s_lbl_status) lv_label_set_text(s_lbl_status, "Mutated fuzzy DNA seed!");
}
static void on_roll(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) fuzzy_engine_set_roll(true);
    else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) fuzzy_engine_set_roll(false);
}
static void on_kdrop(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) fuzzy_engine_set_kick_drop(true);
    else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) fuzzy_engine_set_kick_drop(false);
}
static void on_dens_sl(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    fuzzy_engine_set_density((float)lv_slider_get_value(sl) / 100.0f);
}
static void on_acid_sl(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    fuzzy_engine_set_acid((float)lv_slider_get_value(sl) / 100.0f);
}
static void on_save_ppak(lv_event_t *e)
{
    (void)e;
    char saved[SD_PATH_MAX] = { 0 };
    if (fuzzy_engine_save_ppak(saved, sizeof(saved)) == ESP_OK) {
        if (s_lbl_status) {
            char m[120];
            const char *fn = strrchr(saved, '/');
            snprintf(m, sizeof(m), "Captured -> /KO2/packs/%s (ready in KO2 // LIVE!)", fn ? fn + 1 : saved);
            lv_label_set_text(s_lbl_status, m);
        }
    } else if (s_lbl_status) {
        lv_label_set_text(s_lbl_status, "Save failed (check SD card)");
    }
}
static void on_xy(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c != LV_EVENT_PRESSED && c != LV_EVENT_PRESSING) return;
    lv_indev_t *ind = lv_indev_active();
    if (!ind || !s_xy_pad) return;
    lv_point_t pt;
    lv_indev_get_point(ind, &pt);
    lv_area_t a;
    lv_obj_get_coords(s_xy_pad, &a);
    int32_t w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    if (w > 0 && h > 0) {
        float nx = (float)(pt.x - a.x1) / (float)w;
        float ny = 1.0f - ((float)(pt.y - a.y1) / (float)h);
        fuzzy_engine_set_xy(nx, ny);
    }
}

/* -------------------- Differential UI Sync -------------------- */

static void sync_timer_cb(lv_timer_t *t)
{
    (void)t;
    fuzzy_snapshot_t st = { 0 };
    fuzzy_engine_get_snapshot(&st);
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
    bool f = !s_prev_valid;

    if (f || st.is_playing != s_prev.is_playing) {
        if (s_btn_play && s_lbl_play) {
            lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(st.is_playing ? UI_ACCENT_SETUP : UI_ACCENT_FUZZY), LV_PART_MAIN);
            lv_label_set_text(s_lbl_play, st.is_playing ? LV_SYMBOL_STOP " STOP" : LV_SYMBOL_PLAY " JAM!");
        }
    }
    if (f || st.cur_bar != s_prev.cur_bar || st.cur_step16 != s_prev.cur_step16) {
        if (s_lbl_clock) {
            char cb[24];
            snprintf(cb, sizeof(cb), "B%u.%u S%02u", st.cur_bar, st.cur_beat, st.cur_step16);
            lv_label_set_text(s_lbl_clock, cb);
        }
        int prev_i = s_prev.cur_step16 - 1;
        int cur_i = st.cur_step16 - 1;
        if (prev_i >= 0 && prev_i < 16 && s_step_leds[prev_i]) {
            lv_obj_set_style_bg_color(s_step_leds[prev_i], lv_color_hex((prev_i % 4 == 0) ? 0x263044 : UI_COL_BG), LV_PART_MAIN);
        }
        if (st.is_playing && cur_i >= 0 && cur_i < 16 && s_step_leds[cur_i]) {
            lv_obj_set_style_bg_color(s_step_leds[cur_i], lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
        }
    }
    if (f || fabsf(st.bpm - s_prev.bpm) > 0.2f) {
        if (s_lbl_bpm) {
            char bb[16];
            snprintf(bb, sizeof(bb), "%.0f", st.bpm);
            lv_label_set_text(s_lbl_bpm, bb);
        }
    }
    if (f || st.swing != s_prev.swing) {
        if (s_btn_swing) {
            char sb[12];
            snprintf(sb, sizeof(sb), "SW%u", (unsigned)st.swing);
            lv_label_set_text(lv_obj_get_child(s_btn_swing, 0), sb);
        }
    }
    if (f || st.style != s_prev.style) {
        for (int i = 0; i < FUZZY_STYLE_COUNT; i++) {
            if (s_btn_styles[i]) {
                bool act = ((int)st.style == i);
                lv_obj_set_style_bg_color(s_btn_styles[i], lv_color_hex(act ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
                lv_obj_set_style_text_color(lv_obj_get_child(s_btn_styles[i], 0), lv_color_hex(act ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
            }
        }
    }
    for (int g = 0; g < KO2_GROUPS; g++) {
        bool lit = (st.grp_flash_ms[g] > 0 && (now - st.grp_flash_ms[g]) < 120);
        if (f || st.muted[g] != s_prev.muted[g] || lit != s_grp_lit[g]) {
            s_grp_lit[g] = lit;
            if (s_btn_trigs[g]) {
                uint32_t tcol = lit ? GRP_COLS[g] : UI_COL_SURFACE_ALT;
                lv_obj_set_style_bg_color(s_btn_trigs[g], lv_color_hex(tcol), LV_PART_MAIN);
                lv_obj_set_style_text_color(lv_obj_get_child(s_btn_trigs[g], 0),
                                            lv_color_hex(lit ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
            }
            if (s_btn_mutes[g]) {
                lv_obj_set_style_bg_color(s_btn_mutes[g], lv_color_hex(st.muted[g] ? 0xC62828 : UI_COL_SURFACE_ALT), LV_PART_MAIN);
                lv_label_set_text(lv_obj_get_child(s_btn_mutes[g], 0), st.muted[g] ? "MUTE" : "ON");
            }
        }
    }
    if (f || st.auto_evolve != s_prev.auto_evolve) {
        if (s_btn_evolve) {
            lv_obj_set_style_bg_color(s_btn_evolve, lv_color_hex(st.auto_evolve ? UI_ACCENT_SETUP : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_evolve, 0), lv_color_hex(st.auto_evolve ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
            lv_label_set_text(lv_obj_get_child(s_btn_evolve, 0), st.auto_evolve ? "EVOLVE:ON" : "EVOLVE:OFF");
        }
    }
    if (f || st.send_fx_cc != s_prev.send_fx_cc) {
        if (s_btn_fxcc) {
            lv_obj_set_style_bg_color(s_btn_fxcc, lv_color_hex(st.send_fx_cc ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_fxcc, 0), lv_color_hex(st.send_fx_cc ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
            lv_label_set_text(lv_obj_get_child(s_btn_fxcc, 0), st.send_fx_cc ? "FX CC:ON" : "FX CC:OFF");
        }
    }
    if (f || st.tx_notes != s_prev.tx_notes || (now % 400) < 80) {
        if (s_lbl_status) {
            usb_midi_status_t ms = { 0 };
            usb_midi_get_status(&ms);
            char sb[112];
            if (ms.connected) {
                snprintf(sb, sizeof(sb), "USB TX:%u RX:%u ERR:%u | Note:%u (Ch%u)",
                         (unsigned)ms.tx_packets, (unsigned)ms.rx_packets, (unsigned)ms.tx_errors,
                         (unsigned)st.last_note, (unsigned)(ms.last_rx_ch + 1));
                lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(ms.tx_errors ? UI_ACCENT_PHOTO : UI_ACCENT_SETUP), LV_PART_MAIN);
            } else {
                snprintf(sb, sizeof(sb), "EP-133 NOT DETECTED ON USB-A!  (TX: %u internal)",
                         (unsigned)st.tx_notes);
                lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(0xFF8A80), LV_PART_MAIN);
            }
            lv_label_set_text(s_lbl_status, sb);
        }
    }
    if (f || fabsf(st.energy - s_prev.energy) > 0.005f || fabsf(st.chaos - s_prev.chaos) > 0.005f) {
        if (s_xy_pad && s_xy_dot) {
            int32_t w = lv_obj_get_width(s_xy_pad), h = lv_obj_get_height(s_xy_pad);
            if (w > 24 && h > 24) {
                lv_obj_set_pos(s_xy_dot, (int32_t)(st.energy * (float)(w - 24)), (int32_t)((1.0f - st.chaos) * (float)(h - 24)));
            }
        }
        if (s_lbl_xy) {
            char xb[64];
            snprintf(xb, sizeof(xb), "ENERGY: %d%%   |   CHAOS: %d%%",
                     (int)roundf(st.energy * 100.0f), (int)roundf(st.chaos * 100.0f));
            lv_label_set_text(s_lbl_xy, xb);
        }
    }
    if (f || fabsf(st.density - s_prev.density) > 0.01f) {
        if (s_lbl_dens) { char b[24]; snprintf(b, sizeof(b), "DENSITY: %d%%", (int)roundf(st.density * 100.0f)); lv_label_set_text(s_lbl_dens, b); }
        if (f && s_sl_dens) lv_slider_set_value(s_sl_dens, (int32_t)roundf(st.density * 100.0f), LV_ANIM_OFF);
    }
    if (f || fabsf(st.acid - s_prev.acid) > 0.01f) {
        if (s_lbl_acid) { char b[24]; snprintf(b, sizeof(b), "ACID / SYNTH: %d%%", (int)roundf(st.acid * 100.0f)); lv_label_set_text(s_lbl_acid, b); }
        if (f && s_sl_acid) lv_slider_set_value(s_sl_acid, (int32_t)roundf(st.acid * 100.0f), LV_ANIM_OFF);
    }
    if (f || st.build_active != s_prev.build_active) {
        if (s_btn_build) lv_obj_set_style_bg_color(s_btn_build, lv_color_hex(st.build_active ? UI_ACCENT_PHOTO : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }
    if (f || st.hold_roll != s_prev.hold_roll) {
        if (s_btn_roll) lv_obj_set_style_bg_color(s_btn_roll, lv_color_hex(st.hold_roll ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }
    if (f || st.hold_kick_drop != s_prev.hold_kick_drop) {
        if (s_btn_kdrop) lv_obj_set_style_bg_color(s_btn_kdrop, lv_color_hex(st.hold_kick_drop ? 0xD32F2F : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }

    s_prev = st;
    s_prev_valid = true;
}

static void fuzzy_techno_open(lv_obj_t *parent)
{
    init_styles();
    fuzzy_engine_init();
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    /* TOP TRANSPORT BAR */
    lv_obj_t *tbar = lv_obj_create(parent);
    lv_obj_remove_flag(tbar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(tbar, &s_card_st, LV_PART_MAIN);
    lv_obj_set_pos(tbar, 8, 6);
    lv_obj_set_size(tbar, 1008, 52);
    lv_obj_set_style_pad_hor(tbar, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(tbar, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(tbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tbar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_btn_play = make_fbtn(tbar, LV_SYMBOL_PLAY " JAM!", 100, 36, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, UI_COL_BG, on_play, LV_EVENT_CLICKED, NULL);
    s_lbl_play = lv_obj_get_child(s_btn_play, 0);

    s_lbl_clock = lv_label_create(tbar);
    lv_label_set_text(s_lbl_clock, "B1.1 S01");
    lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_clock, &lv_font_montserrat_16, LV_PART_MAIN);

    /* 16-step mini sequencer LED strip */
    lv_obj_t *leds = lv_obj_create(tbar);
    lv_obj_remove_flag(leds, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(leds, 290, 22);
    lv_obj_set_style_bg_opa(leds, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(leds, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(leds, 0, LV_PART_MAIN);
    for (int i = 0; i < 16; i++) {
        s_step_leds[i] = lv_obj_create(leds);
        lv_obj_remove_flag(s_step_leds[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(s_step_leds[i], i * 18, 3);
        lv_obj_set_size(s_step_leds[i], 14, 16);
        lv_obj_set_style_bg_color(s_step_leds[i], lv_color_hex((i % 4 == 0) ? 0x263044 : UI_COL_BG), LV_PART_MAIN);
        lv_obj_set_style_border_width(s_step_leds[i], 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(s_step_leds[i], lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_radius(s_step_leds[i], 3, LV_PART_MAIN);
    }

    make_fbtn(tbar, "-", 34, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_bpm, LV_EVENT_CLICKED, (void *)(intptr_t)-2);
    s_lbl_bpm = lv_label_create(tbar);
    lv_label_set_text(s_lbl_bpm, "136");
    lv_obj_set_style_text_color(s_lbl_bpm, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_bpm, &lv_font_montserrat_16, LV_PART_MAIN);
    make_fbtn(tbar, "+", 34, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_bpm, LV_EVENT_CLICKED, (void *)(intptr_t)2);
    make_fbtn(tbar, "TAP", 48, 34, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, on_tap, LV_EVENT_CLICKED, NULL);
    s_btn_swing = make_fbtn(tbar, "SW2", 52, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_swing, LV_EVENT_CLICKED, NULL);
    make_fbtn(tbar, LV_SYMBOL_SAVE " SAVE .PPAK", 124, 36, UI_ACCENT_SETUP, UI_ACCENT_SETUP, UI_COL_BG, on_save_ppak, LV_EVENT_CLICKED, NULL);

    /* LEFT: 6 FUZZY BRAINS + 4 GROUP MUTES */
    lv_obj_t *left = lv_obj_create(parent);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(left, &s_card_st, LV_PART_MAIN);
    lv_obj_set_pos(left, 8, 66);
    lv_obj_set_size(left, 236, 464);

    lv_obj_t *lh1 = lv_label_create(left);
    lv_label_set_text(lh1, "FUZZY GENRE BRAINS");
    lv_obj_set_pos(lh1, 0, 0);
    lv_obj_set_style_text_color(lh1, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(lh1, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int i = 0; i < FUZZY_STYLE_COUNT; i++) {
        s_btn_styles[i] = make_fbtn(left, STYLE_NAMES[i], 104, 44, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_COL_TEXT,
                                    on_style, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_styles[i], (i % 2) * 110, 22 + (i / 2) * 52);
    }

    lv_obj_t *lh2 = lv_label_create(left);
    lv_label_set_text(lh2, "TAP PAD = PLAY  |  MUTE");
    lv_obj_set_pos(lh2, 0, 192);
    lv_obj_set_style_text_color(lh2, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(lh2, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int g = 0; g < KO2_GROUPS; g++) {
        s_btn_trigs[g] = make_fbtn(left, GRP_NAMES[g], 150, 52, UI_COL_SURFACE_ALT, GRP_COLS[g], UI_COL_TEXT,
                                   on_trig_grp, LV_EVENT_ALL, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_trigs[g], 0, 214 + g * 58);

        s_btn_mutes[g] = make_fbtn(left, "ON", 58, 52, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                   on_mute, LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_mutes[g], 156, 214 + g * 58);
    }

    /* CENTER: LARGE ENERGY x CHAOS XY PERFORMANCE PAD */
    lv_obj_t *center = lv_obj_create(parent);
    lv_obj_remove_flag(center, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(center, &s_card_st, LV_PART_MAIN);
    lv_obj_set_pos(center, 252, 66);
    lv_obj_set_size(center, 456, 464);

    s_lbl_xy = lv_label_create(center);
    lv_label_set_text(s_lbl_xy, "ENERGY: 68%   |   CHAOS: 35%");
    lv_obj_set_pos(s_lbl_xy, 0, 4);
    lv_obj_set_style_text_color(s_lbl_xy, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_xy, &lv_font_montserrat_12, LV_PART_MAIN);

    s_btn_evolve = make_fbtn(center, "EVOLVE:ON", 92, 26, UI_ACCENT_SETUP, UI_ACCENT_SETUP, UI_COL_BG, on_evolve, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(s_btn_evolve, 248, 0);
    s_btn_fxcc = make_fbtn(center, "FX CC:ON", 88, 26, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, UI_COL_BG, on_fxcc, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(s_btn_fxcc, 346, 0);

    s_xy_pad = lv_obj_create(center);
    lv_obj_remove_flag(s_xy_pad, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_xy_pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_xy_pad, 0, 32);
    lv_obj_set_size(s_xy_pad, 434, 378);
    lv_obj_set_style_bg_color(s_xy_pad, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_xy_pad, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_xy_pad, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(s_xy_pad, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_xy_pad, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(s_xy_pad, on_xy, LV_EVENT_ALL, NULL);

    lv_obj_t *hint = lv_label_create(s_xy_pad);
    lv_label_set_text(hint, "DRAG TO MORPH\nX: ENERGY   |   Y: CHAOS");
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x283248), LV_PART_MAIN);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_center(hint);

    s_xy_dot = lv_obj_create(s_xy_pad);
    lv_obj_remove_flag(s_xy_dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_xy_dot, 24, 24);
    lv_obj_set_style_radius(s_xy_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_xy_dot, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_xy_dot, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_xy_dot, 2, LV_PART_MAIN);

    s_lbl_status = lv_label_create(center);
    lv_label_set_text(s_lbl_status, "Background play ON — leave app to drive GTA 6 Vice visuals live!");
    lv_obj_set_pos(s_lbl_status, 0, 420);
    lv_obj_set_width(s_lbl_status, 434);
    lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_status, &lv_font_montserrat_12, LV_PART_MAIN);

    /* RIGHT: DENSITY + ACID SLIDERS + 4 PERFORMANCE STUNTS */
    lv_obj_t *right = lv_obj_create(parent);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(right, &s_card_st, LV_PART_MAIN);
    lv_obj_set_pos(right, 716, 66);
    lv_obj_set_size(right, 300, 464);

    s_lbl_dens = lv_label_create(right);
    lv_label_set_text(s_lbl_dens, "DENSITY: 62%");
    lv_obj_set_pos(s_lbl_dens, 0, 4);
    lv_obj_set_style_text_color(s_lbl_dens, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_dens, &lv_font_montserrat_14, LV_PART_MAIN);

    s_sl_dens = lv_slider_create(right);
    lv_obj_set_pos(s_sl_dens, 6, 30);
    lv_obj_set_size(s_sl_dens, 266, 16);
    lv_slider_set_range(s_sl_dens, 0, 100);
    lv_obj_set_style_bg_color(s_sl_dens, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_sl_dens, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_sl_dens, lv_color_hex(UI_COL_TEXT), LV_PART_KNOB);
    lv_obj_add_event_cb(s_sl_dens, on_dens_sl, LV_EVENT_VALUE_CHANGED, NULL);

    s_lbl_acid = lv_label_create(right);
    lv_label_set_text(s_lbl_acid, "ACID / SYNTH: 48%");
    lv_obj_set_pos(s_lbl_acid, 0, 68);
    lv_obj_set_style_text_color(s_lbl_acid, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_acid, &lv_font_montserrat_14, LV_PART_MAIN);

    s_sl_acid = lv_slider_create(right);
    lv_obj_set_pos(s_sl_acid, 6, 94);
    lv_obj_set_size(s_sl_acid, 266, 16);
    lv_slider_set_range(s_sl_acid, 0, 100);
    lv_obj_set_style_bg_color(s_sl_acid, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_sl_acid, lv_color_hex(UI_ACCENT_WAVE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_sl_acid, lv_color_hex(UI_COL_TEXT), LV_PART_KNOB);
    lv_obj_add_event_cb(s_sl_acid, on_acid_sl, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *sh = lv_label_create(right);
    lv_label_set_text(sh, "LIVE PERFORMANCE STUNTS");
    lv_obj_set_pos(sh, 0, 140);
    lv_obj_set_style_text_color(sh, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(sh, &lv_font_montserrat_12, LV_PART_MAIN);

    s_btn_build = make_fbtn(right, "4B BUILD\n(AUTO DROP)", 134, 126, UI_COL_SURFACE_ALT, UI_ACCENT_PHOTO, UI_COL_TEXT, on_build, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(s_btn_build, 0, 164);
    s_btn_roll  = make_fbtn(right, "SNARE ROLL\n(HOLD)", 134, 126, UI_COL_SURFACE_ALT, UI_ACCENT_VJ, UI_COL_TEXT, on_roll, LV_EVENT_ALL, NULL);
    lv_obj_set_pos(s_btn_roll, 144, 164);
    s_btn_kdrop = make_fbtn(right, "KICK DROP\n(HOLD)", 134, 126, UI_COL_SURFACE_ALT, 0xD32F2F, UI_COL_TEXT, on_kdrop, LV_EVENT_ALL, NULL);
    lv_obj_set_pos(s_btn_kdrop, 0, 304);
    lv_obj_t *bm = make_fbtn(right, "MUTATE\nNEW DNA", 134, 126, UI_COL_SURFACE_ALT, UI_ACCENT_WAVE, UI_COL_TEXT, on_mutate, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bm, 144, 304);

    s_prev_valid = false;
    memset(s_grp_lit, 0, sizeof(s_grp_lit));
    sync_timer_cb(NULL);
    s_timer = lv_timer_create(sync_timer_cb, 70, NULL);
}

static void fuzzy_techno_close(void)
{
    /* NOTE: fuzzy_engine keeps playing in background so you can drive GTA6 Vice / AI Art! */
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_btn_play = s_lbl_play = s_lbl_clock = s_lbl_bpm = s_btn_swing = NULL;
    s_btn_evolve = s_btn_fxcc = NULL;
    s_xy_pad = s_xy_dot = s_lbl_xy = s_sl_dens = s_sl_acid = s_lbl_dens = s_lbl_acid = NULL;
    s_btn_build = s_btn_roll = s_btn_kdrop = s_lbl_status = NULL;
    memset(s_step_leds, 0, sizeof(s_step_leds));
    memset(s_btn_styles, 0, sizeof(s_btn_styles));
    memset(s_btn_trigs, 0, sizeof(s_btn_trigs));
    memset(s_btn_mutes, 0, sizeof(s_btn_mutes));
}

static const app_desc_t s_desc = {
    .id = APP_ID_FUZZY_TECHNO,
    .title = "Fuzzy Techno",
    .subtitle = "Live fuzzy MIDI jammer, XY pad & .ppak capture",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_AUDIO,
    .accent_hex = UI_ACCENT_FUZZY,
    .on_open = fuzzy_techno_open,
    .on_close = fuzzy_techno_close,
};

const app_desc_t *app_fuzzy_techno_desc(void)
{
    return &s_desc;
}
