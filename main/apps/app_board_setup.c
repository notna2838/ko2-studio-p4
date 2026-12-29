#include "app_registry.h"
#include "ui_theme.h"
#include "lcd7b.h"

#include <inttypes.h>
#include <stdio.h>
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"

#define TOUCH_DOT_MAX 120
#define TOUCH_DOT_SIZE 10

static lv_obj_t *s_lbl_info = NULL;
static lv_obj_t *s_lbl_touch = NULL;
static lv_obj_t *s_touch_pad = NULL;
static lv_obj_t *s_dots[TOUCH_DOT_MAX];
static int s_dot_head = 0;

static void clear_dots(void)
{
    for (int i = 0; i < TOUCH_DOT_MAX; i++) {
        if (s_dots[i] != NULL) {
            lv_obj_delete(s_dots[i]);
            s_dots[i] = NULL;
        }
    }
    s_dot_head = 0;
    if (s_lbl_touch != NULL) {
        lv_label_set_text(s_lbl_touch, "Touch: X=---  Y=---");
    }
}

static void refresh_system_info(void)
{
    if (s_lbl_info == NULL) {
        return;
    }

    esp_chip_info_t info;
    esp_chip_info(&info);

    uint32_t flash_size = 0;
    uint32_t flash_mb = 0;
    if (esp_flash_get_size(NULL, &flash_size) == ESP_OK) {
        flash_mb = flash_size / (1024U * 1024U);
    }

    bool psram_ok = esp_psram_is_initialized();
    size_t psram_free = psram_ok ? heap_caps_get_free_size(MALLOC_CAP_SPIRAM) : 0;
    size_t sram_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

    char buf[384];
    snprintf(buf, sizeof(buf),
             "Target:          ESP32-P4 (%d cores)\n"
             "Silicon Rev:     v%d.%d\n"
             "Flash Size:      %" PRIu32 " MB\n"
             "PSRAM:           %s (%.2f MB free)\n"
             "Internal SRAM:   %.1f KB free\n"
             "Display:         %d x %d (MIPI-DSI)\n"
             "Touch:           GT911 5-Point (I2C)\n"
             "Wireless:        ESP32-C6 (not started)",
             info.cores,
             info.revision / 100, info.revision % 100,
             flash_mb,
             psram_ok ? "OK" : "OFF",
             (float)psram_free / (1024.0f * 1024.0f),
             (float)sram_free / 1024.0f,
             LCD7B_WIDTH, LCD7B_HEIGHT);
    lv_label_set_text(s_lbl_info, buf);
}

static void on_refresh_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        refresh_system_info();
    }
}

static void on_clear_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        clear_dots();
    }
}

static void on_touch_pad_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) {
        return;
    }

    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL || s_touch_pad == NULL) {
        return;
    }

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    lv_area_t pad_area;
    lv_obj_get_coords(s_touch_pad, &pad_area);

    int32_t lx = pt.x - pad_area.x1;
    int32_t ly = pt.y - pad_area.y1;
    int32_t pad_w = lv_area_get_width(&pad_area);
    int32_t pad_h = lv_area_get_height(&pad_area);

    if (lx < 0 || ly < 0 || lx >= pad_w || ly >= pad_h) {
        return;
    }

    if (s_lbl_touch != NULL) {
        char tbuf[48];
        snprintf(tbuf, sizeof(tbuf), "Touch: X=%3" PRId32 "  Y=%3" PRId32, lx, ly);
        lv_label_set_text(s_lbl_touch, tbuf);
    }

    lv_obj_t *dot = s_dots[s_dot_head];
    if (dot == NULL) {
        dot = lv_obj_create(s_touch_pad);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, TOUCH_DOT_SIZE, TOUCH_DOT_SIZE);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(dot, 0, LV_PART_MAIN);
        s_dots[s_dot_head] = dot;
    }

    lv_obj_set_pos(dot, lx - (TOUCH_DOT_SIZE / 2), ly - (TOUCH_DOT_SIZE / 2));
    s_dot_head = (s_dot_head + 1) % TOUCH_DOT_MAX;
}

static void board_setup_open(lv_obj_t *parent)
{
    lv_obj_set_layout(parent, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(parent, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(parent, 20, LV_PART_MAIN);
    lv_obj_set_style_pad_column(parent, 20, LV_PART_MAIN);

    /* Left card: System Info (460px) */
    lv_obj_t *info_card = lv_obj_create(parent);
    lv_obj_remove_flag(info_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(info_card, 460, 492);
    lv_obj_set_style_bg_color(info_card, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(info_card, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(info_card, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(info_card, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_all(info_card, 24, LV_PART_MAIN);

    lv_obj_t *lbl_info_hdr = lv_label_create(info_card);
    lv_label_set_text(lbl_info_hdr, LV_SYMBOL_SETTINGS "   HARDWARE DIAGNOSTICS");
    lv_obj_set_pos(lbl_info_hdr, 0, 0);
    lv_obj_set_style_text_color(lbl_info_hdr, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_info_hdr, &lv_font_montserrat_16, LV_PART_MAIN);

    lv_obj_t *info_box = lv_obj_create(info_card);
    lv_obj_remove_flag(info_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(info_box, 410, 310);
    lv_obj_set_pos(info_box, 0, 40);
    lv_obj_set_style_bg_color(info_box, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(info_box, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(info_box, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(info_box, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(info_box, 18, LV_PART_MAIN);

    s_lbl_info = lv_label_create(info_box);
    lv_obj_set_style_text_color(s_lbl_info, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_info, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_info, 12, LV_PART_MAIN);
    refresh_system_info();

    lv_obj_t *btn_refresh = lv_button_create(info_card);
    lv_obj_set_size(btn_refresh, 410, 50);
    lv_obj_align(btn_refresh, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_refresh, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_refresh, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_refresh, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(btn_refresh, 12, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_refresh, on_refresh_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_ref = lv_label_create(btn_refresh);
    lv_label_set_text(lbl_ref, LV_SYMBOL_REFRESH "   REFRESH STATS");
    lv_obj_set_style_text_color(lbl_ref, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_ref, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_center(lbl_ref);

    /* Right card: Interactive Touch Test Pad (500px) */
    lv_obj_t *touch_card = lv_obj_create(parent);
    lv_obj_remove_flag(touch_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(touch_card, 500, 492);
    lv_obj_set_style_bg_color(touch_card, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(touch_card, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(touch_card, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(touch_card, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_all(touch_card, 24, LV_PART_MAIN);

    lv_obj_t *lbl_pad_hdr = lv_label_create(touch_card);
    lv_label_set_text(lbl_pad_hdr, "TOUCH TEST PAD");
    lv_obj_set_pos(lbl_pad_hdr, 0, 0);
    lv_obj_set_style_text_color(lbl_pad_hdr, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_pad_hdr, &lv_font_montserrat_16, LV_PART_MAIN);

    s_lbl_touch = lv_label_create(touch_card);
    lv_label_set_text(s_lbl_touch, "Touch: X=---  Y=---");
    lv_obj_align(s_lbl_touch, LV_ALIGN_TOP_RIGHT, 0, 2);
    lv_obj_set_style_text_color(s_lbl_touch, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_touch, &lv_font_montserrat_14, LV_PART_MAIN);

    s_touch_pad = lv_obj_create(touch_card);
    lv_obj_remove_flag(s_touch_pad, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_touch_pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_touch_pad, 450, 340);
    lv_obj_set_pos(s_touch_pad, 0, 38);
    lv_obj_set_style_bg_color(s_touch_pad, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_touch_pad, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_touch_pad, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_touch_pad, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_touch_pad, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_touch_pad, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(s_touch_pad, on_touch_pad_event, LV_EVENT_ALL, NULL);

    lv_obj_t *lbl_hint = lv_label_create(s_touch_pad);
    lv_label_set_text(lbl_hint, "Drag anywhere inside this pad to test GT911 touch");
    lv_obj_set_style_text_color(lbl_hint, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_hint, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(lbl_hint);

    lv_obj_t *btn_clear = lv_button_create(touch_card);
    lv_obj_set_size(btn_clear, 450, 50);
    lv_obj_align(btn_clear, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_clear, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_clear, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_clear, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(btn_clear, 12, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_clear, on_clear_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_clr = lv_label_create(btn_clear);
    lv_label_set_text(lbl_clr, LV_SYMBOL_TRASH "   CLEAR PAD");
    lv_obj_set_style_text_color(lbl_clr, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_clr, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_center(lbl_clr);
}

static void board_setup_close(void)
{
    for (int i = 0; i < TOUCH_DOT_MAX; i++) {
        s_dots[i] = NULL;
    }
    s_dot_head = 0;
    s_lbl_info = NULL;
    s_lbl_touch = NULL;
    s_touch_pad = NULL;
}

static const app_desc_t s_desc = {
    .id = APP_ID_BOARD_SETUP,
    .title = "Board Setup",
    .subtitle = "Chip info, PSRAM, SD check & 5-point touch test",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_SETTINGS,
    .accent_hex = UI_ACCENT_SETUP,
    .on_open = board_setup_open,
    .on_close = board_setup_close,
};

const app_desc_t *app_board_setup_desc(void)
{
    return &s_desc;
}
