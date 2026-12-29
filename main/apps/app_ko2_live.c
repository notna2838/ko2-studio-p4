#include "app_registry.h"
#include "ui_theme.h"
#include "core/ko2_sequencer.h"
#include "core/ko2_transfer.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"
#include "core/wifi_manager.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "app_ko2_live";

#define SETLIST_PAGE_SIZE  5
#define SAMPLE_PAGE_SIZE   10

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

/* Shared reusable styles (dramatically reduces internal SRAM usage vs per-widget local styles) */
static bool s_styles_init = false;
static lv_style_t s_st_card;
static lv_style_t s_st_btn;
static lv_style_t s_st_btn_lbl;

static lv_timer_t *s_ui_timer = NULL;
static ko2_view_t s_view = KO2_VIEW_PERFORM;
static uint8_t s_selected_pad_group = 0;

/* Top view switcher + transport (persistent across tabs) */
static lv_obj_t *s_pane_host = NULL;
static lv_obj_t *s_btn_views[4];
static lv_obj_t *s_btn_play = NULL;
static lv_obj_t *s_lbl_play = NULL;
static lv_obj_t *s_lbl_clock = NULL;
static lv_obj_t *s_bar_phrase = NULL;
static lv_obj_t *s_lbl_bpm = NULL;
static lv_obj_t *s_btn_swing = NULL;
static lv_obj_t *s_btn_mode = NULL;
static lv_obj_t *s_btn_quant = NULL;
static lv_obj_t *s_btn_sysex = NULL;

/* Perform pane (lazy built) */
static int s_setlist_page = 0;
static lv_obj_t *s_lbl_setlist_hdr = NULL;
static lv_obj_t *s_lbl_setlist_pg = NULL;
static lv_obj_t *s_song_btns[SETLIST_PAGE_SIZE];
static lv_obj_t *s_song_lbls[SETLIST_PAGE_SIZE];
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
static bool s_pad_lit[KO2_PADS_PER_GROUP];

/* Step Editor pane (lazy built) */
static uint8_t s_ed_sec = 1;
static uint8_t s_ed_grp = 0;
static uint8_t s_ed_bar = 0;
static uint8_t s_ed_page = 1; /* 0 = pads 1..6, 1 = pads 7..12 */
static int s_ed_prev_playhead = -1;
static lv_obj_t *s_ed_sec_btns[4];
static lv_obj_t *s_ed_grp_btns[4];
static lv_obj_t *s_ed_bar_btns[4];
static lv_obj_t *s_ed_page_btn = NULL;
static lv_obj_t *s_ed_row_lbls[6];
static lv_obj_t *s_ed_cells[6][16];
static lv_obj_t *s_lbl_ed_status = NULL;

/* Strudel Euclidean Composer pane (lazy built) */
static uint8_t s_eu_params[6] = { 4, 2, 8, 5, 3, 2 };
static lv_obj_t *s_eu_val_lbls[6];
static lv_obj_t *s_lbl_eu_code = NULL;

/* New Song / Hardware / Sample Browser pane (lazy built) */
static int s_new_style = 0;
static uint8_t s_new_slot = 5;
static float s_new_bpm = 136.0f;
static lv_obj_t *s_lbl_new_cfg = NULL;
static lv_obj_t *s_lbl_hw_status = NULL;
static lv_obj_t *s_lbl_bak_sel = NULL;
static lv_obj_t *s_bar_xfer = NULL;
static lv_obj_t *s_lbl_sample_pg = NULL;
static lv_obj_t *s_sample_rows[SAMPLE_PAGE_SIZE];
static sd_file_entry_t *s_sample_cache = NULL;
static size_t s_sample_total = 0;
static int s_sample_page = 0;
static char s_sample_cat[24] = "Drums";
static sd_file_entry_t *s_bak_cache = NULL;
static size_t s_bak_total = 0;
static int s_bak_idx = 0;

/* Differential UI sync cache (prevents redundant LVGL invalidations) */
static ko2_seq_snapshot_t s_prev_st;
static bool s_prev_valid = false;

static void switch_view(ko2_view_t v);
static void refresh_setlist_page(void);
static void refresh_pad_labels(void);
static void refresh_step_editor_ui(void);
static void refresh_strudel_ui(void);
static void refresh_sample_page(void);
static void load_sample_category(const char *cat);

static void init_shared_styles(void)
{
    if (s_styles_init) return;

    lv_style_init(&s_st_card);
    lv_style_set_bg_color(&s_st_card, lv_color_hex(UI_COL_SURFACE));
    lv_style_set_bg_opa(&s_st_card, LV_OPA_COVER);
    lv_style_set_border_color(&s_st_card, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_st_card, 1);
    lv_style_set_radius(&s_st_card, 10);
    lv_style_set_pad_all(&s_st_card, 10);

    lv_style_init(&s_st_btn);
    lv_style_set_bg_color(&s_st_btn, lv_color_hex(UI_COL_SURFACE_ALT));
    lv_style_set_bg_opa(&s_st_btn, LV_OPA_COVER);
    lv_style_set_border_color(&s_st_btn, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_st_btn, 1);
    lv_style_set_radius(&s_st_btn, 7);
    lv_style_set_pad_all(&s_st_btn, 2);
    lv_style_set_shadow_width(&s_st_btn, 0);

    lv_style_init(&s_st_btn_lbl);
    lv_style_set_text_color(&s_st_btn_lbl, lv_color_hex(UI_COL_TEXT));
    lv_style_set_text_font(&s_st_btn_lbl, &lv_font_montserrat_12);

    s_styles_init = true;
}

static lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(c, &s_st_card, LV_PART_MAIN);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    return c;
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, int w, int h,
                          uint32_t bg, uint32_t border, uint32_t txt_col,
                          const lv_font_t *font, lv_event_cb_t cb, lv_event_code_t filter, void *udata)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_add_style(b, &s_st_btn, LV_PART_MAIN);
    lv_obj_set_size(b, w, h);
    if (bg != UI_COL_SURFACE_ALT) lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    if (border != UI_COL_BORDER) lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, filter, udata);

    if (txt != NULL) {
        lv_obj_t *l = lv_label_create(b);
        lv_obj_add_style(l, &s_st_btn_lbl, LV_PART_MAIN);
        lv_label_set_text(l, txt);
        if (txt_col != UI_COL_TEXT) lv_obj_set_style_text_color(l, lv_color_hex(txt_col), LV_PART_MAIN);
        if (font != &lv_font_montserrat_12) lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
        lv_obj_center(l);
    }
    return b;
}

static void clear_pane_ptrs(void)
{
    s_lbl_setlist_hdr = s_lbl_setlist_pg = s_lbl_song_hdr = NULL;
    s_xy_pad = s_xy_dot = s_lbl_xy = NULL;
    s_ed_page_btn = s_lbl_ed_status = s_lbl_eu_code = NULL;
    s_lbl_new_cfg = s_lbl_hw_status = s_lbl_bak_sel = s_bar_xfer = s_lbl_sample_pg = NULL;
    s_ed_prev_playhead = -1;
    memset(s_song_btns, 0, sizeof(s_song_btns));
    memset(s_song_lbls, 0, sizeof(s_song_lbls));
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
    memset(s_pad_lit, 0, sizeof(s_pad_lit));
    memset(s_ed_sec_btns, 0, sizeof(s_ed_sec_btns));
    memset(s_ed_grp_btns, 0, sizeof(s_ed_grp_btns));
    memset(s_ed_bar_btns, 0, sizeof(s_ed_bar_btns));
    memset(s_ed_row_lbls, 0, sizeof(s_ed_row_lbls));
    memset(s_ed_cells, 0, sizeof(s_ed_cells));
    memset(s_eu_val_lbls, 0, sizeof(s_eu_val_lbls));
    memset(s_sample_rows, 0, sizeof(s_sample_rows));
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

static void on_song_slot_click(lv_event_t *e)
{
    int slot = (int)(intptr_t)lv_event_get_user_data(e);
    int idx = s_setlist_page * SETLIST_PAGE_SIZE + slot;
    if ((size_t)idx < ko2_seq_get_song_count()) {
        ko2_seq_select_song(idx);
        s_prev_valid = false;
        refresh_setlist_page();
        refresh_pad_labels();
    }
}

static void on_setlist_page_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    size_t cnt = ko2_seq_get_song_count();
    int total_pages = (cnt == 0) ? 1 : (int)((cnt + SETLIST_PAGE_SIZE - 1) / SETLIST_PAGE_SIZE);
    s_setlist_page = (s_setlist_page + delta + total_pages) % total_pages;
    refresh_setlist_page();
}

static void on_rescan_click(lv_event_t *e)
{
    (void)e;
    ko2_seq_rescan_setlist();
    s_setlist_page = 0;
    s_prev_valid = false;
    refresh_setlist_page();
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

static void on_grp_tab_click(lv_event_t *e)
{
    s_selected_pad_group = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    memset(s_pad_lit, 0, sizeof(s_pad_lit));
    refresh_pad_labels();
}
static void on_pad_press(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_PRESSED) return;
    ko2_seq_fire_manual_pad(s_selected_pad_group, (uint8_t)(uintptr_t)lv_event_get_user_data(e), 118);
}

/* -------------------- Step Editor Callbacks -------------------- */

static void refresh_step_editor_ui(void)
{
    if (!s_ed_cells[0][0]) return;
    ko2_song_info_t sinfo;
    bool has_song = ko2_seq_get_active_song_info(&sinfo);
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
            const char *nm = (has_song && sinfo.pad_active[s_ed_grp][pad - 1]) ? sinfo.pad_names[s_ed_grp][pad - 1] : "";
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
    uint32_t off_col = ((st / 4) % 2 == 0) ? UI_COL_SURFACE_ALT : 0x161B26;
    lv_obj_set_style_bg_color(s_ed_cells[r][st], lv_color_hex(on ? LANE_COLORS[s_ed_grp] : off_col), LV_PART_MAIN);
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
        lv_label_set_text(s_lbl_ed_status, "Save failed (check SD card)");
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
        switch_view(KO2_VIEW_EDIT);
    }
}

static void on_hw_open_proj(lv_event_t *e)
{
    uint8_t p = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    esp_err_t err = usb_midi_ep133_open_project(p);
    if (s_lbl_hw_status) {
        char msg[88];
        snprintf(msg, sizeof(msg), (err == ESP_OK) ? "Switching EP-133 to Project P0%u (SysEx)..." : "EP-133 busy or disconnected", p);
        lv_label_set_text(s_lbl_hw_status, msg);
    }
}

static void refresh_backup_selector(void)
{
    if (!s_lbl_bak_sel) return;
    if (s_bak_total == 0 || !s_bak_cache) {
        lv_label_set_text(s_lbl_bak_sel, "No .pak in /KO2/backups");
        return;
    }
    if (s_bak_idx < 0) s_bak_idx = (int)s_bak_total - 1;
    if ((size_t)s_bak_idx >= s_bak_total) s_bak_idx = 0;
    char b[84];
    snprintf(b, sizeof(b), "[%d/%u] %.34s", s_bak_idx + 1, (unsigned)s_bak_total, s_bak_cache[s_bak_idx].name);
    lv_label_set_text(s_lbl_bak_sel, b);
}

static void on_bak_cycle(lv_event_t *e)
{
    s_bak_idx += (int)(intptr_t)lv_event_get_user_data(e);
    refresh_backup_selector();
}

static void on_send_active_song_ko2(lv_event_t *e)
{
    (void)e;
    ko2_song_info_t sinfo;
    if (!ko2_seq_get_active_song_info(&sinfo)) return;
    char path[SD_PATH_MAX] = { 0 };
    if (!sinfo.is_builtin && sinfo.source_path[0] == '/') {
        snprintf(path, sizeof(path), "%s", sinfo.source_path);
    } else {
        if (ko2_seq_save_active_song_to_sd(path, sizeof(path)) != ESP_OK) {
            if (s_lbl_hw_status) lv_label_set_text(s_lbl_hw_status, "Failed saving song .ppak to SD");
            return;
        }
    }
    esp_err_t err = ko2_transfer_start_flash(path, s_new_slot, false);
    if (s_lbl_hw_status && err != ESP_OK) {
        lv_label_set_text(s_lbl_hw_status, "Connect EP-133 & wait for idle before sending");
    }
}

static void on_load_backup_setlist(lv_event_t *e)
{
    (void)e;
    if (s_bak_total == 0 || !s_bak_cache) {
        if (s_lbl_hw_status) lv_label_set_text(s_lbl_hw_status, "No .pak backup found on SD");
        return;
    }
    size_t n = ko2_seq_load_pak_file(s_bak_cache[s_bak_idx].path);
    s_setlist_page = 0;
    s_prev_valid = false;
    if (s_lbl_hw_status) {
        char m[96];
        snprintf(m, sizeof(m), "Loaded %u song(s) from %s into Setlist!", (unsigned)n, s_bak_cache[s_bak_idx].name);
        lv_label_set_text(s_lbl_hw_status, m);
    }
    if (n > 0) switch_view(KO2_VIEW_PERFORM);
}

static void on_flash_backup_ko2(lv_event_t *e)
{
    (void)e;
    if (s_bak_total == 0 || !s_bak_cache) {
        if (s_lbl_hw_status) lv_label_set_text(s_lbl_hw_status, "No .pak backup found on SD");
        return;
    }
    esp_err_t err = ko2_transfer_start_flash(s_bak_cache[s_bak_idx].path, 0, true);
    if (s_lbl_hw_status && err != ESP_OK) {
        lv_label_set_text(s_lbl_hw_status, "Connect EP-133 & wait for idle before flashing");
    }
}

static void on_backup_from_ko2(lv_event_t *e)
{
    (void)e;
    esp_err_t err = ko2_transfer_start_backup();
    if (s_lbl_hw_status && err != ESP_OK) {
        lv_label_set_text(s_lbl_hw_status, "Connect EP-133 & mount SD before backup");
    }
}

static void on_cancel_xfer(lv_event_t *e)
{
    (void)e;
    ko2_transfer_cancel();
    if (s_lbl_hw_status) lv_label_set_text(s_lbl_hw_status, "Cancelling transfer...");
}

static void refresh_sample_page(void)
{
    int pages = (s_sample_total == 0) ? 1 : (int)((s_sample_total + SAMPLE_PAGE_SIZE - 1) / SAMPLE_PAGE_SIZE);
    if (s_sample_page < 0) s_sample_page = 0;
    if (s_sample_page >= pages) s_sample_page = pages - 1;

    if (s_lbl_sample_pg) {
        char b[64];
        snprintf(b, sizeof(b), "%s: %u WAVs  (Pg %d/%d)", s_sample_cat, (unsigned)s_sample_total, s_sample_page + 1, pages);
        lv_label_set_text(s_lbl_sample_pg, b);
    }

    size_t start = (size_t)s_sample_page * SAMPLE_PAGE_SIZE;
    for (int i = 0; i < SAMPLE_PAGE_SIZE; i++) {
        if (!s_sample_rows[i]) continue;
        size_t idx = start + (size_t)i;
        if (idx < s_sample_total && s_sample_cache) {
            char row[168];
            snprintf(row, sizeof(row), LV_SYMBOL_AUDIO "  %s  (%.0f KB)",
                     s_sample_cache[idx].name, (float)s_sample_cache[idx].size_bytes / 1024.0f);
            lv_label_set_text(s_sample_rows[i], row);
        } else {
            lv_label_set_text(s_sample_rows[i], (i == 0 && s_sample_total == 0) ? "No WAV files in this category." : "");
        }
    }
}

static void load_sample_category(const char *cat)
{
    snprintf(s_sample_cat, sizeof(s_sample_cat), "%s", cat ? cat : "Drums");
    s_sample_page = 0;
    s_sample_total = 0;

    if (!sd_storage_is_mounted()) {
        refresh_sample_page();
        return;
    }
    if (!s_sample_cache) {
        s_sample_cache = heap_caps_calloc(128, sizeof(sd_file_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_sample_cache) {
        char dir[SD_PATH_MAX];
        snprintf(dir, sizeof(dir), "%s/%s", sd_storage_samples_dir(), s_sample_cat);
        static const char *const exts[] = { ".wav" };
        s_sample_total = sd_storage_scan_dir(dir, exts, 1, s_sample_cache, 128);
    }
    refresh_sample_page();
}

static void on_sample_cat(lv_event_t *e) { load_sample_category((const char *)lv_event_get_user_data(e)); }
static void on_sample_pg(lv_event_t *e)
{
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    int pages = (s_sample_total == 0) ? 1 : (int)((s_sample_total + SAMPLE_PAGE_SIZE - 1) / SAMPLE_PAGE_SIZE);
    s_sample_page = (s_sample_page + d + pages) % pages;
    refresh_sample_page();
}

/* -------------------- Paginated Setlist & Pad Sync -------------------- */

static void refresh_setlist_page(void)
{
    size_t cnt = ko2_seq_get_song_count();
    int total_pages = (cnt == 0) ? 1 : (int)((cnt + SETLIST_PAGE_SIZE - 1) / SETLIST_PAGE_SIZE);
    if (s_setlist_page < 0) s_setlist_page = 0;
    if (s_setlist_page >= total_pages) s_setlist_page = total_pages - 1;

    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);

    if (s_lbl_setlist_hdr) {
        char plbl[32] = { 0 };
        ko2_seq_get_active_pack_label(plbl, sizeof(plbl));
        char hb[48];
        snprintf(hb, sizeof(hb), "%.16s (%u)", plbl, (unsigned)cnt);
        lv_label_set_text(s_lbl_setlist_hdr, hb);
    }
    if (s_lbl_setlist_pg) {
        char pb[20];
        snprintf(pb, sizeof(pb), "%d / %d", s_setlist_page + 1, total_pages);
        lv_label_set_text(s_lbl_setlist_pg, pb);
    }

    size_t start = (size_t)s_setlist_page * SETLIST_PAGE_SIZE;
    for (int i = 0; i < SETLIST_PAGE_SIZE; i++) {
        if (!s_song_btns[i] || !s_song_lbls[i]) continue;
        size_t idx = start + (size_t)i;
        if (idx < cnt) {
            ko2_song_info_t sinfo;
            lv_obj_remove_flag(s_song_btns[i], LV_OBJ_FLAG_HIDDEN);
            if (ko2_seq_get_song_info(idx, &sinfo)) {
                char buf[88];
                snprintf(buf, sizeof(buf), "P0%u %.22s\n%s  %.0f BPM",
                         (unsigned)sinfo.project_num, sinfo.title, sinfo.key, sinfo.bpm);
                lv_label_set_text(s_song_lbls[i], buf);
            }
            bool act = ((int)idx == st.active_song_idx);
            lv_obj_set_style_border_color(s_song_btns[i], lv_color_hex(act ? UI_ACCENT_VJ : UI_COL_BORDER), LV_PART_MAIN);
            lv_obj_set_style_bg_color(s_song_btns[i], lv_color_hex(act ? 0x291E1B : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        } else {
            lv_obj_add_flag(s_song_btns[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void refresh_pad_labels(void)
{
    ko2_song_info_t sinfo;
    bool has_song = ko2_seq_get_active_song_info(&sinfo);
    for (int g = 0; g < KO2_GROUPS; g++) {
        if (s_btn_grp_tab[g]) {
            lv_obj_set_style_bg_color(s_btn_grp_tab[g], lv_color_hex((g == s_selected_pad_group) ? LANE_COLORS[g] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        }
    }
    for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
        if (!s_pad_lbls[p]) continue;
        const char *k = ko2_pad_key_label((uint8_t)(p + 1));
        const char *nm = (has_song && sinfo.pad_active[s_selected_pad_group][p]) ? sinfo.pad_names[s_selected_pad_group][p] : "";
        char buf[36];
        snprintf(buf, sizeof(buf), "%s\n%s", k, nm);
        lv_label_set_text(s_pad_lbls[p], buf);
    }
}

/* -------------------- Differential UI Sync (Zero wasted redraws!) -------------------- */

static void ui_sync_timer_cb(lv_timer_t *t)
{
    (void)t;
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
    bool f = !s_prev_valid;
    bool gen_changed = (!f && st.setlist_gen != s_prev_st.setlist_gen);
    if (gen_changed) {
        s_setlist_page = (st.active_song_idx >= 0) ? (st.active_song_idx / SETLIST_PAGE_SIZE) : 0;
        f = true;
    }

    if (f || st.is_playing != s_prev_st.is_playing) {
        if (s_btn_play && s_lbl_play) {
            lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(st.is_playing ? UI_ACCENT_SETUP : UI_ACCENT_VJ), LV_PART_MAIN);
            lv_label_set_text(s_lbl_play, st.is_playing ? LV_SYMBOL_STOP " STOP" : LV_SYMBOL_PLAY " PLAY");
        }
    }
    if (f || st.cur_bar != s_prev_st.cur_bar || st.cur_beat != s_prev_st.cur_beat || st.cur_step16 != s_prev_st.cur_step16) {
        if (s_lbl_clock) {
            char cbuf[24];
            snprintf(cbuf, sizeof(cbuf), "B%u.%u S%02u", st.cur_bar, st.cur_beat, st.cur_step16);
            lv_label_set_text(s_lbl_clock, cbuf);
        }
        if (s_bar_phrase) lv_bar_set_value(s_bar_phrase, (int32_t)(st.phrase_progress * 100.0f), LV_ANIM_OFF);
    }
    if (f || fabsf(st.bpm - s_prev_st.bpm) > 0.1f) {
        if (s_lbl_bpm) {
            char bbuf[16];
            snprintf(bbuf, sizeof(bbuf), "%.0f", st.bpm);
            lv_label_set_text(s_lbl_bpm, bbuf);
        }
    }
    if (f || st.swing_ticks != s_prev_st.swing_ticks) {
        if (s_btn_swing) {
            char swb[12];
            snprintf(swb, sizeof(swb), "SW%u", st.swing_ticks);
            lv_label_set_text(lv_obj_get_child(s_btn_swing, 0), swb);
        }
    }
    if (f || st.perf_mode != s_prev_st.perf_mode) {
        if (s_btn_mode) lv_label_set_text(lv_obj_get_child(s_btn_mode, 0), st.perf_mode == KO2_PERF_LOOP ? "LOOP" : "FLOW");
    }
    if (f || st.quantize_bars != s_prev_st.quantize_bars) {
        if (s_btn_quant) lv_label_set_text(lv_obj_get_child(s_btn_quant, 0), st.quantize_bars == 4 ? "4B" : "1B");
    }
    if (f || st.sysex_auto_switch != s_prev_st.sysex_auto_switch) {
        if (s_btn_sysex) lv_obj_set_style_border_color(s_btn_sysex, lv_color_hex(st.sysex_auto_switch ? UI_ACCENT_SETUP : UI_COL_BORDER), LV_PART_MAIN);
    }

    if (s_view == KO2_VIEW_PERFORM) {
        if (gen_changed) {
            refresh_setlist_page();
            refresh_pad_labels();
        }
        if (f || st.active_song_idx != s_prev_st.active_song_idx) {
            ko2_song_info_t sinfo;
            bool has_song = ko2_seq_get_active_song_info(&sinfo);
            if (s_lbl_song_hdr && has_song) {
                char hbuf[80];
                snprintf(hbuf, sizeof(hbuf), "P0%u  %.26s  |  %s  |  FX:%s", sinfo.project_num, sinfo.title, sinfo.key, sinfo.fx_name);
                lv_label_set_text(s_lbl_song_hdr, hbuf);
            }
            for (int si = 0; si < 4; si++) {
                if (s_sec_lbls[si] && has_song && si < sinfo.section_count) {
                    char sn[28];
                    snprintf(sn, sizeof(sn), "S%d\n%s", si + 1, sinfo.section_names[si]);
                    lv_label_set_text(s_sec_lbls[si], sn);
                }
            }
        }
        if (f || st.active_morph != s_prev_st.active_morph) {
            for (int i = 0; i < 5; i++) {
                if (s_btn_morph[i]) lv_obj_set_style_bg_color(s_btn_morph[i], lv_color_hex((st.active_morph == MORPH_VALUES[i]) ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            }
        }
        bool matrix_dirty = f || st.active_section != s_prev_st.active_section || st.queued_section != s_prev_st.queued_section;
        if (!matrix_dirty) {
            for (int g = 0; g < KO2_GROUPS; g++) {
                if (st.lane_section[g] != s_prev_st.lane_section[g] || st.queued_lane[g] != s_prev_st.queued_lane[g]) {
                    matrix_dirty = true;
                    break;
                }
            }
        }
        if (matrix_dirty) {
            for (int si = 0; si < 4; si++) {
                uint8_t sidx = (uint8_t)(si + 1);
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
        }
        for (int g = 0; g < KO2_GROUPS; g++) {
            if (f || st.muted[g] != s_prev_st.muted[g]) {
                if (s_btn_mute[g]) lv_obj_set_style_bg_color(s_btn_mute[g], lv_color_hex(st.muted[g] ? 0xD32F2F : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            }
            if (f || st.soloed[g] != s_prev_st.soloed[g]) {
                if (s_btn_solo[g]) lv_obj_set_style_bg_color(s_btn_solo[g], lv_color_hex(st.soloed[g] ? UI_ACCENT_PHOTO : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            }
            if (f || fabsf(st.energy[g] - s_prev_st.energy[g]) > 0.01f) {
                if (s_btn_energy[g]) {
                    char eb[12];
                    snprintf(eb, sizeof(eb), "%d%%", (int)roundf(st.energy[g] * 100.0f));
                    lv_label_set_text(lv_obj_get_child(s_btn_energy[g], 0), eb);
                }
            }
        }
        for (int m = 0; m < KO2_MACRO_COUNT; m++) {
            if (f || st.macros[m] != s_prev_st.macros[m]) {
                if (s_btn_macro[m]) lv_obj_set_style_bg_color(s_btn_macro[m], lv_color_hex(st.macros[m] ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            }
        }
        if (f || fabsf(st.fx_x - s_prev_st.fx_x) > 0.005f || fabsf(st.fx_y - s_prev_st.fx_y) > 0.005f) {
            if (s_xy_pad && s_xy_dot) {
                int32_t pw = lv_obj_get_width(s_xy_pad), ph = lv_obj_get_height(s_xy_pad);
                if (pw > 20 && ph > 20) {
                    lv_obj_set_pos(s_xy_dot, (int32_t)(st.fx_x * (float)(pw - 18)), (int32_t)((1.0f - st.fx_y) * (float)(ph - 18)));
                }
            }
            if (s_lbl_xy) {
                char xyb[40];
                snprintf(xyb, sizeof(xyb), "FX XY  CC12:%u  CC13:%u",
                         (unsigned)roundf(st.fx_x * 127.0f), (unsigned)roundf(st.fx_y * 127.0f));
                lv_label_set_text(s_lbl_xy, xyb);
            }
        }
        for (int p = 0; p < KO2_PADS_PER_GROUP; p++) {
            if (!s_pad_btns[p]) continue;
            uint32_t age = now - st.pad_flash_ms[s_selected_pad_group][p];
            bool lit = (st.pad_flash_ms[s_selected_pad_group][p] > 0 && age < 140);
            if (f || lit != s_pad_lit[p]) {
                s_pad_lit[p] = lit;
                lv_obj_set_style_bg_color(s_pad_btns[p], lv_color_hex(lit ? LANE_COLORS[s_selected_pad_group] : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            }
        }
    } else if (s_view == KO2_VIEW_EDIT) {
        int cur_col = (st.is_playing && st.cur_bar == (s_ed_bar + 1)) ? (int)(st.cur_step16 - 1) : -1;
        if (cur_col != s_ed_prev_playhead) {
            if (s_ed_prev_playhead >= 0 && s_ed_prev_playhead < 16) {
                for (int r = 0; r < 6; r++) {
                    if (s_ed_cells[r][s_ed_prev_playhead]) {
                        lv_obj_set_style_border_color(s_ed_cells[r][s_ed_prev_playhead], lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
                        lv_obj_set_style_border_width(s_ed_cells[r][s_ed_prev_playhead], 1, LV_PART_MAIN);
                    }
                }
            }
            if (cur_col >= 0 && cur_col < 16) {
                for (int r = 0; r < 6; r++) {
                    if (s_ed_cells[r][cur_col]) {
                        lv_obj_set_style_border_color(s_ed_cells[r][cur_col], lv_color_hex(0xFFFFFF), LV_PART_MAIN);
                        lv_obj_set_style_border_width(s_ed_cells[r][cur_col], 2, LV_PART_MAIN);
                    }
                }
            }
            s_ed_prev_playhead = cur_col;
        }
    } else if (s_view == KO2_VIEW_NEW_HW) {
        ko2_transfer_status_t xs = { 0 };
        ko2_transfer_get_status(&xs);
        if (s_bar_xfer) lv_bar_set_value(s_bar_xfer, xs.pct, LV_ANIM_OFF);
        if (s_lbl_hw_status && (xs.active || xs.finished)) {
            char xmsg[136];
            snprintf(xmsg, sizeof(xmsg), "[%u%%] %s: %s", (unsigned)xs.pct, xs.phase, xs.detail);
            lv_label_set_text(s_lbl_hw_status, xmsg);
        }
    }

    s_prev_st = st;
    s_prev_valid = true;
}

/* -------------------- Lazy Single-Pane Builders -------------------- */

static void build_perform_pane(lv_obj_t *pane)
{
    /* LEFT: PAGINATED SETLIST & MORPH */
    lv_obj_t *left = make_card(pane, 8, 4, 224, 470);
    lv_obj_set_style_pad_all(left, 8, LV_PART_MAIN);

    s_lbl_setlist_hdr = lv_label_create(left);
    lv_label_set_text(s_lbl_setlist_hdr, "SETLIST");
    lv_obj_set_pos(s_lbl_setlist_hdr, 2, 0);
    lv_obj_set_style_text_color(s_lbl_setlist_hdr, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_setlist_hdr, &lv_font_montserrat_12, LV_PART_MAIN);

    /* 5 visible song slots (paginated -> ultra-low RAM, zero scroll jank) */
    for (int i = 0; i < SETLIST_PAGE_SIZE; i++) {
        lv_obj_t *btn = make_btn(left, NULL, 206, 44, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                 &lv_font_montserrat_12, on_song_slot_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_pos(btn, 0, 20 + i * 48);
        lv_obj_set_style_pad_hor(btn, 8, LV_PART_MAIN);

        lv_obj_t *lbl = lv_label_create(btn);
        lv_obj_add_style(lbl, &s_st_btn_lbl, LV_PART_MAIN);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lbl, 188);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
        s_song_btns[i] = btn;
        s_song_lbls[i] = lbl;
    }

    /* Setlist pagination bar */
    lv_obj_t *b_prev = make_btn(left, LV_SYMBOL_PREV, 54, 30, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                &lv_font_montserrat_12, on_setlist_page_delta, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    lv_obj_set_pos(b_prev, 0, 262);
    s_lbl_setlist_pg = lv_label_create(left);
    lv_label_set_text(s_lbl_setlist_pg, "1 / 1");
    lv_obj_set_pos(s_lbl_setlist_pg, 76, 269);
    lv_obj_set_style_text_color(s_lbl_setlist_pg, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_setlist_pg, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_t *b_next = make_btn(left, LV_SYMBOL_NEXT, 54, 30, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                &lv_font_montserrat_12, on_setlist_page_delta, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_set_pos(b_next, 152, 262);

    /* SD Rescan / NAS Sync */
    lv_obj_t *b_rs = make_btn(left, "ALL PACKS", 100, 30, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_ACCENT_SETUP,
                              &lv_font_montserrat_12, on_rescan_click, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(b_rs, 0, 298);
    lv_obj_t *b_ns = make_btn(left, "SYNC NAS", 100, 30, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY,
                              &lv_font_montserrat_12, on_sync_nas_click, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(b_ns, 106, 298);

    lv_obj_t *m_hdr = lv_label_create(left);
    lv_label_set_text(m_hdr, "LIVE GENRE MORPH");
    lv_obj_set_pos(m_hdr, 2, 336);
    lv_obj_set_style_text_color(m_hdr, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(m_hdr, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int i = 0; i < 5; i++) {
        s_btn_morph[i] = make_btn(left, MORPH_LABELS[i], 100, 28, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                  &lv_font_montserrat_12, on_morph_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_morph[i], (i % 2) * 106, 356 + (i / 2) * 33);
    }

    /* CENTER: MATRIX + MIXER + MACROS */
    lv_obj_t *center = make_card(pane, 240, 4, 474, 470);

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
    lv_obj_t *right = make_card(pane, 722, 4, 294, 470);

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
    lv_obj_remove_flag(s_xy_dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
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

    refresh_setlist_page();
    refresh_pad_labels();
}

static void build_step_editor_pane(lv_obj_t *pane)
{
    lv_obj_t *card = make_card(pane, 8, 4, 1008, 470);
    lv_obj_set_style_pad_all(card, 12, LV_PART_MAIN);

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

    for (int st = 0; st < 16; st++) {
        lv_obj_t *sl = lv_label_create(card);
        char nb[8];
        snprintf(nb, sizeof(nb), "%02d", st + 1);
        lv_label_set_text(sl, nb);
        lv_obj_set_pos(sl, 118 + st * 54 + 16, 44);
        lv_obj_set_style_text_color(sl, lv_color_hex((st % 4 == 0) ? UI_ACCENT_VJ : UI_COL_TEXT_MUTED), LV_PART_MAIN);
        lv_obj_set_style_text_font(sl, &lv_font_montserrat_12, LV_PART_MAIN);
    }

    /* 6-pad x 16-step matrix: label-less lightweight buttons (saves 96 label objects!) */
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
            s_ed_cells[r][st] = make_btn(card, NULL, 48, 50, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                         &lv_font_montserrat_12, on_ed_cell_click, LV_EVENT_CLICKED, (void *)packed);
            lv_obj_set_pos(s_ed_cells[r][st], 114 + st * 54, y);
        }
    }

    s_lbl_ed_status = lv_label_create(card);
    lv_label_set_text(s_lbl_ed_status, "Tap steps to edit live -> SAVE .PPAK writes directly to /sdcard/KO2/packs/");
    lv_obj_align(s_lbl_ed_status, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_text_color(s_lbl_ed_status, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_ed_status, &lv_font_montserrat_12, LV_PART_MAIN);

    refresh_step_editor_ui();
}

static void build_strudel_pane(lv_obj_t *pane)
{
    lv_obj_t *card = make_card(pane, 8, 4, 1008, 470);
    lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);

    lv_obj_t *hdr = lv_label_create(card);
    lv_label_set_text(hdr, "STRUDEL // EUCLIDEAN LIVE PATTERN COMPOSER (BJORKLUND ENGINE)");
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_16, LV_PART_MAIN);

    static const char *PRESETS[6] = {
        "BERLIN 4x4", "DETROIT BROKEN", "ACID 303", "POLY EUCLID 5/7", "JUNGLE BREAK", "DUB MINIMAL"
    };
    for (int i = 0; i < 6; i++) {
        lv_obj_t *b = make_btn(card, PRESETS[i], 154, 44, UI_COL_SURFACE_ALT, UI_ACCENT_VJ, UI_COL_TEXT,
                               &lv_font_montserrat_12, on_strudel_preset, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_pos(b, i * 163, 34);
    }

    static const char *EU_NAMES[6] = { "KICK (k/16)", "CLAP (k/16)", "HI-HAT (k/16)", "BASS (k/16)", "SYNTH (k/16)", "ROTATION" };
    for (int i = 0; i < 6; i++) {
        int col = i % 3;
        int row = i / 3;
        lv_obj_t *box = make_card(card, col * 328, 96 + row * 94, 314, 82);
        lv_obj_set_style_bg_color(box, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);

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

    lv_obj_t *cbox = make_card(card, 0, 294, 974, 138);
    lv_obj_set_style_bg_color(cbox, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(cbox, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_pad_all(cbox, 14, LV_PART_MAIN);

    s_lbl_eu_code = lv_label_create(cbox);
    lv_obj_set_style_text_color(s_lbl_eu_code, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_eu_code, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_eu_code, 8, LV_PART_MAIN);
    refresh_strudel_ui();
}

static void build_new_hw_pane(lv_obj_t *pane)
{
    lv_obj_t *left = make_card(pane, 8, 4, 504, 470);
    lv_obj_set_style_pad_all(left, 14, LV_PART_MAIN);

    lv_obj_t *h1 = lv_label_create(left);
    lv_label_set_text(h1, "+ NEW SONG & TARGET SLOT (P1-P9)");
    lv_obj_set_pos(h1, 0, 0);
    lv_obj_set_style_text_color(h1, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(h1, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_new_cfg = lv_label_create(left);
    lv_obj_set_pos(s_lbl_new_cfg, 0, 18);
    lv_obj_set_style_text_color(s_lbl_new_cfg, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_new_cfg, &lv_font_montserrat_12, LV_PART_MAIN);
    refresh_new_cfg_lbl();

    static const char *ST_BTN[6] = { "BERLIN", "DETROIT", "ACID", "DUB", "BREAK", "BLANK" };
    for (int i = 0; i < 6; i++) {
        lv_obj_t *b = make_btn(left, ST_BTN[i], 74, 28, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                               &lv_font_montserrat_12, on_new_style, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_pos(b, i * 79, 38);
    }

    lv_obj_t *bm = make_btn(left, "BPM -4", 70, 30, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_new_bpm, LV_EVENT_CLICKED, (void *)(intptr_t)-4);
    lv_obj_set_pos(bm, 0, 72);
    lv_obj_t *bp = make_btn(left, "BPM +4", 70, 30, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, &lv_font_montserrat_12, on_new_bpm, LV_EVENT_CLICKED, (void *)(intptr_t)4);
    lv_obj_set_pos(bp, 75, 72);
    lv_obj_t *bc = make_btn(left, "+ CREATE SONG", 150, 30, UI_ACCENT_VJ, UI_ACCENT_VJ, UI_COL_TEXT, &lv_font_montserrat_12, on_create_new_song, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bc, 152, 72);
    lv_obj_t *bsnd = make_btn(left, "SEND SONG -> KO2", 164, 30, UI_ACCENT_SETUP, UI_ACCENT_SETUP, UI_COL_BG, &lv_font_montserrat_12, on_send_active_song_ko2, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bsnd, 308, 72);

    for (int p = 1; p <= 9; p++) {
        char pn[6];
        snprintf(pn, sizeof(pn), "P%d", p);
        lv_obj_t *b = make_btn(left, pn, 48, 28, UI_COL_SURFACE_ALT, UI_ACCENT_VJ, UI_COL_TEXT,
                               &lv_font_montserrat_12, on_new_slot, LV_EVENT_CLICKED, (void *)(uintptr_t)p);
        lv_obj_set_pos(b, (p - 1) * 53, 108);
    }

    lv_obj_t *h2 = lv_label_create(left);
    lv_label_set_text(h2, "SWITCH ACTIVE PROJECT ON EP-133 (SYSEX P01-P09)");
    lv_obj_set_pos(h2, 0, 144);
    lv_obj_set_style_text_color(h2, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(h2, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int p = 1; p <= 9; p++) {
        char pn[8];
        snprintf(pn, sizeof(pn), "P0%d", p);
        lv_obj_t *b = make_btn(left, pn, 90, 34, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_COL_TEXT,
                               &lv_font_montserrat_14, on_hw_open_proj, LV_EVENT_CLICKED, (void *)(uintptr_t)p);
        lv_obj_set_pos(b, ((p - 1) % 5) * 95, 164 + ((p - 1) / 5) * 40);
    }

    lv_obj_t *h3 = lv_label_create(left);
    lv_label_set_text(h3, "KO2 HARDWARE FLASH & FULL BACKUP (USB-MIDI SYSEX)");
    lv_obj_set_pos(h3, 0, 252);
    lv_obj_set_style_text_color(h3, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
    lv_obj_set_style_text_font(h3, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Backup file selector row */
    lv_obj_t *bpv = make_btn(left, LV_SYMBOL_PREV, 36, 30, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                             &lv_font_montserrat_12, on_bak_cycle, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    lv_obj_set_pos(bpv, 0, 272);
    s_lbl_bak_sel = lv_label_create(left);
    lv_obj_set_pos(s_lbl_bak_sel, 44, 279);
    lv_obj_set_width(s_lbl_bak_sel, 386);
    lv_label_set_long_mode(s_lbl_bak_sel, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_bak_sel, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_bak_sel, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_t *bnx = make_btn(left, LV_SYMBOL_NEXT, 36, 30, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                             &lv_font_montserrat_12, on_bak_cycle, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_set_pos(bnx, 436, 272);

    lv_obj_t *bfl = make_btn(left, LV_SYMBOL_UPLOAD " FLASH -> KO2", 124, 38, UI_ACCENT_VJ, UI_ACCENT_VJ, UI_COL_TEXT,
                             &lv_font_montserrat_12, on_flash_backup_ko2, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bfl, 0, 310);
    lv_obj_t *bld = make_btn(left, "LOAD SET", 94, 38, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY,
                             &lv_font_montserrat_12, on_load_backup_setlist, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bld, 128, 310);
    lv_obj_t *bbk = make_btn(left, LV_SYMBOL_DOWNLOAD " BACKUP SD", 142, 38, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_ACCENT_SETUP,
                             &lv_font_montserrat_12, on_backup_from_ko2, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bbk, 226, 310);
    lv_obj_t *bcn = make_btn(left, "STOP", 98, 38, 0x3A1818, 0xD32F2F, 0xFF8A80,
                             &lv_font_montserrat_12, on_cancel_xfer, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(bcn, 374, 310);

    s_bar_xfer = lv_bar_create(left);
    lv_obj_set_pos(s_bar_xfer, 0, 360);
    lv_obj_set_size(s_bar_xfer, 472, 14);
    lv_bar_set_range(s_bar_xfer, 0, 100);
    lv_obj_set_style_bg_color(s_bar_xfer, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_xfer, lv_color_hex(UI_ACCENT_SETUP), LV_PART_INDICATOR);

    s_lbl_hw_status = lv_label_create(left);
    lv_label_set_text(s_lbl_hw_status, "Ready: Switch P01-P09, Send Song, Flash .pak, or Backup KO2 to SD.");
    lv_label_set_long_mode(s_lbl_hw_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_lbl_hw_status, 472);
    lv_obj_set_pos(s_lbl_hw_status, 0, 382);
    lv_obj_set_style_text_color(s_lbl_hw_status, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hw_status, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Load backup list from /KO2/backups */
    if (!s_bak_cache) {
        s_bak_cache = heap_caps_calloc(32, sizeof(sd_file_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_bak_total = 0;
    if (s_bak_cache && sd_storage_is_mounted()) {
        static const char *const bak_exts[] = { ".pak", ".ppak" };
        s_bak_total = sd_storage_scan_dir(sd_storage_backups_dir(), bak_exts, 2, s_bak_cache, 32);
    }
    refresh_backup_selector();

    /* Right: Paginated Loops Sample Library Browser (/KO2/samples/) */
    lv_obj_t *right = make_card(pane, 520, 4, 496, 470);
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

    lv_obj_t *sbox = make_card(right, 0, 64, 464, 336);
    lv_obj_set_style_bg_color(sbox, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_pad_all(sbox, 10, LV_PART_MAIN);

    for (int i = 0; i < SAMPLE_PAGE_SIZE; i++) {
        s_sample_rows[i] = lv_label_create(sbox);
        lv_obj_add_style(s_sample_rows[i], &s_st_btn_lbl, LV_PART_MAIN);
        lv_label_set_long_mode(s_sample_rows[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_width(s_sample_rows[i], 440);
        lv_obj_set_pos(s_sample_rows[i], 0, i * 31);
        lv_label_set_text(s_sample_rows[i], "");
    }

    lv_obj_t *sp_prev = make_btn(right, LV_SYMBOL_PREV " PREV", 86, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                 &lv_font_montserrat_12, on_sample_pg, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    lv_obj_set_pos(sp_prev, 0, 408);
    s_lbl_sample_pg = lv_label_create(right);
    lv_obj_set_pos(s_lbl_sample_pg, 100, 415);
    lv_obj_set_style_text_color(s_lbl_sample_pg, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sample_pg, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_t *sp_next = make_btn(right, "NEXT " LV_SYMBOL_NEXT, 86, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                 &lv_font_montserrat_12, on_sample_pg, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_set_pos(sp_next, 378, 408);

    load_sample_category(s_sample_cat);
}

static void switch_view(ko2_view_t v)
{
    s_view = v;
    for (int i = 0; i < 4; i++) {
        if (s_btn_views[i]) {
            bool act = (i == (int)v);
            lv_obj_set_style_bg_color(s_btn_views[i],
                                      lv_color_hex(act ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_views[i], 0),
                                        lv_color_hex(act ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
        }
    }

    if (!s_pane_host) return;
    lv_obj_clean(s_pane_host);
    clear_pane_ptrs();
    s_prev_valid = false;

    switch (v) {
    case KO2_VIEW_PERFORM: build_perform_pane(s_pane_host); break;
    case KO2_VIEW_EDIT:    build_step_editor_pane(s_pane_host); break;
    case KO2_VIEW_STRUDEL: build_strudel_pane(s_pane_host); break;
    case KO2_VIEW_NEW_HW:  build_new_hw_pane(s_pane_host); break;
    }

    ui_sync_timer_cb(NULL);

    ESP_LOGI(TAG, "View=%d | Internal free: %u B | PSRAM free: %u B",
             (int)v,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void ko2_live_open(lv_obj_t *parent)
{
    init_shared_styles();
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    /* ===== TOP TRANSPORT & ANDROID MODE BAR ===== */
    lv_obj_t *tbar = make_card(parent, 8, 4, 1008, 48);
    lv_obj_set_style_pad_hor(tbar, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(tbar, 0, LV_PART_MAIN);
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

    static const char *V_NAMES[4] = { "LIVE", "EDIT", "STRUDEL", "NEW/HW" };
    for (int i = 0; i < 4; i++) {
        s_btn_views[i] = make_btn(tbar, V_NAMES[i], (i >= 2) ? 74 : 58, 34, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_COL_TEXT,
                                  &lv_font_montserrat_12, on_view_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    make_btn(tbar, "PANIC", 54, 32, 0x3A1818, 0xD32F2F, 0xFF8A80, &lv_font_montserrat_12, on_panic_click, LV_EVENT_CLICKED, NULL);

    /* Single lazy pane container */
    s_pane_host = lv_obj_create(parent);
    lv_obj_remove_flag(s_pane_host, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_pane_host, 0, 58);
    lv_obj_set_size(s_pane_host, UI_SCREEN_WIDTH, UI_CONTENT_HEIGHT - 58);
    lv_obj_set_style_bg_opa(s_pane_host, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_pane_host, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_pane_host, 0, LV_PART_MAIN);

    /* Start on the page containing the currently active song */
    ko2_seq_snapshot_t st = { 0 };
    ko2_seq_get_snapshot(&st);
    s_setlist_page = (st.active_song_idx >= 0) ? (st.active_song_idx / SETLIST_PAGE_SIZE) : 0;

    switch_view(KO2_VIEW_PERFORM);
    s_ui_timer = lv_timer_create(ui_sync_timer_cb, 80, NULL);
}

static void ko2_live_close(void)
{
    if (s_ui_timer) { lv_timer_delete(s_ui_timer); s_ui_timer = NULL; }
    free(s_sample_cache);
    s_sample_cache = NULL;
    s_sample_total = 0;
    free(s_bak_cache);
    s_bak_cache = NULL;
    s_bak_total = 0;

    s_pane_host = NULL;
    s_btn_play = s_lbl_play = s_lbl_clock = s_bar_phrase = s_lbl_bpm = NULL;
    s_btn_swing = s_btn_mode = s_btn_quant = s_btn_sysex = NULL;
    memset(s_btn_views, 0, sizeof(s_btn_views));
    clear_pane_ptrs();
    s_prev_valid = false;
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
