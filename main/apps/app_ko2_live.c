#include "app_registry.h"
#include "ui_theme.h"
#include "core/ko2_sequencer.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"
#include "core/wifi_manager.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"

typedef enum {
    KO2_VIEW_PERFORM = 0,
    KO2_VIEW_EDIT,
    KO2_VIEW_STRUDEL,
    KO2_VIEW_NEW_HW,
} ko2_view_t;

static const uint32_t LANE_COLORS[KO2_GROUPS] = { 0xFF5722, 0x00E5FF, 0xE040FB, 0xFFB300 };
static const char *LANE_NAMES[KO2_GROUPS] = { "A DRUMS", "B BASS", "C SYNTH", "D ATMOS" };
static const char *MORPH_LABELS[5] = { "ORIG", "BERLIN", "DETROIT", "DUB", "BREAK" };
static const ko2_genre_morph_t MORPH_VALUES[5] = {
    KO2_MORPH_ORIGINAL, KO2_MORPH_BERLIN_TECHNO, KO2_MORPH_DETROIT_ELECTRO,
    KO2_MORPH_DUB_TECHNO, KO2_MORPH_BREAKBEAT
};
static const char *MACRO_LABELS[KO2_MACRO_COUNT] = { "KICK DROP", "CLAP ROLL", "STUTTER", "BREAK" };

static lv_timer_t *s_ui_timer = NULL;
static ko2_view_t s_view = KO2_VIEW_PERFORM;
static uint8_t s_selected_pad_group = 0;

/* Top view switcher + transport */
static lv_obj_t *s_btn_views[4];
static lv_obj_t *s_panes[4];
static lv_obj_t *s_btn_play = NULL;
static lv_obj_t *s_lbl_play = NULL;
static lv_obj_t *s_lbl_clock = NULL;
static lv_obj_t *s_bar_phrase = NULL;
static lv_obj_t *s_lbl_bpm = NULL;
static lv_obj_t *s_btn_swing = NULL;
static lv_obj_t *s_btn_mode = NULL;
static lv_obj_t *s_btn_quant = NULL;
static lv_obj_t *s_btn_sysex = NULL;

/* Perform pane */
static lv_obj_t *s_setlist_box = NULL;
static lv_obj_t *s_song_btns[KO2_MAX_SONGS];
static lv_obj_t *s_btn_morph[5];
static lv_obj_t *s_lbl_song_hdr = NULL;
static lv_obj_t *s_sec_btns[4];
static lv_obj_t *s_sec_lbls[4];
static lv_obj_t *s_lane_cells[4][KO2_GROUPS];
static lv_obj_t *s_btn_mute[KO2_GROUPS];
static lv_obj_t *s_btn_solo[KO2_GROUPS];
static lv_obj_t *s_btn_energy[KO2_GROUPS];
static lv_obj_t *s_btn_macro[KO2_MACRO_COUNT];
static lv_obj_t *s_xy_pad = NULL;
static lv_obj_t *s_xy_dot = NULL;
static lv_obj_t *s_lbl_xy = NULL;
static lv_obj_t *s_btn_grp_tab[KO2_GROUPS];
static lv_obj_t *s_pad_btns[KO2_PADS_PER_GROUP];
static lv_obj_t *s_pad_lbls[KO2_PADS_PER_GROUP];

/* Step Editor pane (Android EDIT) */
static uint8_t s_ed_sec = 1;
static uint8_t s_ed_grp = 0;
static uint8_t s_ed_bar = 0;
static uint8_t s_ed_page = 1; /* 0 = pads 1..6, 1 = pads 7..12 (kicks/claps/hats!) */
static lv_obj_t *s_ed_sec_btns[4];
static lv_obj_t *s_ed_grp_btns[4];
static lv_obj_t *s_ed_bar_btns[4];
static lv_obj_t *s_ed_page_btn = NULL;
static lv_obj_t *s_ed_row_lbls[6];
static lv_obj_t *s_ed_cells[6][16];
static lv_obj_t *s_lbl_ed_status = NULL;

/* Strudel Euclidean Composer pane (Android STRUDEL) */
static uint8_t s_eu_params[6] = { 4, 2, 8, 5, 3, 2 }; /* Kick, Clap, Hat, Bass, Synth, Rot */
static lv_obj_t *s_eu_val_lbls[6];
static lv_obj_t *s_lbl_eu_code = NULL;

/* New Song / Hardware / Sample Browser pane */
static int s_new_style = 0;
static uint8_t s_new_slot = 5;
static float s_new_bpm = 136.0f;
static lv_obj_t *s_lbl_new_cfg = NULL;
static lv_obj_t *s_lbl_hw_status = NULL;
static lv_obj_t *s_sample_list = NULL;

static void refresh_setlist_ui(void);
static void refresh_pad_labels(void);
static void refresh_step_editor_ui(void);
static void refresh_strudel_ui(void);
static void refresh_sample_list(const char *cat);

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, int w, int h,
                          uint32_t bg, uint32_t border, uint32_t txt_col,
                          const lv_font_t *font, lv_event_cb_t cb, lv_event_code_t filter, void *udata)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    lv_obj_set_style_border_width(b, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(b, 7, LV_PART_MAIN);
    lv_obj_set_style_pad_all(b, 2, LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, filter, udata);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(txt_col), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_center(l);
    return b;
}

static void switch_view(ko2_view_t v)
{
    s_view = v;
    for (int i = 0; i < 4; i++) {
        if (s_panes[i]) {
            if (i == (int)v) lv_obj_remove_flag(s_panes[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(s_panes[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_btn_views[i]) {
            bool act = (i == (int)v);
            lv_obj_set_style_bg_color(s_btn_views[i],
                                      lv_color_hex(act ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_views[i], 0),
                                        lv_color_hex(act ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
        }
    }
    if (v == KO2_VIEW_EDIT) refresh_step_editor_ui();
    if (v == KO2_VIEW_STRUDEL) refresh_strudel_ui();
}

/* -------------------- Transport & Perform Callbacks -------------------- */

static void on_view_click(lv_event_t *e) { switch_view((ko2_view_t)(intptr_t)lv_event_get_user_data(e)); }
static void on_play_click(lv_event_t *e) { (void)e; ko2_seq_toggle_play(); }
static void on_bpm_delta(lv_event_t *e)
{
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    ko2_seq_set_bpm(st.bpm + (float)(int)(intptr_t)lv_event_get_user_data(e));
}
static void on_tap_click(lv_event_t *e) { (void)e; ko2_seq_tap_tempo(); }
static void on_swing_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    ko2_seq_set_swing((st.swing_ticks < 4) ? 4 : (st.swing_ticks < 8) ? 8 : (st.swing_ticks < 12) ? 12 : 0);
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
    ko2_seq_select_song((int)(intptr_t)lv_event_get_user_data(e));
    refresh_pad_labels();
    refresh_step_editor_ui();
}
static void on_rescan_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_rescan_setlist();
    refresh_setlist_ui();
    refresh_pad_labels();
}
static void on_sync_nas_click(lv_event_t *e) { (void)e; wifi_manager_sync_synology_packs(); }
static void on_morph_click(lv_event_t *e) { ko2_seq_morph_genre(MORPH_VALUES[(int)(intptr_t)lv_event_get_user_data(e)]); }
static void on_sec_click(lv_event_t *e) { ko2_seq_cue_section((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }
static void on_lane_cell_click(lv_event_t *e)
{
    uintptr_t p = (uintptr_t)lv_event_get_user_data(e);
    ko2_seq_cue_lane((uint8_t)(p & 0x0F), (uint8_t)((p >> 4) & 0x0F));
}
static void on_mute_click(lv_event_t *e) { ko2_seq_toggle_mute((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }
static void on_solo_click(lv_event_t *e) { ko2_seq_toggle_solo((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }
static void on_energy_click(lv_event_t *e) { ko2_seq_cycle_energy((uint8_t)(uintptr_t)lv_event_get_user_data(e)); }

static void on_macro_event(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    ko2_macro_t m = (ko2_macro_t)(uintptr_t)lv_event_get_user_data(e);
    if (c == LV_EVENT_PRESSED) ko2_seq_set_macro(m, true);
    else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) ko2_seq_set_macro(m, false);
}

static void on_xy_pad_event(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c != LV_EVENT_PRESSED && c != LV_EVENT_PRESSING) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev || !s_xy_pad) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    lv_area_t area;
    lv_obj_get_coords(s_xy_pad, &area);
    int32_t w = lv_area_get_width(&area), h = lv_area_get_height(&area);
    if (w <= 0 || h <= 0) return;
    float nx = (float)(pt.x - area.x1) / (float)w;
    float ny = 1.0f - ((float)(pt.y - area.y1) / (float)h);
    ko2_seq_set_fx_xy(nx, ny);
}

static void on_grp_tab_click(lv_event_t *e) { s_selected_pad_group = (uint8_t)(uintptr_t)lv_event_get_user_data(e); refresh_pad_labels(); }
static void on_pad_press(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_PRESSED) return;
    ko2_seq_fire_manual_pad(s_selected_pad_group, (uint8_t)(uintptr_t)lv_event_get_user_data(e), 118);
}

/* -------------------- Step Editor Callbacks -------------------- */

static void refresh_step_editor_ui(void)
{
    if (!s_ed_cells[0][0]) return;
    const ko2_song_t *song = ko2_seq_get_active_song();
    for (int i = 0; i < 4; i++) {
        if (s_ed_sec_btns[i]) lv_obj_set_style_bg_color(s_ed_sec_btns[i], lv_color_hex((s_ed_sec == i + 1) ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        if (s_ed_grp_btns[i]) lv_obj_set_style_bg_color(s_ed_grp_btns[i], lv_color_hex((s_ed_grp == i) ? LANE_COLORS[i] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        if (s_ed_bar_btns[i]) lv_obj_set_style_bg_color(s_ed_bar_btns[i], lv_color_hex((s_ed_bar == i) ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
    }
    if (s_ed_page_btn) {
        lv_label_set_text(lv_obj_get_child(s_ed_page_btn, 0), s_ed_page == 0 ? "PADS 1-6" : "PADS 7-12");
    }

    for (int r = 0; r < 6; r++) {
        uint8_t pad = (uint8_t)((s_ed_page * 6) + r + 1);
        if (s_ed_row_lbls[r]) {
            const char *nm = (song && song->pads[s_ed_grp][pad - 1].active) ? song->pads[s_ed_grp][pad - 1].name : "";
            char lb[32];
            snprintf(lb, sizeof(lb), "%s %s", ko2_pad_key_label(pad), nm);
            lv_label_set_text(s_ed_row_lbls[r], lb);
        }
        for (int st = 0; st < 16; st++) {
            bool on = ko2_seq_get_step_hit(s_ed_sec, s_ed_grp, s_ed_bar, pad, (uint8_t)st);
            uint32_t off_col = ((st / 4) % 2 == 0) ? UI_COL_SURFACE_ALT : 0x161B26;
            lv_obj_set_style_bg_color(s_ed_cells[r][st], lv_color_hex(on ? LANE_COLORS[s_ed_grp] : off_col), LV_PART_MAIN);
        }
    }
}

static void on_ed_sec(lv_event_t *e) { s_ed_sec = (uint8_t)(uintptr_t)lv_event_get_user_data(e); refresh_step_editor_ui(); }
static void on_ed_grp(lv_event_t *e) { s_ed_grp = (uint8_t)(uintptr_t)lv_event_get_user_data(e); refresh_step_editor_ui(); }
static void on_ed_bar(lv_event_t *e) { s_ed_bar = (uint8_t)(uintptr_t)lv_event_get_user_data(e); refresh_step_editor_ui(); }
static void on_ed_page(lv_event_t *e) { (void)e; s_ed_page = s_ed_page ? 0 : 1; refresh_step_editor_ui(); }

static void on_ed_cell_click(lv_event_t *e)
{
    uintptr_t packed = (uintptr_t)lv_event_get_user_data(e);
    uint8_t r = (uint8_t)((packed >> 5) & 0x07);
    uint8_t st = (uint8_t)(packed & 0x1F);
    uint8_t pad = (uint8_t)(s_ed_page * 6 + r + 1);
    bool on = ko2_seq_toggle_step_hit(s_ed_sec, s_ed_grp, s_ed_bar, pad, st);
    if (on) ko2_seq_fire_manual_pad(s_ed_grp, pad, 110);
    refresh_step_editor_ui();
}

static void on_ed_copy_b1(lv_event_t *e)
{
    (void)e;
    ko2_seq_copy_bar1_to_all(s_ed_sec, s_ed_grp);
    if (s_lbl_ed_status) lv_label_set_text(s_lbl_ed_status, "Copied Bar 1 -> Bars 2-4!");
    refresh_step_editor_ui();
}

static void on_ed_clear_bar(lv_event_t *e)
{
    (void)e;
    ko2_seq_clear_bar(s_ed_sec, s_ed_grp, s_ed_bar);
    if (s_lbl_ed_status) lv_label_set_text(s_lbl_ed_status, "Cleared active bar.");
    refresh_step_editor_ui();
}

static void on_ed_save_ppak(lv_event_t *e)
{
    (void)e;
    char saved[SD_PATH_MAX] = { 0 };
    if (ko2_seq_save_active_song_to_sd(saved, sizeof(saved)) == ESP_OK) {
        if (s_lbl_ed_status) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Saved: %s", saved);
            lv_label_set_text(s_lbl_ed_status, msg);
        }
    } else if (s_lbl_ed_status) {
        lv_label_set_text(s_lbl_ed_status, "Save failed (format/mount SD card first)");
    }
}

/* -------------------- Strudel / Euclidean Composer Callbacks -------------------- */

static void refresh_strudel_ui(void)
{
    for (int i = 0; i < 6; i++) {
        if (s_eu_val_lbls[i]) {
            char b[12];
            snprintf(b, sizeof(b), "%u", (unsigned)s_eu_params[i]);
            lv_label_set_text(s_eu_val_lbls[i], b);
        }
    }
    if (s_lbl_eu_code) {
        char code[256];
        snprintf(code, sizeof(code),
                 "stack(\n"
                 "  s(\"bd(%u,16)\"), s(\"cp(%u,16,4)\"), s(\"hh(%u,16,%u)\"),\n"
                 "  s(\"bass(%u,16,%u)\"), s(\"synth(%u,16)\")\n"
                 ")  // Compiles live into active 4-bar Section!",
                 s_eu_params[0], s_eu_params[1], s_eu_params[2], s_eu_params[5],
                 s_eu_params[3], s_eu_params[5], s_eu_params[4]);
        lv_label_set_text(s_lbl_eu_code, code);
    }
}

static void on_eu_delta(lv_event_t *e)
{
    intptr_t packed = (intptr_t)lv_event_get_user_data(e);
    int idx = (int)((packed >> 4) & 0x0F);
    int delta = (packed & 1) ? 1 : -1;
    if (idx >= 0 && idx < 6) {
        int v = (int)s_eu_params[idx] + delta;
        if (v < 0) v = 0;
        if (v > 16) v = 16;
        s_eu_params[idx] = (uint8_t)v;
        refresh_strudel_ui();
        ko2_seq_snapshot_t st = { 0 };
        ko2_seq_get_snapshot(&st);
        ko2_seq_apply_euclidean(st.active_section, s_eu_params[0], s_eu_params[1], s_eu_params[2],
                                s_eu_params[3], s_eu_params[4], s_eu_params[5]);
    }
}

static void on_strudel_preset(lv_event_t *e)
{
    int pid = (int)(intptr_t)lv_event_get_user_data(e);
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    ko2_seq_apply_strudel_preset(st.active_section, pid);
    static const uint8_t P_VALS[6][6] = {
        {4,2,8,5,3,2}, {3,2,11,5,4,1}, {4,2,12,7,5,3},
        {5,3,7,5,3,2}, {5,4,13,4,3,5}, {4,1,6,3,2,2}
    };
    if (pid >= 0 && pid < 6) memcpy(s_eu_params, P_VALS[pid], 6);
    refresh_strudel_ui();
}

/* -------------------- New Song / Hardware / Samples Callbacks -------------------- */

static void refresh_new_cfg_lbl(void)
{
    if (!s_lbl_new_cfg) return;
    static const char *STYLES[6] = { "Berlin 4x4", "Detroit Electro", "Acid 303", "Dub Minimal", "Breakbeat", "Blank Slate" };
    char b[96];
    snprintf(b, sizeof(b), "Style: %s  |  BPM: %.0f  |  EP-133 Slot: P0%u",
             STYLES[s_new_style % 6], s_new_bpm, (unsigned)s_new_slot);
    lv_label_set_text(s_lbl_new_cfg, b);
}

static void on_new_style(lv_event_t *e) { s_new_style = (int)(intptr_t)lv_event_get_user_data(e); refresh_new_cfg_lbl(); }
static void on_new_bpm(lv_event_t *e)
{
    s_new_bpm += (float)(int)(intptr_t)lv_event_get_user_data(e);
    if (s_new_bpm < 70.0f) s_new_bpm = 70.0f;
    if (s_new_bpm > 180.0f) s_new_bpm = 180.0f;
    refresh_new_cfg_lbl();
}
static void on_new_slot(lv_event_t *e) { s_new_slot = (uint8_t)(uintptr_t)lv_event_get_user_data(e); refresh_new_cfg_lbl(); }

static void on_create_new_song(lv_event_t *e)
{
    (void)e;
    static int s_seq_num = 1;
    char title[40];
    snprintf(title, sizeof(title), "Studio Jam #%d", s_seq_num++);
    if (ko2_seq_create_new_song(title, s_new_bpm, s_new_slot, s_new_style) >= 0) {
        refresh_setlist_ui();
        refresh_pad_labels();
        switch_view(KO2_VIEW_EDIT);
    }
}

static void on_hw_open_proj(lv_event_t *e)
{
    uint8_t p = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    esp_err_t err = usb_midi_ep133_open_project(p);
    if (s_lbl_hw_status) {
        char msg[80];
        snprintf(msg, sizeof(msg), (err == ESP_OK) ? "Sent SysEx Open Project P0%u to KO2!" : "Connect EP-133 to USB-A first", p);
        lv_label_set_text(s_lbl_hw_status, msg);
    }
}

static void refresh_sample_list(const char *cat)
{
    if (!s_sample_list) return;
    lv_obj_clean(s_sample_list);
    if (!sd_storage_is_mounted()) {
        lv_obj_t *l = lv_label_create(s_sample_list);
        lv_label_set_text(l, "SD not mounted yet.");
        return;
    }
    char dir[SD_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/%s", sd_storage_samples_dir(), cat);
    sd_file_entry_t *ents = heap_caps_calloc(64, sizeof(sd_file_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ents) return;
    static const char *const exts[] = { ".wav" };
    size_t n = sd_storage_scan_dir(dir, exts, 1, ents, 64);
    if (n == 0) {
        lv_obj_t *l = lv_label_create(s_sample_list);
        char b[80];
        snprintf(b, sizeof(b), "0 WAVs in /KO2/samples/%s", cat);
        lv_label_set_text(l, b);
        lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    } else {
        for (size_t i = 0; i < n; i++) {
            lv_obj_t *l = lv_label_create(s_sample_list);
            char row[168];
            snprintf(row, sizeof(row), LV_SYMBOL_AUDIO "  %s  (%.0f KB)", ents[i].name, (float)ents[i].size_bytes / 1024.0f);
            lv_label_set_text(l, row);
            lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
            lv_obj_set_width(l, 420);
            lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
        }
    }
    free(ents);
}

static void on_sample_cat(lv_event_t *e) { refresh_sample_list((const char *)lv_event_get_user_data(e)); }

/* -------------------- Dynamic UI Sync -------------------- */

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
        char buf[96];
        snprintf(buf, sizeof(buf), "P0%u %s\n%s  %.0f BPM", (unsigned)s->project_num, s->title, s->key, s->bpm);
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
        if (s_btn_grp_tab[g]) {
            lv_obj_set_style_bg_color(s_btn_grp_tab[g], lv_color_hex((g == s_selected_pad_group) ? LANE_COLORS[g] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
    }
    for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
        if (!s_pad_lbls[p]) continue;
        const char *k = ko2_pad_key_label((uint8_t)(p + 1));
        const char *nm = (song && song->pads[s_selected_pad_group][p].active) ? song->pads[s_selected_pad_group][p].name : "";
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

    if (s_btn_play && s_lbl_play) {
        lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(st.is_playing ? UI_ACCENT_SETUP : UI_ACCENT_VJ), LV_PART_MAIN);
        lv_label_set_text(s_lbl_play, st.is_playing ? LV_SYMBOL_STOP " STOP" : LV_SYMBOL_PLAY " PLAY");
    }
    if (s_lbl_clock) {
        char cbuf[24];
        snprintf(cbuf, sizeof(cbuf), "B%u.%u S%02u", st.cur_bar, st.cur_beat, st.cur_step16);
        lv_label_set_text(s_lbl_clock, cbuf);
    }
    if (s_bar_phrase) lv_bar_set_value(s_bar_phrase, (int32_t)(st.phrase_progress * 100.0f), LV_ANIM_OFF);
    if (s_lbl_bpm) {
        char bbuf[16];
        snprintf(bbuf, sizeof(bbuf), "%.0f", st.bpm);
        lv_label_set_text(s_lbl_bpm, bbuf);
    }
    if (s_btn_swing) {
        char swb[12];
        snprintf(swb, sizeof(swb), "SW%u", st.swing_ticks);
        lv_label_set_text(lv_obj_get_child(s_btn_swing, 0), swb);
    }
    if (s_btn_mode) lv_label_set_text(lv_obj_get_child(s_btn_mode, 0), st.perf_mode == KO2_PERF_LOOP ? "LOOP" : "FLOW");
    if (s_btn_quant) lv_label_set_text(lv_obj_get_child(s_btn_quant, 0), st.quantize_bars == 4 ? "4B" : "1B");
    if (s_btn_sysex) lv_obj_set_style_border_color(s_btn_sysex, lv_color_hex(st.sysex_auto_switch ? UI_ACCENT_SETUP : UI_COL_BORDER), LV_PART_MAIN);

    if (s_view == KO2_VIEW_PERFORM) {
        size_t cnt = ko2_seq_get_song_count();
        for (size_t i = 0; i < cnt && i < KO2_MAX_SONGS; i++) {
            if (!s_song_btns[i]) continue;
            bool act = ((int)i == st.active_song_idx);
            lv_obj_set_style_border_color(s_song_btns[i], lv_color_hex(act ? UI_ACCENT_VJ : UI_COL_BORDER), LV_PART_MAIN);
            lv_obj_set_style_bg_color(s_song_btns[i], lv_color_hex(act ? 0x291E1B : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
        if (s_lbl_song_hdr && song) {
            char hbuf[80];
            snprintf(hbuf, sizeof(hbuf), "P0%u  %s  |  %s  |  FX:%s", song->project_num, song->title, song->key, song->fx_name);
            lv_label_set_text(s_lbl_song_hdr, hbuf);
        }
        for (int i = 0; i < 5; i++) {
            if (s_btn_morph[i]) lv_obj_set_style_bg_color(s_btn_morph[i], lv_color_hex((st.active_morph == MORPH_VALUES[i]) ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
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
                lv_obj_set_style_bg_color(s_sec_btns[si], lv_color_hex(sec_act ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
                lv_obj_set_style_border_color(s_sec_btns[si], lv_color_hex(sec_cue ? UI_ACCENT_PHOTO : (sec_act ? UI_ACCENT_VJ : UI_COL_BORDER)), LV_PART_MAIN);
            }
            for (int g = 0; g < KO2_GROUPS; g++) {
                lv_obj_t *cell = s_lane_cells[si][g];
                if (!cell) continue;
                bool act = (st.lane_section[g] == sidx);
                bool cue = (st.queued_lane[g] == sidx || st.queued_section == sidx);
                lv_obj_set_style_bg_color(cell, lv_color_hex(act ? LANE_COLORS[g] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
                lv_obj_set_style_border_color(cell, lv_color_hex(cue ? UI_ACCENT_PHOTO : (act ? LANE_COLORS[g] : UI_COL_BORDER)), LV_PART_MAIN);
            }
        }
        for (int g = 0; g < KO2_GROUPS; g++) {
            if (s_btn_mute[g]) lv_obj_set_style_bg_color(s_btn_mute[g], lv_color_hex(st.muted[g] ? 0xD32F2F : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            if (s_btn_solo[g]) lv_obj_set_style_bg_color(s_btn_solo[g], lv_color_hex(st.soloed[g] ? UI_ACCENT_PHOTO : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            if (s_btn_energy[g]) {
                char eb[12];
                snprintf(eb, sizeof(eb), "%d%%", (int)roundf(st.energy[g] * 100.0f));
                lv_label_set_text(lv_obj_get_child(s_btn_energy[g], 0), eb);
            }
        }
        for (int m = 0; m < KO2_MACRO_COUNT; m++) {
            if (s_btn_macro[m]) lv_obj_set_style_bg_color(s_btn_macro[m], lv_color_hex(st.macros[m] ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
        if (s_xy_pad && s_xy_dot) {
            int32_t pw = lv_obj_get_width(s_xy_pad), ph = lv_obj_get_height(s_xy_pad);
            lv_obj_set_pos(s_xy_dot, (int32_t)(st.fx_x * (float)(pw - 18)), (int32_t)((1.0f - st.fx_y) * (float)(ph - 18)));
        }
        if (s_lbl_xy) {
            char xyb[40];
            snprintf(xyb, sizeof(xyb), "FX XY  CC12:%u  CC13:%u",
                     (unsigned)roundf(st.fx_x * 127.0f), (unsigned)roundf(st.fx_y * 127.0f));
            lv_label_set_text(s_lbl_xy, xyb);
        }
        for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
            if (!s_pad_btns[p]) continue;
            uint32_t age = now - st.pad_flash_ms[s_selected_pad_group][p];
            bool lit = (st.pad_flash_ms[s_selected_pad_group][p] > 0 && age < 130);
            lv_obj_set_style_bg_color(s_pad_btns[p], lv_color_hex(lit ? LANE_COLORS[s_selected_pad_group] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
    } else if (s_view == KO2_VIEW_EDIT) {
        /* Highlight live playhead step column inside Step Editor */
        int cur_col = (st.is_playing && st.cur_bar == (s_ed_bar + 1)) ? (int)(st.cur_step16 - 1) : -1;
        for (int st_i = 0; st_i < 16; st_i++) {
            bool is_ph = (st_i == cur_col);
            for (int r = 0; r < 6; r++) {
                if (s_ed_cells[r][st_i]) {
                    lv_obj_set_style_border_color(s_ed_cells[r][st_i],
                                                  lv_color_hex(is_ph ? 0xFFFFFF : UI_COL_BORDER), LV_PART_MAIN);
                    lv_obj_set_style_border_width(s_ed_cells[r][st_i], is_ph ? 2 : 1, LV_PART_MAIN);
                }
            }
        }
    }
}

/* -------------------- Build Views -------------------- */

static lv_obj_t *make_pane(lv_obj_t *parent)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(p, 0, 58);
    lv_obj_set_size(p, UI_SCREEN_WIDTH, UI_CONTENT_HEIGHT - 58);
    lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(p, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(p, 0, LV_PART_MAIN);
    return p;
}

static void build_perform_pane(lv_obj_t *pane)
{
    /* LEFT: SETLIST & MORPH */
    lv_obj_t *left = lv_obj_create(pane);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(left, 8, 4);
    lv_obj_set_size(left, 224, 470);
    lv_obj_set_style_bg_color(left, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(left, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(left, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(left, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(left, 8, LV_PART_MAIN);

    lv_obj_t *l_hdr = lv_label_create(left);
    lv_label_set_text(l_hdr, "SETLIST (SD PACKS & BACKUPS)");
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
    make_btn(sd_row, "RESCAN SD", 98, 32, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_ACCENT_SETUP, &lv_font_montserrat_12, on_rescan_click, LV_EVENT_CLICKED, NULL);
    make_btn(sd_row, "SYNC NAS", 98, 32, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, &lv_font_montserrat_12, on_sync_nas_click, LV_EVENT_CLICKED, NULL);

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
        s_btn_morph[i] = make_btn(m_grid, MORPH_LABELS[i], 98, 28, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                  &lv_font_montserrat_12, on_morph_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }

    /* CENTER: MATRIX + MIXER + MACROS */
    lv_obj_t *center = lv_obj_create(pane);
    lv_obj_remove_flag(center, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(center, 240, 4);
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

    const int sec_w = 104, lane_w = 82, gap = 6;
    for (int g = 0; g < KO2_GROUPS; g++) {
        lv_obj_t *lh = lv_label_create(center);
        lv_label_set_text(lh, LANE_NAMES[g]);
        lv_obj_set_pos(lh, sec_w + gap + g * (lane_w + gap), 24);
        lv_obj_set_style_text_color(lh, lv_color_hex(LANE_COLORS[g]), LV_PART_MAIN);
        lv_obj_set_style_text_font(lh, &lv_font_montserrat_12, LV_PART_MAIN);
    }

    for (int si = 0; si < 4; si++) {
        int y = 44 + si * 58;
        char sn[16];
        snprintf(sn, sizeof(sn), "S%d", si + 1);
        s_sec_btns[si] = make_btn(center, sn, sec_w, 50, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                  &lv_font_montserrat_12, on_sec_click, LV_EVENT_CLICKED, (void *)(uintptr_t)(si + 1));
        lv_obj_set_pos(s_sec_btns[si], 0, y);
        s_sec_lbls[si] = lv_obj_get_child(s_sec_btns[si], 0);
        for (int g = 0; g < KO2_GROUPS; g++) {
            char cn[8];
            snprintf(cn, sizeof(cn), "%c%d", 'A' + g, si + 1);
            s_lane_cells[si][g] = make_btn(center, cn, lane_w, 50, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                           &lv_font_montserrat_14, on_lane_cell_click, LV_EVENT_CLICKED,
                                           (void *)(((uintptr_t)(si + 1) << 4) | (uintptr_t)g));
            lv_obj_set_pos(s_lane_cells[si][g], sec_w + gap + g * (lane_w + gap), y);
        }
    }

    lv_obj_t *mix_lbl = lv_label_create(center);
    lv_label_set_text(mix_lbl, "LANE MIX");
    lv_obj_set_pos(mix_lbl, 0, 294);
    lv_obj_set_style_text_color(mix_lbl, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(mix_lbl, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int g = 0; g < KO2_GROUPS; g++) {
        int x = sec_w + gap + g * (lane_w + gap);
        s_btn_mute[g] = make_btn(center, "M", 38, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_mute_click, LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_mute[g], x, 282);
        s_btn_solo[g] = make_btn(center, "S", 38, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_solo_click, LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_solo[g], x + 44, 282);
        s_btn_energy[g] = make_btn(center, "100%", lane_w, 32, UI_COL_SURFACE_ALT, LANE_COLORS[g], UI_COL_TEXT, &lv_font_montserrat_12, on_energy_click, LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_energy[g], x, 322);
    }

    lv_obj_t *mac_hdr = lv_label_create(center);
    lv_label_set_text(mac_hdr, "HOLD PERFORMANCE MACROS");
    lv_obj_set_pos(mac_hdr, 0, 366);
    lv_obj_set_style_text_color(mac_hdr, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(mac_hdr, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int m = 0; m < KO2_MACRO_COUNT; m++) {
        s_btn_macro[m] = make_btn(center, MACRO_LABELS[m], 108, 60, UI_COL_SURFACE_ALT, UI_ACCENT_VJ, UI_COL_TEXT,
                                  &lv_font_montserrat_12, on_macro_event, LV_EVENT_ALL, (void *)(uintptr_t)m);
        lv_obj_set_pos(s_btn_macro[m], m * 114, 386);
    }

    /* RIGHT: FX XY + 12 PADS */
    lv_obj_t *right = lv_obj_create(pane);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(right, 722, 4);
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

    s_xy_dot = lv_obj_create(s_xy_pad);
    lv_obj_remove_flag(s_xy_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_xy_dot, 18, 18);
    lv_obj_set_style_radius(s_xy_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_xy_dot, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_xy_dot, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_xy_dot, 2, LV_PART_MAIN);

    static const char *G_TABS[4] = { "GRP A", "GRP B", "GRP C", "GRP D" };
    for (int g = 0; g < KO2_GROUPS; g++) {
        s_btn_grp_tab[g] = make_btn(right, G_TABS[g], 64, 30, UI_COL_SURFACE_ALT, LANE_COLORS[g], UI_COL_TEXT,
                                    &lv_font_montserrat_12, on_grp_tab_click, LV_EVENT_CLICKED, (void *)(uintptr_t)g);
        lv_obj_set_pos(s_btn_grp_tab[g], g * 69, 176);
    }

    for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
        s_pad_btns[p] = make_btn(right, ko2_pad_key_label((uint8_t)(p + 1)), 86, 54, UI_COL_SURFACE_ALT, UI_COL_BORDER,
                                 UI_COL_TEXT, &lv_font_montserrat_12, on_pad_press, LV_EVENT_PRESSED, (void *)(uintptr_t)(p + 1));
        lv_obj_set_pos(s_pad_btns[p], (p % 3) * 93, 214 + (p / 3) * 60);
        s_pad_lbls[p] = lv_obj_get_child(s_pad_btns[p], 0);
        lv_obj_set_style_text_align(s_pad_lbls[p], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    }
}

static void build_step_editor_pane(lv_obj_t *pane)
{
    lv_obj_t *card = lv_obj_create(pane);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(card, 8, 4);
    lv_obj_set_size(card, 1008, 470);
    lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 12, LV_PART_MAIN);

    /* Toolbar */
    int x = 0;
    for (int i = 0; i < 4; i++) {
        char b[8];
        snprintf(b, sizeof(b), "S%d", i + 1);
        s_ed_sec_btns[i] = make_btn(card, b, 38, 34, UI_COL_SURFACE_ALT, UI_ACCENT_VJ, UI_COL_TEXT, &lv_font_montserrat_12, on_ed_sec, LV_EVENT_CLICKED, (void *)(uintptr_t)(i + 1));
        lv_obj_set_pos(s_ed_sec_btns[i], x, 0);
        x += 42;
    }
    x += 10;
    for (int i = 0; i < 4; i++) {
        char b[8];
        snprintf(b, sizeof(b), "%c", 'A' + i);
        s_ed_grp_btns[i] = make_btn(card, b, 38, 34, UI_COL_SURFACE_ALT, LANE_COLORS[i], UI_COL_TEXT, &lv_font_montserrat_12, on_ed_grp, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        lv_obj_set_pos(s_ed_grp_btns[i], x, 0);
        x += 42;
    }
    x += 10;
    for (int i = 0; i < 4; i++) {
        char b[8];
        snprintf(b, sizeof(b), "B%d", i + 1);
        s_ed_bar_btns[i] = make_btn(card, b, 38, 34, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_COL_TEXT, &lv_font_montserrat_12, on_ed_bar, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        lv_obj_set_pos(s_ed_bar_btns[i], x, 0);
        x += 42;
    }
    x += 12;
    s_ed_page_btn = make_btn(card, "PADS 7-12", 90, 34, UI_COL_SURFACE_ALT, UI_ACCENT_PHOTO, UI_ACCENT_PHOTO, &lv_font_montserrat_12, on_ed_page, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(s_ed_page_btn, x, 0); x += 98;
    lv_obj_t *b_cp = make_btn(card, "B1->ALL", 80, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_ed_copy_b1, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(b_cp, x, 0); x += 86;
    lv_obj_t *b_cl = make_btn(card, "CLEAR", 72, 34, UI_COL_SURFACE_ALT, 0xD32F2F, 0xFF8A80, &lv_font_montserrat_12, on_ed_clear_bar, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(b_cl, x, 0); x += 78;
    lv_obj_t *b_sv = make_btn(card, LV_SYMBOL_SAVE " SAVE .PPAK", 124, 34, UI_ACCENT_SETUP, UI_ACCENT_SETUP, UI_COL_BG, &lv_font_montserrat_12, on_ed_save_ppak, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(b_sv, x, 0);

    /* 6-pad x 16-step matrix */
    for (int st = 0; st < 16; st++) {
        lv_obj_t *sl = lv_label_create(card);
        char nb[8];
        snprintf(nb, sizeof(nb), "%02d", st + 1);
        lv_label_set_text(sl, nb);
        lv_obj_set_pos(sl, 118 + st * 54 + 16, 44);
        lv_obj_set_style_text_color(sl, lv_color_hex((st % 4 == 0) ? UI_ACCENT_VJ : UI_COL_TEXT_MUTED), LV_PART_MAIN);
        lv_obj_set_style_text_font(sl, &lv_font_montserrat_12, LV_PART_MAIN);
    }

    for (int r = 0; r < 6; r++) {
        int y = 64 + r * 58;
        s_ed_row_lbls[r] = lv_label_create(card);
        lv_label_set_text(s_ed_row_lbls[r], "PAD");
        lv_obj_set_pos(s_ed_row_lbls[r], 0, y + 16);
        lv_obj_set_width(s_ed_row_lbls[r], 110);
        lv_obj_set_style_text_color(s_ed_row_lbls[r], lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(s_ed_row_lbls[r], &lv_font_montserrat_12, LV_PART_MAIN);

        for (int st = 0; st < 16; st++) {
            uintptr_t packed = ((uintptr_t)r << 5) | (uintptr_t)st;
            s_ed_cells[r][st] = make_btn(card, "", 48, 50, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                         &lv_font_montserrat_12, on_ed_cell_click, LV_EVENT_CLICKED, (void *)packed);
            lv_obj_set_pos(s_ed_cells[r][st], 114 + st * 54, y);
        }
    }

    s_lbl_ed_status = lv_label_create(card);
    lv_label_set_text(s_lbl_ed_status, "Tap any step to compose live -> SAVE .PPAK writes directly to /sdcard/KO2/packs/");
    lv_obj_align(s_lbl_ed_status, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_text_color(s_lbl_ed_status, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_ed_status, &lv_font_montserrat_12, LV_PART_MAIN);
}

static void build_strudel_pane(lv_obj_t *pane)
{
    lv_obj_t *card = lv_obj_create(pane);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(card, 8, 4);
    lv_obj_set_size(card, 1008, 470);
    lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);

    lv_obj_t *hdr = lv_label_create(card);
    lv_label_set_text(hdr, "STRUDEL // EUCLIDEAN LIVE PATTERN COMPOSER (BJORKLUND ENGINE)");
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_16, LV_PART_MAIN);

    /* 6 One-Tap Strudel Presets */
    static const char *PRESETS[6] = {
        "BERLIN 4x4", "DETROIT BROKEN", "ACID 303", "POLY EUCLID 5/7", "JUNGLE BREAK", "DUB MINIMAL"
    };
    for (int i = 0; i < 6; i++) {
        lv_obj_t *b = make_btn(card, PRESETS[i], 154, 44, UI_COL_SURFACE_ALT, UI_ACCENT_VJ, UI_COL_TEXT,
                               &lv_font_montserrat_12, on_strudel_preset, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_pos(b, i * 163, 34);
    }

    /* 6 Euclidean Pulse Steppers */
    static const char *EU_NAMES[6] = { "KICK (k/16)", "CLAP (k/16)", "HI-HAT (k/16)", "BASS (k/16)", "SYNTH (k/16)", "ROTATION" };
    for (int i = 0; i < 6; i++) {
        int col = i % 3;
        int row = i / 3;
        lv_obj_t *box = lv_obj_create(card);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_pos(box, col * 328, 96 + row * 94);
        lv_obj_set_size(box, 314, 82);
        lv_obj_set_style_bg_color(box, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(box, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_border_width(box, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(box, 10, LV_PART_MAIN);
        lv_obj_set_style_pad_all(box, 10, LV_PART_MAIN);

        lv_obj_t *nl = lv_label_create(box);
        lv_label_set_text(nl, EU_NAMES[i]);
        lv_obj_set_pos(nl, 0, 0);
        lv_obj_set_style_text_color(nl, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
        lv_obj_set_style_text_font(nl, &lv_font_montserrat_12, LV_PART_MAIN);

        lv_obj_t *bm = make_btn(box, "-", 64, 38, UI_COL_BG, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_18,
                                on_eu_delta, LV_EVENT_CLICKED, (void *)(intptr_t)((i << 4) | 0));
        lv_obj_set_pos(bm, 0, 22);

        s_eu_val_lbls[i] = lv_label_create(box);
        lv_label_set_text(s_eu_val_lbls[i], "4");
        lv_obj_set_pos(s_eu_val_lbls[i], 130, 28);
        lv_obj_set_style_text_color(s_eu_val_lbls[i], lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(s_eu_val_lbls[i], &lv_font_montserrat_22, LV_PART_MAIN);

        lv_obj_t *bp = make_btn(box, "+", 64, 38, UI_COL_BG, UI_ACCENT_VJ, UI_ACCENT_VJ, &lv_font_montserrat_18,
                                on_eu_delta, LV_EVENT_CLICKED, (void *)(intptr_t)((i << 4) | 1));
        lv_obj_set_pos(bp, 224, 22);
    }

    /* Live Strudel code readout */
    lv_obj_t *cbox = lv_obj_create(card);
    lv_obj_remove_flag(cbox, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(cbox, 0, 294);
    lv_obj_set_size(cbox, 974, 138);
    lv_obj_set_style_bg_color(cbox, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(cbox, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_border_width(cbox, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(cbox, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(cbox, 14, LV_PART_MAIN);

    s_lbl_eu_code = lv_label_create(cbox);
    lv_obj_set_style_text_color(s_lbl_eu_code, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_eu_code, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_eu_code, 8, LV_PART_MAIN);
    refresh_strudel_ui();
}

static void build_new_hw_pane(lv_obj_t *pane)
{
    /* Left: Create New KO2 Song + Hardware SysEx Project Switcher */
    lv_obj_t *left = lv_obj_create(pane);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(left, 8, 4);
    lv_obj_set_size(left, 504, 470);
    lv_obj_set_style_bg_color(left, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(left, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(left, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(left, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(left, 14, LV_PART_MAIN);

    lv_obj_t *h1 = lv_label_create(left);
    lv_label_set_text(h1, "+ CREATE NEW KO2 SONG PROJECT");
    lv_obj_set_pos(h1, 0, 0);
    lv_obj_set_style_text_color(h1, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(h1, &lv_font_montserrat_14, LV_PART_MAIN);

    s_lbl_new_cfg = lv_label_create(left);
    lv_obj_set_pos(s_lbl_new_cfg, 0, 24);
    lv_obj_set_style_text_color(s_lbl_new_cfg, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_new_cfg, &lv_font_montserrat_14, LV_PART_MAIN);
    refresh_new_cfg_lbl();

    static const char *ST_BTN[6] = { "BERLIN", "DETROIT", "ACID", "DUB", "BREAK", "BLANK" };
    for (int i = 0; i < 6; i++) {
        lv_obj_t *b = make_btn(left, ST_BTN[i], 74, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                               &lv_font_montserrat_12, on_new_style, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_pos(b, i * 79, 52);
    }

    lv_obj_t *bm = make_btn(left, "BPM -4", 82, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_new_bpm, LV_EVENT_CLICKED, (void *)(intptr_t)-4);
    lv_obj_set_pos(bm, 0, 96);
    lv_obj_t *bp = make_btn(left, "BPM +4", 82, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_new_bpm, LV_EVENT_CLICKED, (void *)(intptr_t)4);
    lv_obj_set_pos(bp, 88, 96);
    lv_obj_t *bc = make_btn(left, "+ CREATE & EDIT SONG", 290, 38, UI_ACCENT_VJ, UI_ACCENT_VJ, UI_COL_TEXT, &lv_font_montserrat_14, on_create_new_song, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bc, 184, 94);

    /* Direct EP-133 SysEx Project Switcher P01..P09 */
    lv_obj_t *h2 = lv_label_create(left);
    lv_label_set_text(h2, "EP-133 HARDWARE SYSEX PROJECT SWITCH (P01-P09)");
    lv_obj_set_pos(h2, 0, 154);
    lv_obj_set_style_text_color(h2, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(h2, &lv_font_montserrat_14, LV_PART_MAIN);

    for (int p = 1; p <= 9; p++) {
        char pn[8];
        snprintf(pn, sizeof(pn), "P0%d", p);
        lv_obj_t *b = make_btn(left, pn, 90, 44, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_COL_TEXT,
                               &lv_font_montserrat_14, on_hw_open_proj, LV_EVENT_CLICKED, (void *)(uintptr_t)p);
        lv_obj_set_pos(b, ((p - 1) % 5) * 95, 182 + ((p - 1) / 5) * 52);
    }

    lv_obj_t *h3 = lv_label_create(left);
    lv_label_set_text(h3, "TARGET SLOT FOR NEW SONG:");
    lv_obj_set_pos(h3, 0, 294);
    lv_obj_set_style_text_color(h3, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(h3, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int p = 1; p <= 9; p++) {
        char pn[6];
        snprintf(pn, sizeof(pn), "P%d", p);
        lv_obj_t *b = make_btn(left, pn, 48, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                               &lv_font_montserrat_12, on_new_slot, LV_EVENT_CLICKED, (void *)(uintptr_t)p);
        lv_obj_set_pos(b, (p - 1) * 53, 314);
    }

    s_lbl_hw_status = lv_label_create(left);
    lv_label_set_text(s_lbl_hw_status, "EP-133 OS 2.5.1 SysEx + EP-136 Sidekick Auto-Mapping active.");
    lv_label_set_long_mode(s_lbl_hw_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_lbl_hw_status, 470);
    lv_obj_align(s_lbl_hw_status, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_text_color(s_lbl_hw_status, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hw_status, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Right: Loops Sample Library Browser (/KO2/samples/) */
    lv_obj_t *right = lv_obj_create(pane);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(right, 520, 4);
    lv_obj_set_size(right, 496, 470);
    lv_obj_set_style_bg_color(right, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(right, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(right, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(right, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(right, 14, LV_PART_MAIN);

    lv_obj_t *sh = lv_label_create(right);
    lv_label_set_text(sh, "LOOPS SAMPLE LIBRARY (/sdcard/KO2/samples)");
    lv_obj_set_pos(sh, 0, 0);
    lv_obj_set_style_text_color(sh, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
    lv_obj_set_style_text_font(sh, &lv_font_montserrat_14, LV_PART_MAIN);

    static const char *CATS[7] = { "Drums", "Basses", "Synths", "FX", "Pads", "Textures", "Vocals" };
    for (int i = 0; i < 7; i++) {
        lv_obj_t *b = make_btn(right, CATS[i], 64, 30, UI_COL_SURFACE_ALT, UI_ACCENT_PHOTO, UI_COL_TEXT,
                               &lv_font_montserrat_12, on_sample_cat, LV_EVENT_CLICKED, (void *)CATS[i]);
        lv_obj_set_pos(b, i * 67, 26);
    }

    s_sample_list = lv_obj_create(right);
    lv_obj_set_pos(s_sample_list, 0, 64);
    lv_obj_set_size(s_sample_list, 464, 374);
    lv_obj_set_style_bg_color(s_sample_list, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_sample_list, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_sample_list, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_sample_list, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_sample_list, 8, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_sample_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_sample_list, 6, LV_PART_MAIN);

    refresh_sample_list("Drums");
}

static void ko2_live_open(lv_obj_t *parent)
{
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    /* ===== TOP TRANSPORT & ANDROID MODE BAR ===== */
    lv_obj_t *tbar = lv_obj_create(parent);
    lv_obj_remove_flag(tbar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(tbar, 8, 4);
    lv_obj_set_size(tbar, 1008, 48);
    lv_obj_set_style_bg_color(tbar, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(tbar, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(tbar, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(tbar, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(tbar, 8, LV_PART_MAIN);
    lv_obj_set_flex_flow(tbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tbar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_btn_play = make_btn(tbar, LV_SYMBOL_PLAY " PLAY", 84, 34, UI_ACCENT_VJ, UI_ACCENT_VJ, UI_COL_TEXT, &lv_font_montserrat_12, on_play_click, LV_EVENT_CLICKED, NULL);
    s_lbl_play = lv_obj_get_child(s_btn_play, 0);

    lv_obj_t *lcd = lv_obj_create(tbar);
    lv_obj_remove_flag(lcd, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(lcd, 102, 34);
    lv_obj_set_style_bg_color(lcd, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(lcd, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(lcd, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(lcd, 6, LV_PART_MAIN);
    lv_obj_set_style_pad_all(lcd, 3, LV_PART_MAIN);

    s_lbl_clock = lv_label_create(lcd);
    lv_label_set_text(s_lbl_clock, "B1.1 S01");
    lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_clock, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_align(s_lbl_clock, LV_ALIGN_TOP_MID, 0, -1);

    s_bar_phrase = lv_bar_create(lcd);
    lv_obj_set_size(s_bar_phrase, 92, 6);
    lv_obj_align(s_bar_phrase, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_bar_set_range(s_bar_phrase, 0, 100);
    lv_obj_set_style_bg_color(s_bar_phrase, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_phrase, lv_color_hex(UI_ACCENT_VJ), LV_PART_INDICATOR);

    make_btn(tbar, "-", 28, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_14, on_bpm_delta, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    s_lbl_bpm = lv_label_create(tbar);
    lv_label_set_text(s_lbl_bpm, "135");
    lv_obj_set_style_text_color(s_lbl_bpm, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_bpm, &lv_font_montserrat_14, LV_PART_MAIN);
    make_btn(tbar, "+", 28, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_14, on_bpm_delta, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    make_btn(tbar, "TAP", 42, 32, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, &lv_font_montserrat_12, on_tap_click, LV_EVENT_CLICKED, NULL);

    s_btn_swing = make_btn(tbar, "SW0", 46, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_swing_click, LV_EVENT_CLICKED, NULL);
    s_btn_mode  = make_btn(tbar, "LOOP", 48, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_mode_click, LV_EVENT_CLICKED, NULL);
    s_btn_quant = make_btn(tbar, "1B", 34, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_quant_click, LV_EVENT_CLICKED, NULL);
    s_btn_sysex = make_btn(tbar, "SYS", 40, 32, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_COL_TEXT, &lv_font_montserrat_12, on_sysex_click, LV_EVENT_CLICKED, NULL);

    /* 4 Android Mode Tabs */
    static const char *V_NAMES[4] = { "LIVE", "EDIT", "STRUDEL", "NEW/HW" };
    for (int i = 0; i < 4; i++) {
        s_btn_views[i] = make_btn(tbar, V_NAMES[i], (i >= 2) ? 74 : 58, 34, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_COL_TEXT,
                                  &lv_font_montserrat_12, on_view_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    make_btn(tbar, "PANIC", 54, 32, 0x3A1818, 0xD32F2F, 0xFF8A80, &lv_font_montserrat_12, on_panic_click, LV_EVENT_CLICKED, NULL);

    for (int i = 0; i < 4; i++) s_panes[i] = make_pane(parent);
    build_perform_pane(s_panes[KO2_VIEW_PERFORM]);
    build_step_editor_pane(s_panes[KO2_VIEW_EDIT]);
    build_strudel_pane(s_panes[KO2_VIEW_STRUDEL]);
    build_new_hw_pane(s_panes[KO2_VIEW_NEW_HW]);

    refresh_setlist_ui();
    refresh_pad_labels();
    switch_view(KO2_VIEW_PERFORM);

    s_ui_timer = lv_timer_create(ui_sync_timer_cb, 45, NULL);
}

static void ko2_live_close(void)
{
    if (s_ui_timer) { lv_timer_delete(s_ui_timer); s_ui_timer = NULL; }
    s_btn_play = s_lbl_play = s_lbl_clock = s_bar_phrase = s_lbl_bpm = NULL;
    s_btn_swing = s_btn_mode = s_btn_quant = s_btn_sysex = NULL;
    s_setlist_box = s_lbl_song_hdr = s_xy_pad = s_xy_dot = s_lbl_xy = NULL;
    s_ed_page_btn = s_lbl_ed_status = s_lbl_eu_code = s_lbl_new_cfg = s_lbl_hw_status = s_sample_list = NULL;
    memset(s_btn_views, 0, sizeof(s_btn_views));
    memset(s_panes, 0, sizeof(s_panes));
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
    memset(s_ed_sec_btns, 0, sizeof(s_ed_sec_btns));
    memset(s_ed_grp_btns, 0, sizeof(s_ed_grp_btns));
    memset(s_ed_bar_btns, 0, sizeof(s_ed_bar_btns));
    memset(s_ed_row_lbls, 0, sizeof(s_ed_row_lbls));
    memset(s_ed_cells, 0, sizeof(s_ed_cells));
    memset(s_eu_val_lbls, 0, sizeof(s_eu_val_lbls));
}

static const app_desc_t s_desc = {
    .id = APP_ID_KO2_LIVE,
    .title = "KO2 // LIVE",
    .subtitle = "Live cockpit, 16-step editor, Strudel, backups & SysEx",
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
