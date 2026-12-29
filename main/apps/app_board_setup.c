#include "app_registry.h"
#include "ui_theme.h"
#include "lcd7b.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"
#include "core/wifi_manager.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"

#define TOUCH_DOT_MAX  120
#define TOUCH_DOT_SIZE 10

static lv_timer_t *s_poll_timer = NULL;

/* Tab 1: Wi-Fi 6 & Web Studio */
static lv_obj_t *s_lbl_wifi_stat = NULL;
static lv_obj_t *s_ap_list = NULL;
static lv_obj_t *s_ta_ssid = NULL;
static lv_obj_t *s_ta_pass = NULL;
static lv_obj_t *s_kb = NULL;
static wifi_ap_item_t s_aps[WIFI_SCAN_MAX_APS];
static size_t s_ap_count = 0;

/* Tab 2: Hardware, SD & USB MIDI */
static lv_obj_t *s_lbl_sys_info = NULL;
static lv_obj_t *s_lbl_io_info = NULL;

/* Tab 3: Touch Test Pad */
static lv_obj_t *s_lbl_touch = NULL;
static lv_obj_t *s_touch_pad = NULL;
static lv_obj_t *s_dots[TOUCH_DOT_MAX];
static int s_dot_head = 0;

static void clear_dots(void)
{
    for (int i = 0; i < TOUCH_DOT_MAX; i++) {
        if (s_dots[i]) {
            lv_obj_delete(s_dots[i]);
            s_dots[i] = NULL;
        }
    }
    s_dot_head = 0;
    if (s_lbl_touch) lv_label_set_text(s_lbl_touch, "Touch: X=---  Y=---");
}

static void refresh_all_status(void)
{
    /* Wi-Fi 6 Status */
    if (s_lbl_wifi_stat) {
        wifi_mgr_status_t ws = { 0 };
        wifi_manager_get_status(&ws);
        const char *st_str = "IDLE";
        switch (ws.state) {
        case WIFI_STATE_INITIALIZING: st_str = "STARTING ESP32-C6..."; break;
        case WIFI_STATE_DISCONNECTED: st_str = "READY (NOT CONNECTED)"; break;
        case WIFI_STATE_CONNECTING:   st_str = "CONNECTING..."; break;
        case WIFI_STATE_CONNECTED:    st_str = "CONNECTED"; break;
        case WIFI_STATE_ERROR:        st_str = "C6 LINK ERROR"; break;
        default: break;
        }
        char buf[384];
        snprintf(buf, sizeof(buf),
                 "Status:       %s\n"
                 "SSID:         %s  (%d dBm)\n"
                 "IP Address:   %s\n"
                 "Web Uploader: %s%s\n"
                 "Synology NAS: %s\n"
                 "Sync Status:  %s",
                 st_str,
                 ws.ssid[0] ? ws.ssid : "--", (int)ws.rssi,
                 ws.ip_str[0] ? ws.ip_str : "--",
                 ws.ip_str[0] ? "http://" : "Connect Wi-Fi first",
                 ws.ip_str[0] ? ws.ip_str : "",
                 ws.synology_url,
                 ws.last_sync_msg[0] ? ws.last_sync_msg : "Idle");
        lv_label_set_text(s_lbl_wifi_stat, buf);
    }

    /* Hardware Info */
    if (s_lbl_sys_info) {
        esp_chip_info_t info;
        esp_chip_info(&info);
        uint32_t flash_sz = 0;
        esp_flash_get_size(NULL, &flash_sz);
        bool psram_ok = esp_psram_is_initialized();
        size_t psram_free = psram_ok ? heap_caps_get_free_size(MALLOC_CAP_SPIRAM) : 0;
        size_t sram_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

        char buf[320];
        snprintf(buf, sizeof(buf),
                 "Target:        ESP32-P4 (%d cores)\n"
                 "Silicon Rev:   v%d.%d\n"
                 "Flash:         %" PRIu32 " MB QIO\n"
                 "PSRAM:         %s (%.2f MB free)\n"
                 "Internal SRAM: %.1f KB free\n"
                 "Display:       %d x %d MIPI-DSI",
                 info.cores, info.revision / 100, info.revision % 100,
                 flash_sz / (1024U * 1024U),
                 psram_ok ? "OK" : "OFF",
                 (float)psram_free / (1024.0f * 1024.0f),
                 (float)sram_free / 1024.0f,
                 LCD7B_WIDTH, LCD7B_HEIGHT);
        lv_label_set_text(s_lbl_sys_info, buf);
    }

    /* SD Card & USB Host MIDI Info */
    if (s_lbl_io_info) {
        uint32_t sd_tot = 0, sd_free = 0;
        bool sd_ok = sd_storage_is_mounted();
        if (sd_ok) sd_storage_get_space_mb(&sd_tot, &sd_free);

        usb_midi_status_t ms = { 0 };
        usb_midi_get_status(&ms);

        char buf[384];
        snprintf(buf, sizeof(buf),
                 "microSD Card:  %s (%s)\n"
                 "SD Capacity:   %" PRIu32 " MB free / %" PRIu32 " MB\n"
                 "Folders:       /ko2/packs  |  /ko2/vj\n\n"
                 "USB Host MIDI: %s (%u dev)\n"
                 "Device:        %s\n"
                 "VID:PID:       %04X:%04X\n"
                 "Packets:       RX %" PRIu32 "  |  TX %" PRIu32 "\n"
                 "Last Msg:      Note %u (vel %u)  CC%u=%u",
                 sd_ok ? "MOUNTED" : "NOT FOUND",
                 sd_storage_mount_point(),
                 sd_free, sd_tot,
                 ms.connected ? "CONNECTED" : "WAITING (USB-A)",
                 (unsigned)ms.device_count,
                 ms.connected ? ms.product_name : "Plug EP-133 into USB-A",
                 ms.vid, ms.pid,
                 ms.rx_packets, ms.tx_packets,
                 ms.last_note, ms.last_velocity, ms.last_cc, ms.last_cc_val);
        lv_label_set_text(s_lbl_io_info, buf);
    }
}

static void on_ap_select(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && (size_t)idx < s_ap_count && s_ta_ssid) {
        lv_textarea_set_text(s_ta_ssid, s_aps[idx].ssid);
    }
}

static void on_wifi_scan(lv_event_t *e)
{
    (void)e;
    if (!s_ap_list) return;
    lv_obj_clean(s_ap_list);

    s_ap_count = 0;
    if (wifi_manager_scan(s_aps, WIFI_SCAN_MAX_APS, &s_ap_count) != ESP_OK || s_ap_count == 0) {
        lv_obj_t *lbl = lv_label_create(s_ap_list);
        lv_label_set_text(lbl, "No networks found (wait for ESP32-C6 ready)");
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
        return;
    }

    for (size_t i = 0; i < s_ap_count; i++) {
        lv_obj_t *btn = lv_button_create(s_ap_list);
        lv_obj_set_size(btn, 404, 36);
        lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(btn, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_border_width(btn, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(btn, 8, LV_PART_MAIN);
        lv_obj_add_event_cb(btn, on_ap_select, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *lbl = lv_label_create(btn);
        char b[64];
        snprintf(b, sizeof(b), "%s   (%d dBm)", s_aps[i].ssid, (int)s_aps[i].rssi);
        lv_label_set_text(lbl, b);
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 8, 0);
    }
}

static void on_wifi_connect(lv_event_t *e)
{
    (void)e;
    if (!s_ta_ssid || !s_ta_pass) return;
    const char *ssid = lv_textarea_get_text(s_ta_ssid);
    const char *pass = lv_textarea_get_text(s_ta_pass);
    if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    if (ssid && ssid[0]) {
        wifi_manager_connect(ssid, pass, true);
        refresh_all_status();
    }
}

static void on_sync_synology(lv_event_t *e)
{
    (void)e;
    wifi_manager_sync_synology_packs();
    refresh_all_status();
}

static void on_ta_focus(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *ta = lv_event_get_target(e);
    if (!s_kb) return;
    if (code == LV_EVENT_FOCUSED || code == LV_EVENT_CLICKED) {
        lv_keyboard_set_textarea(s_kb, ta);
        lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_kb_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
        lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_remount_sd(lv_event_t *e)
{
    (void)e;
    sd_storage_remount();
    refresh_all_status();
}

static void on_test_midi_note(lv_event_t *e)
{
    (void)e;
    usb_midi_send_note_on(0, 36, 120);
    usb_midi_send_note_off(0, 36);
    refresh_all_status();
}

static void on_clear_touch(lv_event_t *e)
{
    (void)e;
    clear_dots();
}

static void on_touch_pad_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev || !s_touch_pad) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    lv_area_t area;
    lv_obj_get_coords(s_touch_pad, &area);
    int32_t lx = pt.x - area.x1;
    int32_t ly = pt.y - area.y1;
    if (lx < 0 || ly < 0 || lx >= lv_area_get_width(&area) || ly >= lv_area_get_height(&area)) return;

    if (s_lbl_touch) {
        char tb[48];
        snprintf(tb, sizeof(tb), "Touch: X=%3" PRId32 "  Y=%3" PRId32, lx, ly);
        lv_label_set_text(s_lbl_touch, tb);
    }

    lv_obj_t *dot = s_dots[s_dot_head];
    if (!dot) {
        dot = lv_obj_create(s_touch_pad);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, TOUCH_DOT_SIZE, TOUCH_DOT_SIZE);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
        lv_obj_set_style_border_width(dot, 0, LV_PART_MAIN);
        s_dots[s_dot_head] = dot;
    }
    lv_obj_set_pos(dot, lx - TOUCH_DOT_SIZE / 2, ly - TOUCH_DOT_SIZE / 2);
    s_dot_head = (s_dot_head + 1) % TOUCH_DOT_MAX;
}

static void poll_timer_cb(lv_timer_t *t)
{
    (void)t;
    refresh_all_status();
}

static lv_obj_t *mk_btn(lv_obj_t *p, const char *txt, int w, int h, uint32_t border, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(p);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    lv_obj_set_style_border_width(b, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(b, 10, LV_PART_MAIN);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(border), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_center(l);
    return b;
}

static void board_setup_open(lv_obj_t *parent)
{
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    lv_obj_t *tv = lv_tabview_create(parent);
    lv_tabview_set_tab_bar_size(tv, 46);
    lv_obj_set_pos(tv, 0, 0);
    lv_obj_set_size(tv, UI_SCREEN_WIDTH, UI_CONTENT_HEIGHT);
    lv_obj_set_style_bg_color(tv, lv_color_hex(UI_COL_BG), LV_PART_MAIN);

    lv_obj_t *tbar = lv_tabview_get_tab_bar(tv);
    lv_obj_set_style_bg_color(tbar, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_text_color(tbar, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);

    lv_obj_t *tab_wifi = lv_tabview_add_tab(tv, LV_SYMBOL_WIFI "  WI-FI 6 & UPLOAD");
    lv_obj_t *tab_hw   = lv_tabview_add_tab(tv, LV_SYMBOL_SD_CARD "  SYSTEM, SD & MIDI");
    lv_obj_t *tab_tch  = lv_tabview_add_tab(tv, LV_SYMBOL_EDIT "  TOUCH TEST");

    /* ===== TAB 1: WI-FI 6 ===== */
    lv_obj_set_style_pad_all(tab_wifi, 14, LV_PART_MAIN);
    lv_obj_remove_flag(tab_wifi, LV_OBJ_FLAG_SCROLLABLE);

    /* Left card: status + credentials */
    lv_obj_t *w_left = lv_obj_create(tab_wifi);
    lv_obj_remove_flag(w_left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(w_left, 0, 0);
    lv_obj_set_size(w_left, 530, 460);
    lv_obj_set_style_bg_color(w_left, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(w_left, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(w_left, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(w_left, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_all(w_left, 16, LV_PART_MAIN);

    s_lbl_wifi_stat = lv_label_create(w_left);
    lv_obj_set_pos(s_lbl_wifi_stat, 0, 0);
    lv_obj_set_style_text_color(s_lbl_wifi_stat, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_wifi_stat, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_wifi_stat, 8, LV_PART_MAIN);

    s_ta_ssid = lv_textarea_create(w_left);
    lv_textarea_set_one_line(s_ta_ssid, true);
    lv_textarea_set_placeholder_text(s_ta_ssid, "Wi-Fi SSID (or tap from scan list)");
    lv_obj_set_pos(s_ta_ssid, 0, 186);
    lv_obj_set_size(s_ta_ssid, 494, 44);
    lv_obj_add_event_cb(s_ta_ssid, on_ta_focus, LV_EVENT_ALL, NULL);

    s_ta_pass = lv_textarea_create(w_left);
    lv_textarea_set_one_line(s_ta_pass, true);
    lv_textarea_set_password_mode(s_ta_pass, true);
    lv_textarea_set_placeholder_text(s_ta_pass, "Wi-Fi Password");
    lv_obj_set_pos(s_ta_pass, 0, 240);
    lv_obj_set_size(s_ta_pass, 494, 44);
    lv_obj_add_event_cb(s_ta_pass, on_ta_focus, LV_EVENT_ALL, NULL);

    lv_obj_t *b_conn = mk_btn(w_left, LV_SYMBOL_WIFI "  CONNECT & SAVE", 240, 48, UI_ACCENT_SETUP, on_wifi_connect);
    lv_obj_set_pos(b_conn, 0, 302);
    lv_obj_t *b_sync = mk_btn(w_left, LV_SYMBOL_DOWNLOAD "  SYNC SYNOLOGY", 240, 48, UI_ACCENT_FUZZY, on_sync_synology);
    lv_obj_set_pos(b_sync, 254, 302);

    lv_obj_t *hint = lv_label_create(w_left);
    lv_label_set_text(hint, "Tip: Once connected, open http://<ESP-IP>/ on PC/phone\nto upload .ppak songs and .mjpeg VJ clips directly to SD!");
    lv_obj_set_pos(hint, 0, 372);
    lv_obj_set_style_text_color(hint, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Right card: AP Scanner */
    lv_obj_t *w_right = lv_obj_create(tab_wifi);
    lv_obj_remove_flag(w_right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(w_right, 544, 0);
    lv_obj_set_size(w_right, 452, 460);
    lv_obj_set_style_bg_color(w_right, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(w_right, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(w_right, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(w_right, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_all(w_right, 16, LV_PART_MAIN);

    lv_obj_t *b_scan = mk_btn(w_right, LV_SYMBOL_REFRESH "  SCAN WI-FI 6 NETWORKS", 418, 44, UI_ACCENT_FUZZY, on_wifi_scan);
    lv_obj_set_pos(b_scan, 0, 0);

    s_ap_list = lv_obj_create(w_right);
    lv_obj_set_pos(s_ap_list, 0, 56);
    lv_obj_set_size(s_ap_list, 418, 370);
    lv_obj_set_style_bg_opa(s_ap_list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_ap_list, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ap_list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ap_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ap_list, 6, LV_PART_MAIN);

    /* Floating on-screen keyboard */
    s_kb = lv_keyboard_create(parent);
    lv_obj_set_size(s_kb, UI_SCREEN_WIDTH, 220);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb, on_kb_event, LV_EVENT_ALL, NULL);

    /* ===== TAB 2: HARDWARE, SD & USB MIDI ===== */
    lv_obj_set_style_pad_all(tab_hw, 16, LV_PART_MAIN);
    lv_obj_remove_flag(tab_hw, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hw_l = lv_obj_create(tab_hw);
    lv_obj_remove_flag(hw_l, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(hw_l, 0, 0);
    lv_obj_set_size(hw_l, 460, 456);
    lv_obj_set_style_bg_color(hw_l, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(hw_l, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(hw_l, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(hw_l, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_all(hw_l, 20, LV_PART_MAIN);

    s_lbl_sys_info = lv_label_create(hw_l);
    lv_obj_set_style_text_color(s_lbl_sys_info, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sys_info, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_sys_info, 12, LV_PART_MAIN);

    lv_obj_t *hw_r = lv_obj_create(tab_hw);
    lv_obj_remove_flag(hw_r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(hw_r, 478, 0);
    lv_obj_set_size(hw_r, 514, 456);
    lv_obj_set_style_bg_color(hw_r, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(hw_r, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(hw_r, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(hw_r, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_all(hw_r, 20, LV_PART_MAIN);

    s_lbl_io_info = lv_label_create(hw_r);
    lv_obj_set_style_text_color(s_lbl_io_info, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_io_info, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_io_info, 8, LV_PART_MAIN);

    lv_obj_t *b_sd = mk_btn(hw_r, LV_SYMBOL_SD_CARD " REMOUNT SD", 224, 48, UI_ACCENT_PHOTO, on_remount_sd);
    lv_obj_align(b_sd, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_t *b_mn = mk_btn(hw_r, LV_SYMBOL_AUDIO " TEST MIDI NOTE", 224, 48, UI_ACCENT_VJ, on_test_midi_note);
    lv_obj_align(b_mn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    /* ===== TAB 3: TOUCH TEST PAD ===== */
    lv_obj_set_style_pad_all(tab_tch, 16, LV_PART_MAIN);
    lv_obj_remove_flag(tab_tch, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_touch = lv_label_create(tab_tch);
    lv_label_set_text(s_lbl_touch, "Touch: X=---  Y=---");
    lv_obj_set_pos(s_lbl_touch, 0, 4);
    lv_obj_set_style_text_color(s_lbl_touch, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_touch, &lv_font_montserrat_16, LV_PART_MAIN);

    lv_obj_t *b_clr = mk_btn(tab_tch, LV_SYMBOL_TRASH "  CLEAR PAD", 180, 38, UI_ACCENT_FUZZY, on_clear_touch);
    lv_obj_align(b_clr, LV_ALIGN_TOP_RIGHT, 0, -4);

    s_touch_pad = lv_obj_create(tab_tch);
    lv_obj_remove_flag(s_touch_pad, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_touch_pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_touch_pad, 0, 46);
    lv_obj_set_size(s_touch_pad, 990, 408);
    lv_obj_set_style_bg_color(s_touch_pad, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_touch_pad, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_touch_pad, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_touch_pad, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_touch_pad, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(s_touch_pad, on_touch_pad_event, LV_EVENT_ALL, NULL);

    refresh_all_status();
    s_poll_timer = lv_timer_create(poll_timer_cb, 1000, NULL);
}

static void board_setup_close(void)
{
    if (s_poll_timer) {
        lv_timer_delete(s_poll_timer);
        s_poll_timer = NULL;
    }
    for (int i = 0; i < TOUCH_DOT_MAX; i++) s_dots[i] = NULL;
    s_dot_head = 0;
    s_lbl_wifi_stat = s_ap_list = s_ta_ssid = s_ta_pass = s_kb = NULL;
    s_lbl_sys_info = s_lbl_io_info = s_lbl_touch = s_touch_pad = NULL;
}

static const app_desc_t s_desc = {
    .id = APP_ID_BOARD_SETUP,
    .title = "Wi-Fi & Setup",
    .subtitle = "Wi-Fi 6, LAN SD uploader, USB MIDI & touch test",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_WIFI,
    .accent_hex = UI_ACCENT_SETUP,
    .on_open = board_setup_open,
    .on_close = board_setup_close,
};

const app_desc_t *app_board_setup_desc(void)
{
    return &s_desc;
}
