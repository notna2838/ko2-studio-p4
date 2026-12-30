#include "app_manager.h"
#include "apps/app_registry.h"
#include "ui_theme.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"
#include "core/wifi_manager.h"

#include <stdio.h>
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#define APP_COUNT 10

static const app_desc_t *s_apps[APP_COUNT];
static const app_desc_t *s_current_app = NULL;

static lv_obj_t *s_topbar = NULL;
static lv_obj_t *s_btn_home = NULL;
static lv_obj_t *s_lbl_title = NULL;
static lv_obj_t *s_dot_midi = NULL;
static lv_obj_t *s_lbl_midi = NULL;
static lv_obj_t *s_dot_wifi = NULL;
static lv_obj_t *s_lbl_wifi = NULL;
static lv_obj_t *s_dot_sd = NULL;
static lv_obj_t *s_lbl_sd = NULL;
static lv_obj_t *s_lbl_psram = NULL;
static lv_obj_t *s_content_area = NULL;
static lv_timer_t *s_status_timer = NULL;

static void update_status_pills(void)
{
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

    if (s_lbl_midi && s_dot_midi) {
        usb_midi_status_t ms = { 0 };
        usb_midi_get_status(&ms);
        bool recent = (ms.last_activity_ms > 0 && (now_ms - ms.last_activity_ms) < 250);
        if (ms.connected) {
            char buf[36];
            snprintf(buf, sizeof(buf), "MIDI: %.18s", ms.product_name);
            lv_label_set_text(s_lbl_midi, buf);
            lv_obj_set_style_bg_color(s_dot_midi,
                                      lv_color_hex(recent ? UI_ACCENT_VJ : UI_ACCENT_SETUP), LV_PART_MAIN);
        } else {
            lv_label_set_text(s_lbl_midi, "MIDI: WAIT");
            lv_obj_set_style_bg_color(s_dot_midi, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
        }
    }

    if (s_lbl_wifi && s_dot_wifi) {
        wifi_mgr_status_t ws = { 0 };
        wifi_manager_get_status(&ws);
        if (ws.state == WIFI_STATE_CONNECTED && ws.ip_str[0]) {
            char buf[32];
            snprintf(buf, sizeof(buf), "WI-FI: %s", ws.ip_str);
            lv_label_set_text(s_lbl_wifi, buf);
            lv_obj_set_style_bg_color(s_dot_wifi, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
        } else if (ws.state == WIFI_STATE_CONNECTING || ws.state == WIFI_STATE_INITIALIZING) {
            lv_label_set_text(s_lbl_wifi, "WI-FI: INIT");
            lv_obj_set_style_bg_color(s_dot_wifi, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
        } else {
            lv_label_set_text(s_lbl_wifi, "WI-FI: OFF");
            lv_obj_set_style_bg_color(s_dot_wifi, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
        }
    }

    if (s_lbl_sd && s_dot_sd) {
        bool ok = sd_storage_is_mounted();
        lv_label_set_text(s_lbl_sd, ok ? "SD: OK" : "SD: --");
        lv_obj_set_style_bg_color(s_dot_sd, lv_color_hex(ok ? UI_ACCENT_SETUP : UI_COL_TEXT_MUTED), LV_PART_MAIN);
    }

    if (s_lbl_psram) {
        size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        float psram_mb = (float)free_psram / (1024.0f * 1024.0f);
        char buf[44];
        snprintf(buf, sizeof(buf), "IRAM:%uK | %.1fM",
                 (unsigned)(free_int / 1024U), psram_mb);
        lv_label_set_text(s_lbl_psram, buf);
    }
}

static void status_timer_cb(lv_timer_t *t)
{
    (void)t;
    update_status_pills();
}

static lv_obj_t *create_status_pill(lv_obj_t *parent, const char *text, uint32_t dot_hex,
                                    lv_obj_t **out_dot, lv_obj_t **out_label)
{
    lv_obj_t *pill = lv_obj_create(parent);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 32);
    lv_obj_set_style_bg_color(pill, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(pill, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(pill, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(pill, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(pill, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(pill, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(pill, 6, LV_PART_MAIN);

    if (dot_hex != 0 || out_dot != NULL) {
        lv_obj_t *dot = lv_obj_create(pill);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, 8, 8);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(dot_hex ? dot_hex : UI_COL_TEXT_MUTED), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(dot, 0, LV_PART_MAIN);
        if (out_dot) *out_dot = dot;
    }

    lv_obj_t *lbl = lv_label_create(pill);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, LV_PART_MAIN);

    if (out_label) *out_label = lbl;
    return pill;
}

static void on_home_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        app_manager_open(APP_ID_HOME);
    }
}

static void on_wifi_pill_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        app_manager_open(APP_ID_BOARD_SETUP);
    }
}

static void on_tile_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        const app_desc_t *desc = (const app_desc_t *)lv_event_get_user_data(e);
        if (desc != NULL) {
            app_manager_open(desc->id);
        }
    }
}

static void build_topbar(lv_obj_t *root)
{
    s_topbar = lv_obj_create(root);
    lv_obj_remove_flag(s_topbar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_topbar, 0, 0);
    lv_obj_set_size(s_topbar, UI_SCREEN_WIDTH, UI_TOPBAR_HEIGHT);
    lv_obj_set_style_bg_color(s_topbar, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_topbar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_topbar, 1, LV_PART_MAIN);
    lv_obj_set_style_border_side(s_topbar, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_topbar, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_radius(s_topbar, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(s_topbar, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(s_topbar, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_topbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_topbar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* Left cluster: HOME button + Title */
    lv_obj_t *left = lv_obj_create(s_topbar);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(left, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_style_bg_opa(left, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(left, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(left, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(left, 12, LV_PART_MAIN);

    s_btn_home = lv_button_create(left);
    lv_obj_set_size(s_btn_home, 98, 38);
    lv_obj_set_style_bg_color(s_btn_home, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_btn_home, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_btn_home, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_btn_home, 10, LV_PART_MAIN);
    lv_obj_add_event_cb(s_btn_home, on_home_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_home = lv_label_create(s_btn_home);
    lv_label_set_text(lbl_home, LV_SYMBOL_LEFT " HOME");
    lv_obj_set_style_text_color(lbl_home, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_home, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_center(lbl_home);
    lv_obj_add_flag(s_btn_home, LV_OBJ_FLAG_HIDDEN);

    s_lbl_title = lv_label_create(left);
    lv_label_set_text(s_lbl_title, "KO2 STUDIO  //  P4");
    lv_obj_set_style_text_color(s_lbl_title, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_title, &lv_font_montserrat_20, LV_PART_MAIN);

    /* Right cluster: Live Status pills */
    lv_obj_t *right = lv_obj_create(s_topbar);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(right, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_style_bg_opa(right, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(right, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(right, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right, 8, LV_PART_MAIN);

    create_status_pill(right, "MIDI: WAIT", UI_COL_TEXT_MUTED, &s_dot_midi, &s_lbl_midi);
    lv_obj_t *wpill = create_status_pill(right, "WI-FI: INIT", UI_ACCENT_PHOTO, &s_dot_wifi, &s_lbl_wifi);
    lv_obj_add_flag(wpill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(wpill, on_wifi_pill_clicked, LV_EVENT_CLICKED, NULL);
    create_status_pill(right, "SD: --", UI_COL_TEXT_MUTED, &s_dot_sd, &s_lbl_sd);
    create_status_pill(right, "-- MB", 0, NULL, &s_lbl_psram);

    update_status_pills();
    s_status_timer = lv_timer_create(status_timer_cb, 600, NULL);
}

static void render_home_grid(lv_obj_t *parent)
{
    /* Sleek 5x2 grid (10 apps) fitting cleanly on 1024x540 with zero scroll */
    lv_obj_set_layout(parent, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(parent, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(parent, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(parent, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_column(parent, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_row(parent, 14, LV_PART_MAIN);

    for (int i = 0; i < APP_COUNT; i++) {
        const app_desc_t *desc = s_apps[i];

        lv_obj_t *card = lv_obj_create(parent);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(card, 190, 244);
        lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(card, 16, LV_PART_MAIN);
        lv_obj_set_style_pad_all(card, 12, LV_PART_MAIN);

        lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_border_color(card, lv_color_hex(desc->accent_hex), LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_border_width(card, 2, LV_PART_MAIN | LV_STATE_PRESSED);

        /* Top accent bar */
        lv_obj_t *accent_bar = lv_obj_create(card);
        lv_obj_remove_flag(accent_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(accent_bar, 42, 4);
        lv_obj_set_pos(accent_bar, 0, 0);
        lv_obj_set_style_bg_color(accent_bar, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
        lv_obj_set_style_border_width(accent_bar, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(accent_bar, 2, LV_PART_MAIN);

        /* Status badge */
        lv_obj_t *badge = lv_obj_create(card);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(badge, LV_SIZE_CONTENT, 20);
        lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, 0, -2);
        lv_obj_set_style_bg_color(badge, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(badge, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
        lv_obj_set_style_border_width(badge, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(badge, 10, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(badge, 6, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(badge, 0, LV_PART_MAIN);

        lv_obj_t *lbl_badge = lv_label_create(badge);
        lv_label_set_text(lbl_badge, desc->badge_text);
        lv_obj_set_style_text_color(lbl_badge, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl_badge, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(lbl_badge);

        /* Icon box */
        lv_obj_t *icon_box = lv_obj_create(card);
        lv_obj_remove_flag(icon_box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(icon_box, 46, 46);
        lv_obj_set_pos(icon_box, 0, 22);
        lv_obj_set_style_bg_color(icon_box, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(icon_box, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
        lv_obj_set_style_border_width(icon_box, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(icon_box, 12, LV_PART_MAIN);

        lv_obj_t *lbl_icon = lv_label_create(icon_box);
        lv_label_set_text(lbl_icon, desc->icon_symbol);
        lv_obj_set_style_text_color(lbl_icon, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl_icon, &lv_font_montserrat_20, LV_PART_MAIN);
        lv_obj_center(lbl_icon);

        /* Title */
        lv_obj_t *lbl_title = lv_label_create(card);
        lv_label_set_text(lbl_title, desc->title);
        lv_obj_set_width(lbl_title, 164);
        lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_CLIP);
        lv_obj_set_pos(lbl_title, 0, 78);
        lv_obj_set_style_text_color(lbl_title, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_16, LV_PART_MAIN);

        /* Subtitle */
        lv_obj_t *lbl_sub = lv_label_create(card);
        lv_label_set_text(lbl_sub, desc->subtitle);
        lv_label_set_long_mode(lbl_sub, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lbl_sub, 164);
        lv_obj_set_pos(lbl_sub, 0, 106);
        lv_obj_set_style_text_color(lbl_sub, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl_sub, &lv_font_montserrat_12, LV_PART_MAIN);

        /* Bottom hint */
        lv_obj_t *lbl_open = lv_label_create(card);
        lv_label_set_text(lbl_open, "OPEN  " LV_SYMBOL_RIGHT);
        lv_obj_align(lbl_open, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
        lv_obj_set_style_text_color(lbl_open, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl_open, &lv_font_montserrat_12, LV_PART_MAIN);

        lv_obj_add_event_cb(card, on_tile_clicked, LV_EVENT_CLICKED, (void *)desc);
    }
}

void app_render_placeholder_screen(lv_obj_t *parent,
                                   const app_desc_t *desc,
                                   const char *pipeline_summary,
                                   const char *const *planned_items,
                                   size_t item_count)
{
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    lv_obj_t *panel = lv_obj_create(parent);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(panel, 940, 470);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(panel, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(panel, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(panel, 18, LV_PART_MAIN);
    lv_obj_set_style_pad_all(panel, 28, LV_PART_MAIN);

    lv_obj_t *stripe = lv_obj_create(panel);
    lv_obj_remove_flag(stripe, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(stripe, 6, 412);
    lv_obj_set_pos(stripe, 0, 0);
    lv_obj_set_style_bg_color(stripe, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
    lv_obj_set_style_border_width(stripe, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(stripe, 3, LV_PART_MAIN);

    lv_obj_t *lbl_hdr = lv_label_create(panel);
    char hdr_buf[96];
    snprintf(hdr_buf, sizeof(hdr_buf), "%s   %s", desc->icon_symbol, desc->title);
    lv_label_set_text(lbl_hdr, hdr_buf);
    lv_obj_set_pos(lbl_hdr, 28, 8);
    lv_obj_set_style_text_color(lbl_hdr, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_hdr, &lv_font_montserrat_26, LV_PART_MAIN);

    lv_obj_t *badge = lv_obj_create(panel);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(badge, LV_SIZE_CONTENT, 30);
    lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, 0, 8);
    lv_obj_set_style_bg_color(badge, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(badge, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
    lv_obj_set_style_border_width(badge, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(badge, 15, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(badge, 14, LV_PART_MAIN);

    lv_obj_t *lbl_badge = lv_label_create(badge);
    char bbuf[48];
    snprintf(bbuf, sizeof(bbuf), "PLANNED  //  %s", desc->badge_text);
    lv_label_set_text(lbl_badge, bbuf);
    lv_obj_set_style_text_color(lbl_badge, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_badge, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(lbl_badge);

    lv_obj_t *lbl_sub = lv_label_create(panel);
    lv_label_set_text(lbl_sub, desc->subtitle);
    lv_obj_set_pos(lbl_sub, 28, 52);
    lv_obj_set_style_text_color(lbl_sub, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_sub, &lv_font_montserrat_16, LV_PART_MAIN);

    lv_obj_t *pipe_box = lv_obj_create(panel);
    lv_obj_remove_flag(pipe_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(pipe_box, 850, 74);
    lv_obj_set_pos(pipe_box, 28, 98);
    lv_obj_set_style_bg_color(pipe_box, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(pipe_box, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(pipe_box, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(pipe_box, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(pipe_box, 16, LV_PART_MAIN);

    lv_obj_t *lbl_pipe = lv_label_create(pipe_box);
    lv_label_set_text(lbl_pipe, pipeline_summary);
    lv_label_set_long_mode(lbl_pipe, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl_pipe, 816);
    lv_obj_set_style_text_color(lbl_pipe, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_pipe, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_align(lbl_pipe, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *lbl_plan_hdr = lv_label_create(panel);
    lv_label_set_text(lbl_plan_hdr, "MODULE ROADMAP");
    lv_obj_set_pos(lbl_plan_hdr, 28, 198);
    lv_obj_set_style_text_color(lbl_plan_hdr, lv_color_hex(desc->accent_hex), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_plan_hdr, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *list = lv_obj_create(panel);
    lv_obj_remove_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(list, 850, 180);
    lv_obj_set_pos(list, 28, 224);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(list, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 12, LV_PART_MAIN);

    for (size_t i = 0; i < item_count; i++) {
        lv_obj_t *item = lv_label_create(list);
        char ibuf[160];
        snprintf(ibuf, sizeof(ibuf), LV_SYMBOL_OK "   %s", planned_items[i]);
        lv_label_set_text(item, ibuf);
        lv_label_set_long_mode(item, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(item, 840);
        lv_obj_set_style_text_color(item, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(item, &lv_font_montserrat_16, LV_PART_MAIN);
    }
}

void app_manager_open(app_id_t id)
{
    if (s_content_area == NULL) {
        return;
    }

    if (s_current_app != NULL && s_current_app->on_close != NULL) {
        s_current_app->on_close();
    }
    s_current_app = NULL;

    lv_obj_clean(s_content_area);
    lv_obj_set_style_pad_all(s_content_area, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_column(s_content_area, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_content_area, 0, LV_PART_MAIN);
    lv_obj_set_layout(s_content_area, LV_LAYOUT_NONE);

    update_status_pills();

    if (id == APP_ID_HOME) {
        lv_obj_add_flag(s_btn_home, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_lbl_title, "KO2 STUDIO  //  P4");
        render_home_grid(s_content_area);
        return;
    }

    for (int i = 0; i < APP_COUNT; i++) {
        if (s_apps[i]->id == id) {
            s_current_app = s_apps[i];
            break;
        }
    }

    if (s_current_app == NULL) {
        lv_obj_add_flag(s_btn_home, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_lbl_title, "KO2 STUDIO  //  P4");
        render_home_grid(s_content_area);
        return;
    }

    lv_obj_remove_flag(s_btn_home, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_lbl_title, s_current_app->title);

    if (s_current_app->on_open != NULL) {
        s_current_app->on_open(s_content_area);
    }
}

void app_manager_init(void)
{
    s_apps[0] = app_ko2_live_desc();
    s_apps[1] = app_vj_clips_desc();
    s_apps[2] = app_file_explorer_desc();
    s_apps[3] = app_board_setup_desc();
    s_apps[4] = app_fuzzy_techno_desc();
    s_apps[5] = app_photo_frame_desc();
    s_apps[6] = app_ai_art_desc();
    s_apps[7] = app_jellyfin_desc();
    s_apps[8] = app_la_marzocco_desc();
    s_apps[9] = app_castle_fight_desc();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR | LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(scr, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(scr, 0, LV_PART_MAIN);

    build_topbar(scr);

    s_content_area = lv_obj_create(scr);
    lv_obj_remove_flag(s_content_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_content_area, 0, UI_TOPBAR_HEIGHT);
    lv_obj_set_size(s_content_area, UI_SCREEN_WIDTH, UI_CONTENT_HEIGHT);
    lv_obj_set_style_bg_color(s_content_area, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_content_area, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_content_area, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_content_area, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_content_area, 0, LV_PART_MAIN);

    app_manager_open(APP_ID_HOME);
}
