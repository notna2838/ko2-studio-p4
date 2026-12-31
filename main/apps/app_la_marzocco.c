#include "app_registry.h"
#include "ui_theme.h"
#include "core/wifi_manager.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cJSON.h"
#include "driver/jpeg_decode.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

/* Embedded 320x240 editorial espresso workflow step JPEGs */
extern const uint8_t lm_step1_jpg_start[] asm("_binary_lm_step1_jpg_start");
extern const uint8_t lm_step1_jpg_end[]   asm("_binary_lm_step1_jpg_end");
extern const uint8_t lm_step2_jpg_start[] asm("_binary_lm_step2_jpg_start");
extern const uint8_t lm_step2_jpg_end[]   asm("_binary_lm_step2_jpg_end");
extern const uint8_t lm_step3_jpg_start[] asm("_binary_lm_step3_jpg_start");
extern const uint8_t lm_step3_jpg_end[]   asm("_binary_lm_step3_jpg_end");
extern const uint8_t lm_step4_jpg_start[] asm("_binary_lm_step4_jpg_start");
extern const uint8_t lm_step4_jpg_end[]   asm("_binary_lm_step4_jpg_end");
extern const uint8_t lm_step5_jpg_start[] asm("_binary_lm_step5_jpg_start");
extern const uint8_t lm_step5_jpg_end[]   asm("_binary_lm_step5_jpg_end");
extern const uint8_t lm_step6_jpg_start[] asm("_binary_lm_step6_jpg_start");
extern const uint8_t lm_step6_jpg_end[]   asm("_binary_lm_step6_jpg_end");

#define LM_GUIDE_W      320
#define LM_GUIDE_H      240
#define LM_GUIDE_STEPS  6

static const char *TAG = "app_lm";

/* Luxury Florentine Espresso Atelier Palette */
#define LM_BG           0x0D0B0A
#define LM_CARD         0x181412
#define LM_CARD_ALT     0x231D1A
#define LM_BORDER       0x362C26
#define LM_GOLD         0xD4A359
#define LM_ROSSO        0xC83228
#define LM_EMERALD      0x2ECC71
#define LM_STEAM_COL    0x5EC8E5
#define LM_IVORY        0xF5EFE6
#define LM_MUTED        0x9C8E82

#define LM_PRESET_COUNT 6
#define NVS_NS_LM_DATA  "ko2_lm_p"

typedef enum {
    LM_TAB_STATUS = 0,
    LM_TAB_PRESETS,
    LM_TAB_SCHEDULE,
    LM_TAB_GUIDE,
    LM_TAB_HUE,
    LM_TAB_SETUP,
    LM_TAB_COUNT
} lm_tab_t;

typedef struct {
    char name[28];
    float coffee_target_c;     /* 85.0 .. 98.0 */
    uint8_t steam_level;       /* 0=OFF, 1..3 */
    uint8_t prebrew_mode;      /* 0=OFF, 1=PRE-BREW, 2=PRE-INFUSION */
    float prebrew_on_s;        /* 0.0 .. 10.0 */
    float prebrew_off_s;       /* 0.0 .. 10.0 */
    uint8_t smart_standby_min; /* 0=OFF, 15..120 */
} lm_preset_t;

typedef struct {
    bool enabled;
    uint16_t wake_min;         /* minutes since midnight, e.g. 420 = 07:00 */
    uint16_t sleep_min;        /* e.g. 840 = 14:00 */
    uint8_t days_mask;         /* bit 0=Mon .. bit 6=Sun */
    uint8_t smart_standby_min;
} lm_schedule_t;

typedef struct {
    bool live_connected;
    bool bridge_reachable;
    bool ws_connected;
    bool temp_is_estimated;
    char model[32];
    char serial_number[32];
    char boiler_status[24];
    bool power_on;
    bool brewing;
    bool water_ok;
    float coffee_temp_c;
    float coffee_target_c;
    bool steam_on;
    float steam_temp_c;
    uint8_t steam_level;       /* 1..3 */
    uint8_t prebrew_mode;      /* 0=OFF, 1=PRE-BREW, 2=PRE-INF */
    float prebrew_on_s;
    float prebrew_off_s;
    uint8_t smart_standby_min;
    uint32_t total_coffees;
    uint32_t total_flushes;
    float shot_timer_s;
    char last_error[128];
    char status_msg[128];
} lm_state_t;

typedef struct {
    int last_poll_http;
    uint32_t last_poll_dur_ms;
    int last_write_http;
    char last_write_cmd[24];
    char last_write_err[96];
    uint32_t poll_ok_cnt;
    uint32_t poll_fail_cnt;
    char bridge_ver[16];
    char pylm_ver[24];
    char diag_report[512];
} lm_diag_t;

typedef enum {
    LM_CMD_POLL = 0,
    LM_CMD_POWER,
    LM_CMD_STEAM,
    LM_CMD_SETTINGS,
    LM_CMD_SCHEDULE,
    LM_CMD_BACKFLUSH,
    LM_CMD_DIAG,
    LM_CMD_RECONNECT,
} lm_cmd_type_t;

typedef struct {
    lm_cmd_type_t type;
    bool bval;
    uint8_t uval;
    lm_preset_t preset;
    lm_schedule_t sched;
} lm_cmd_t;

static const char *PREBREW_NAMES[3] = { "OFF", "PRE-BREW", "PRE-INF" };
static const char *DAY_SHORT[7] = { "M", "T", "W", "T", "F", "S", "S" };
static const char *DAY_FULL[7]  = { "MON", "TUE", "WED", "THU", "FRI", "SAT", "SUN" };

static SemaphoreHandle_t s_mux = NULL;
static bool s_styles_ready = false;
static lv_style_t s_st_card;
static lv_style_t s_st_btn;

static lm_cfg_t s_cfg;
static lm_hue_cfg_t s_hue;
static lm_state_t s_st;
static lm_diag_t s_diag;
static lm_preset_t s_presets[LM_PRESET_COUNT];
static lm_schedule_t s_sched;
static bool s_data_loaded = false;
static int s_active_preset = 1;
static int s_edit_preset = 1;

static volatile bool s_net_busy = false;
static volatile bool s_hue_busy = false;
static uint32_t s_state_gen = 0;
static uint32_t s_prev_gen = 0xFFFFFFFFU;
static uint32_t s_last_poll_ms = 0;
static uint32_t s_write_holdoff_until_ms = 0;

/* Fast 25 FPS interpolated auto-shot timer + manual barista stopwatch */
static bool s_sw_running = false;
static uint32_t s_sw_start_ms = 0;
static float s_sw_elapsed_s = 0.0f;
static bool s_auto_brew_active = false;
static uint32_t s_auto_brew_start_ms = 0;
static float s_last_shot_final_s = 0.0f;
static uint32_t s_last_shot_hold_until_ms = 0;
static uint32_t s_bf_arm_ms = 0;

/* Philips Hue thermal ramp runtime state */
typedef struct {
    uint8_t id;
    char name[28];
} hue_light_item_t;
#define HUE_MAX_LIGHTS 8
static hue_light_item_t s_hue_lights[HUE_MAX_LIGHTS];
static size_t s_hue_light_cnt = 0;
static char s_hue_msg[96] = "Enter Hue Bridge IP, press Bridge Link button, then tap PAIR";
static float s_hue_last_prog = -1.0f;
static bool s_hue_last_on = false;
static uint32_t s_hue_last_push_ms = 0;
static uint32_t s_heat_start_ms = 0;

/* Workflow Guide runtime state */
static int s_guide_step = 0;
static uint16_t *s_guide_fb = NULL;
static lv_obj_t *s_guide_canvas = NULL;
static lv_obj_t *s_guide_title = NULL;
static lv_obj_t *s_guide_badge = NULL;
static lv_obj_t *s_guide_body = NULL;
static lv_obj_t *s_guide_btns[LM_GUIDE_STEPS];

/* Hue pane handles */
static lv_obj_t *s_btn_hue_en = NULL;
static lv_obj_t *s_ta_hue_ip = NULL;
static lv_obj_t *s_lbl_hue_status = NULL;
static lv_obj_t *s_btn_hue_curves[3];
static lv_obj_t *s_lbl_hue_bri = NULL;
static lv_obj_t *s_btn_hue_stby = NULL;
static lv_obj_t *s_lbl_hue_light = NULL;
static lv_obj_t *s_btn_hue_lights[HUE_MAX_LIGHTS];
static lv_obj_t *s_kb_hue = NULL;

/* Setup extra toggle */
static lv_obj_t *s_btn_guide_en = NULL;
static lv_obj_t *s_lbl_scan_hint = NULL;

/* LVGL UI handles */
static lm_tab_t s_tab = LM_TAB_STATUS;
static lv_obj_t *s_pane_host = NULL;
static lv_obj_t *s_btn_tabs[LM_TAB_COUNT];
static lv_obj_t *s_dot_state = NULL;
static lv_obj_t *s_lbl_state_pill = NULL;
static lv_obj_t *s_lbl_model = NULL;
static lv_timer_t *s_timer = NULL;

/* Status pane handles */
static lv_obj_t *s_arc_coffee = NULL;
static lv_obj_t *s_lbl_temp_big = NULL;
static lv_obj_t *s_lbl_temp_tgt = NULL;
static lv_obj_t *s_lbl_boiler_st = NULL;
static lv_obj_t *s_btn_power = NULL;
static lv_obj_t *s_btn_steam_cyc = NULL;
static lv_obj_t *s_lbl_shot_s = NULL;
static lv_obj_t *s_bar_shot = NULL;
static lv_obj_t *s_lbl_shot_zone = NULL;
static lv_obj_t *s_btn_sw = NULL;
static lv_obj_t *s_lbl_water = NULL;
static lv_obj_t *s_card_water = NULL;
static lv_obj_t *s_lbl_prebrew = NULL;
static lv_obj_t *s_lbl_sched_mini = NULL;
static lv_obj_t *s_lbl_shots_tot = NULL;
static lv_obj_t *s_btn_qpreset[4];
static lv_obj_t *s_lbl_steam_temp = NULL;
static lv_obj_t *s_steam_segs[3];
static lv_obj_t *s_lbl_clock_big = NULL;
static lv_obj_t *s_lbl_sched_detail = NULL;
static lv_obj_t *s_day_dots[7];
static lv_obj_t *s_btn_sched_tog = NULL;
static lv_obj_t *s_btn_backflush = NULL;
static lv_obj_t *s_lbl_footer = NULL;

/* Presets pane handles */
static lv_obj_t *s_preset_btns[LM_PRESET_COUNT];
static lv_obj_t *s_preset_lbls[LM_PRESET_COUNT];
static lv_obj_t *s_ta_pname = NULL;
static lv_obj_t *s_lbl_p_temp = NULL;
static lv_obj_t *s_lbl_p_steam = NULL;
static lv_obj_t *s_lbl_p_pbmode = NULL;
static lv_obj_t *s_lbl_p_pbon = NULL;
static lv_obj_t *s_lbl_p_pboff = NULL;
static lv_obj_t *s_lbl_p_stby = NULL;
static lv_obj_t *s_lbl_p_msg = NULL;
static lv_obj_t *s_kb_preset = NULL;

/* Schedule pane handles */
static lv_obj_t *s_btn_sc_en = NULL;
static lv_obj_t *s_btn_sc_days[7];
static lv_obj_t *s_lbl_sc_wake = NULL;
static lv_obj_t *s_lbl_sc_sleep = NULL;
static lv_obj_t *s_lbl_sc_stby = NULL;
static lv_obj_t *s_lbl_sc_msg = NULL;

/* Setup pane handles */
static lv_obj_t *s_btn_modes[3];
static lv_obj_t *s_ta_url = NULL;
static lv_obj_t *s_ta_tok = NULL;
static lv_obj_t *s_ta_pfx = NULL;
static lv_obj_t *s_lbl_set_msg = NULL;
static lv_obj_t *s_lbl_diag_box = NULL;
static lv_obj_t *s_kb_setup = NULL;

static void switch_tab(lm_tab_t t);
static void dispatch_cmd(const lm_cmd_t *cmd);

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

static void ensure_mux(void)
{
    if (!s_mux) s_mux = xSemaphoreCreateMutex();
}

static void init_styles(void)
{
    if (s_styles_ready) return;

    lv_style_init(&s_st_card);
    lv_style_set_bg_color(&s_st_card, lv_color_hex(LM_CARD));
    lv_style_set_bg_opa(&s_st_card, LV_OPA_COVER);
    lv_style_set_border_color(&s_st_card, lv_color_hex(LM_BORDER));
    lv_style_set_border_width(&s_st_card, 1);
    lv_style_set_radius(&s_st_card, 14);
    lv_style_set_pad_all(&s_st_card, 12);

    lv_style_init(&s_st_btn);
    lv_style_set_bg_color(&s_st_btn, lv_color_hex(LM_CARD_ALT));
    lv_style_set_bg_opa(&s_st_btn, LV_OPA_COVER);
    lv_style_set_border_color(&s_st_btn, lv_color_hex(LM_BORDER));
    lv_style_set_border_width(&s_st_btn, 1);
    lv_style_set_radius(&s_st_btn, 9);
    lv_style_set_pad_all(&s_st_btn, 4);
    lv_style_set_shadow_width(&s_st_btn, 0);

    s_styles_ready = true;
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
                          uint32_t bg, uint32_t border, uint32_t fg,
                          const lv_font_t *font, lv_event_cb_t cb, void *udata)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_add_style(b, &s_st_btn, LV_PART_MAIN);
    lv_obj_set_size(b, w, h);
    if (bg != LM_CARD_ALT) lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    if (border != LM_BORDER) lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, udata);

    if (txt) {
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_color(l, lv_color_hex(fg), LV_PART_MAIN);
        lv_obj_set_style_text_font(l, font ? font : &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(l);
    }
    return b;
}

static void clear_pane_ptrs(void)
{
    s_arc_coffee = s_lbl_temp_big = s_lbl_temp_tgt = s_lbl_boiler_st = NULL;
    s_btn_power = s_btn_steam_cyc = s_lbl_shot_s = s_bar_shot = s_lbl_shot_zone = s_btn_sw = NULL;
    s_lbl_water = s_card_water = s_lbl_prebrew = s_lbl_sched_mini = s_lbl_shots_tot = NULL;
    s_lbl_steam_temp = s_lbl_clock_big = s_lbl_sched_detail = s_btn_sched_tog = s_btn_backflush = s_lbl_footer = NULL;
    memset(s_btn_qpreset, 0, sizeof(s_btn_qpreset));
    memset(s_steam_segs, 0, sizeof(s_steam_segs));
    memset(s_day_dots, 0, sizeof(s_day_dots));
    memset(s_preset_btns, 0, sizeof(s_preset_btns));
    memset(s_preset_lbls, 0, sizeof(s_preset_lbls));
    s_ta_pname = s_lbl_p_temp = s_lbl_p_steam = s_lbl_p_pbmode = NULL;
    s_lbl_p_pbon = s_lbl_p_pboff = s_lbl_p_stby = s_lbl_p_msg = s_kb_preset = NULL;
    s_btn_sc_en = s_lbl_sc_wake = s_lbl_sc_sleep = s_lbl_sc_stby = s_lbl_sc_msg = NULL;
    memset(s_btn_sc_days, 0, sizeof(s_btn_sc_days));
    memset(s_btn_modes, 0, sizeof(s_btn_modes));
    s_ta_url = s_ta_tok = s_ta_pfx = s_lbl_set_msg = s_lbl_diag_box = s_kb_setup = s_btn_guide_en = s_lbl_scan_hint = NULL;
    s_guide_canvas = s_guide_title = s_guide_badge = s_guide_body = NULL;
    memset(s_guide_btns, 0, sizeof(s_guide_btns));
    s_btn_hue_en = s_ta_hue_ip = s_lbl_hue_status = s_lbl_hue_bri = s_btn_hue_stby = s_lbl_hue_light = s_kb_hue = NULL;
    memset(s_btn_hue_curves, 0, sizeof(s_btn_hue_curves));
    memset(s_btn_hue_lights, 0, sizeof(s_btn_hue_lights));
}

static void fmt_hm(uint16_t mins, char *out, size_t len)
{
    mins %= 1440U;
    snprintf(out, len, "%02u:%02u", (unsigned)(mins / 60U), (unsigned)(mins % 60U));
}

static void fmt_days_summary(uint8_t mask, char *out, size_t len)
{
    if (mask == 0x7F) { snprintf(out, len, "Daily"); return; }
    if (mask == 0x1F) { snprintf(out, len, "Mon-Fri"); return; }
    if (mask == 0x60) { snprintf(out, len, "Sat-Sun"); return; }
    if (mask == 0x00) { snprintf(out, len, "No days"); return; }
    out[0] = '\0';
    for (int d = 0; d < 7; d++) {
        if (mask & (1U << d)) {
            if (out[0]) strncat(out, " ", len - strlen(out) - 1);
            strncat(out, DAY_FULL[d], len - strlen(out) - 1);
        }
    }
}

/* -------------------- NVS Presets & Schedule Persistence -------------------- */

static void load_presets_and_schedule(void)
{
    if (s_data_loaded) return;

    static const lm_preset_t DEFS[LM_PRESET_COUNT] = {
        { "Light Nordic",   94.5f, 2, 2, 4.0f, 5.0f, 45 },
        { "House Espresso", 93.5f, 2, 1, 2.5f, 3.0f, 30 },
        { "Dark Italian",   91.5f, 3, 0, 0.0f, 0.0f, 30 },
        { "Decaf / Night",  92.0f, 0, 1, 2.0f, 2.5f, 15 },
        { "Single Origin",  94.0f, 2, 1, 3.0f, 4.0f, 30 },
        { "Custom Profile", 93.0f, 2, 1, 2.0f, 3.0f, 30 },
    };
    memcpy(s_presets, DEFS, sizeof(s_presets));

    s_sched.enabled = true;
    s_sched.wake_min = 7 * 60;      /* 07:00 */
    s_sched.sleep_min = 14 * 60;    /* 14:00 */
    s_sched.days_mask = 0x1F;       /* Mon-Fri */
    s_sched.smart_standby_min = 30;

    nvs_handle_t h;
    if (nvs_open(NVS_NS_LM_DATA, NVS_READONLY, &h) == ESP_OK) {
        for (int i = 0; i < LM_PRESET_COUNT; i++) {
            char key[8];
            snprintf(key, sizeof(key), "p%d", i);
            size_t sz = sizeof(lm_preset_t);
            nvs_get_blob(h, key, &s_presets[i], &sz);
        }
        size_t ssz = sizeof(lm_schedule_t);
        nvs_get_blob(h, "sched", &s_sched, &ssz);
        nvs_close(h);
    }

    /* Seed initial realistic state */
    memset(&s_st, 0, sizeof(s_st));
    snprintf(s_st.model, sizeof(s_st.model), "LINEA MICRA");
    s_st.power_on = true;
    s_st.water_ok = true;
    s_st.coffee_target_c = s_presets[s_active_preset].coffee_target_c;
    s_st.coffee_temp_c = s_st.coffee_target_c;
    s_st.steam_on = (s_presets[s_active_preset].steam_level > 0);
    s_st.steam_level = s_st.steam_on ? s_presets[s_active_preset].steam_level : 2;
    s_st.steam_temp_c = 126.0f;
    s_st.prebrew_mode = s_presets[s_active_preset].prebrew_mode;
    s_st.prebrew_on_s = s_presets[s_active_preset].prebrew_on_s;
    s_st.prebrew_off_s = s_presets[s_active_preset].prebrew_off_s;
    s_st.smart_standby_min = s_sched.smart_standby_min;
    s_st.total_coffees = 1428;
    s_st.total_flushes = 96;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Ready — configure NAS Bridge or Home Assistant in SETUP");
    s_data_loaded = true;
}

static void sync_presets_meta_to_web(void)
{
    lm_preset_meta_t meta[LM_PRESET_COUNT];
    for (int i = 0; i < LM_PRESET_COUNT; i++) {
        snprintf(meta[i].name, sizeof(meta[i].name), "%s", s_presets[i].name);
        meta[i].coffee_target_c = s_presets[i].coffee_target_c;
        meta[i].steam_level = s_presets[i].steam_level;
    }
    wifi_manager_set_lm_presets_meta(meta, LM_PRESET_COUNT);
}

static void save_preset_nvs(int idx)
{
    if (idx < 0 || idx >= LM_PRESET_COUNT) return;
    nvs_handle_t h;
    if (nvs_open(NVS_NS_LM_DATA, NVS_READWRITE, &h) == ESP_OK) {
        char key[8];
        snprintf(key, sizeof(key), "p%d", idx);
        nvs_set_blob(h, key, &s_presets[idx], sizeof(lm_preset_t));
        nvs_commit(h);
        nvs_close(h);
    }
}

static void save_schedule_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_LM_DATA, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "sched", &s_sched, sizeof(lm_schedule_t));
        nvs_commit(h);
        nvs_close(h);
    }
}

/* -------------------- HTTP Integration (Synology NAS Bridge + Home Assistant) -------------------- */

static char *lm_http_req(const char *method, const char *url, const char *bearer_tok,
                         const char *body, int *out_code, size_t max_resp)
{
    if (out_code) *out_code = -1;
    bool is_https = (strncasecmp(url, "https://", 8) == 0);
    esp_http_client_method_t m = HTTP_METHOD_GET;
    if (strcmp(method, "POST") == 0) m = HTTP_METHOD_POST;
    else if (strcmp(method, "PUT") == 0) m = HTTP_METHOD_PUT;
    esp_http_client_config_t cfg = {
        .url = url,
        .method = m,
        .timeout_ms = 5000,
        .buffer_size = 4096,
        .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return NULL;

    if (bearer_tok && bearer_tok[0]) {
        char auth[224];
        snprintf(auth, sizeof(auth), "Bearer %s", bearer_tok);
        esp_http_client_set_header(cli, "Authorization", auth);
    }
    if (body) esp_http_client_set_header(cli, "Content-Type", "application/json");
    esp_http_client_set_header(cli, "Accept", "application/json");

    char *resp = NULL;
    int blen = body ? (int)strlen(body) : 0;
    if (esp_http_client_open(cli, blen) == ESP_OK) {
        if (blen > 0) esp_http_client_write(cli, body, blen);
        esp_http_client_fetch_headers(cli);
        int code = esp_http_client_get_status_code(cli);
        if (out_code) *out_code = code;
        if (max_resp > 0) {
            resp = (char *)heap_caps_malloc(max_resp + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!resp) resp = malloc(max_resp + 1);
            if (resp) {
                size_t got = 0;
                int r;
                while (got < max_resp && (r = esp_http_client_read(cli, resp + got, (int)((max_resp - got > 2048) ? 2048 : (max_resp - got)))) > 0) {
                    got += (size_t)r;
                }
                resp[got] = '\0';
            }
        }
        esp_http_client_close(cli);
    }
    esp_http_client_cleanup(cli);
    return resp;
}

static void format_diag_report_locked(const lm_cfg_t *cfg)
{
    const char *mstr = (cfg->mode == 0) ? "NAS Bridge (:8144)" : (cfg->mode == 1 ? "Home Assistant (:8123)" : "Local Demo");
    snprintf(s_diag.diag_report, sizeof(s_diag.diag_report),
             "MODE: %s  |  URL: %s\n"
             "POLL: HTTP %d (%ums)  OK:%u  FAIL:%u  |  BRIDGE: %s  WS: %s\n"
             "CLOUD: %s  |  MODEL: %s  S/N: %s\n"
             "STATE: pwr=%s  boiler=%s  temp=%.1fC%s  target=%.1fC  steam=%s(L%u)\n"
             "LAST WRITE: %s -> HTTP %d %s\n"
             "DIAG: %s",
             mstr, cfg->url,
             s_diag.last_poll_http, (unsigned)s_diag.last_poll_dur_ms,
             (unsigned)s_diag.poll_ok_cnt, (unsigned)s_diag.poll_fail_cnt,
             s_diag.bridge_ver[0] ? s_diag.bridge_ver : (s_st.bridge_reachable ? "v1(UPDATE!)" : "n/a"),
             s_st.ws_connected ? "LIVE" : "OFF",
             s_st.live_connected ? "CONNECTED" : "DISCONNECTED",
             s_st.model, s_st.serial_number[0] ? s_st.serial_number : "--",
             s_st.power_on ? "ON" : "STBY",
             s_st.boiler_status[0] ? s_st.boiler_status : "--",
             s_st.coffee_temp_c, s_st.temp_is_estimated ? "(est)" : "",
             s_st.coffee_target_c,
             s_st.steam_on ? "ON" : "OFF", (unsigned)s_st.steam_level,
             s_diag.last_write_cmd[0] ? s_diag.last_write_cmd : "none",
             s_diag.last_write_http,
             s_diag.last_write_err[0] ? s_diag.last_write_err : "OK",
             s_st.last_error[0] ? s_st.last_error : (s_st.live_connected ? "Healthy — phone app can stay connected" : "Waiting for sync"));
}

static bool extract_json_error(const char *json_str, char *out, size_t out_len)
{
    if (!json_str || !out || out_len == 0) return false;
    out[0] = '\0';
    cJSON *j = cJSON_Parse(json_str);
    if (!j) return false;
    cJSON *e = cJSON_GetObjectItem(j, "error");
    bool found = false;
    if (cJSON_IsString(e) && e->valuestring && e->valuestring[0]) {
        snprintf(out, out_len, "%s", e->valuestring);
        found = true;
    }
    cJSON_Delete(j);
    return found;
}

static void parse_nas_bridge_obj_locked(cJSON *j, const lm_cfg_t *cfg)
{
    cJSON *v;
    s_st.bridge_reachable = true;

    cJSON *conn = cJSON_GetObjectItem(j, "connected");
    bool is_conn = cJSON_IsBool(conn) ? cJSON_IsTrue(conn) : false;

    if ((v = cJSON_GetObjectItem(j, "ws_connected")) && cJSON_IsBool(v)) s_st.ws_connected = cJSON_IsTrue(v);
    else s_st.ws_connected = false;

    if ((v = cJSON_GetObjectItem(j, "error")) && cJSON_IsString(v) && v->valuestring[0]) {
        snprintf(s_st.last_error, sizeof(s_st.last_error), "%s", v->valuestring);
    } else if (!is_conn) {
        snprintf(s_st.last_error, sizeof(s_st.last_error),
                 "Bridge reachable but Cloud NOT connected! Rebuild lm-nas-bridge v2 & check LM_EMAIL/LM_PASSWORD");
    } else {
        s_st.last_error[0] = '\0';
    }

    if (!is_conn) {
        /* NEVER overwrite local target/settings with dummy 24.0C fallback when cloud is disconnected! */
        s_st.live_connected = false;
        snprintf(s_st.boiler_status, sizeof(s_st.boiler_status), "NoCloud");
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "BRIDGE NO CLOUD: %.96s", s_st.last_error);
        format_diag_report_locked(cfg);
        s_state_gen++;
        return;
    }

    s_st.live_connected = true;
    if ((v = cJSON_GetObjectItem(j, "model")) && cJSON_IsString(v)) snprintf(s_st.model, sizeof(s_st.model), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(j, "serial_number")) && cJSON_IsString(v)) snprintf(s_st.serial_number, sizeof(s_st.serial_number), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(j, "boiler_status")) && cJSON_IsString(v)) snprintf(s_st.boiler_status, sizeof(s_st.boiler_status), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(j, "temp_is_estimated")) && cJSON_IsBool(v)) s_st.temp_is_estimated = cJSON_IsTrue(v);
    else s_st.temp_is_estimated = false;

    if ((v = cJSON_GetObjectItem(j, "power")) && cJSON_IsBool(v)) s_st.power_on = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "brewing")) && cJSON_IsBool(v)) s_st.brewing = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "water_ok")) && cJSON_IsBool(v)) s_st.water_ok = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "coffee_temp_c")) && cJSON_IsNumber(v)) s_st.coffee_temp_c = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "coffee_target_c")) && cJSON_IsNumber(v)) s_st.coffee_target_c = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "steam_on")) && cJSON_IsBool(v)) s_st.steam_on = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "steam_temp_c")) && cJSON_IsNumber(v)) s_st.steam_temp_c = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "steam_level")) && cJSON_IsNumber(v) && v->valueint >= 1 && v->valueint <= 3) s_st.steam_level = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "prebrew_mode")) && cJSON_IsString(v)) {
        if (strcasecmp(v->valuestring, "preinfusion") == 0) s_st.prebrew_mode = 2;
        else if (strcasecmp(v->valuestring, "prebrew") == 0) s_st.prebrew_mode = 1;
        else s_st.prebrew_mode = 0;
    }
    if ((v = cJSON_GetObjectItem(j, "prebrew_on_s")) && cJSON_IsNumber(v)) s_st.prebrew_on_s = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "prebrew_off_s")) && cJSON_IsNumber(v)) s_st.prebrew_off_s = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "smart_standby_min")) && cJSON_IsNumber(v)) s_st.smart_standby_min = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "total_coffees")) && cJSON_IsNumber(v)) s_st.total_coffees = (uint32_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "total_flushes")) && cJSON_IsNumber(v)) s_st.total_flushes = (uint32_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "shot_timer_s")) && cJSON_IsNumber(v)) s_st.shot_timer_s = (float)v->valuedouble;

    cJSON *sc = cJSON_GetObjectItem(j, "schedule");
    if (cJSON_IsObject(sc)) {
        if ((v = cJSON_GetObjectItem(sc, "enabled")) && cJSON_IsBool(v)) s_sched.enabled = cJSON_IsTrue(v);
        if ((v = cJSON_GetObjectItem(sc, "wake_min")) && cJSON_IsNumber(v)) s_sched.wake_min = (uint16_t)v->valueint;
        if ((v = cJSON_GetObjectItem(sc, "sleep_min")) && cJSON_IsNumber(v)) s_sched.sleep_min = (uint16_t)v->valueint;
        if ((v = cJSON_GetObjectItem(sc, "days_mask")) && cJSON_IsNumber(v)) s_sched.days_mask = (uint8_t)v->valueint;
        if ((v = cJSON_GetObjectItem(sc, "smart_standby_min")) && cJSON_IsNumber(v)) s_sched.smart_standby_min = (uint8_t)v->valueint;
    }
    snprintf(s_st.status_msg, sizeof(s_st.status_msg),
             s_st.ws_connected ? "Live sync via NAS Bridge (WebSocket)" : "Live sync via NAS Bridge (Cloud REST)");
    format_diag_report_locked(cfg);
    s_state_gen++;
}

static void parse_nas_bridge_status(const char *json_str, const lm_cfg_t *cfg)
{
    cJSON *j = cJSON_Parse(json_str);
    if (!j) return;

    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    parse_nas_bridge_obj_locked(j, cfg);
    xSemaphoreGive(s_mux);
    cJSON_Delete(j);
}

static bool ha_state_valid_str(const char *s)
{
    if (!s || !s[0]) return false;
    if (strcasecmp(s, "unknown") == 0 || strcasecmp(s, "unavailable") == 0 || strcasecmp(s, "none") == 0) return false;
    return true;
}

static bool ha_parse_temp_c(const char *val_str, const char *unit_str, float *out_c)
{
    if (!ha_state_valid_str(val_str)) return false;
    char *endp = NULL;
    float v = strtof(val_str, &endp);
    if (endp == val_str || !isfinite(v)) return false;
    if (unit_str && (strstr(unit_str, "F") != NULL)) {
        v = (v - 32.0f) * (5.0f / 9.0f);
    }
    if (v < 5.0f || v > 160.0f) return false;
    *out_c = v;
    return true;
}

static bool ha_get_state_ext(const lm_cfg_t *cfg, const char *entity_id, char *out_val, size_t out_len,
                             char *out_unit, size_t unit_len, int *out_http)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/api/states/%s", cfg->url, entity_id);
    int code = 0;
    char *resp = lm_http_req("GET", url, cfg->token, NULL, &code, 2048);
    if (out_http) *out_http = code;
    if (out_unit && unit_len) out_unit[0] = '\0';
    bool ok = false;
    if (resp && code == 200) {
        cJSON *j = cJSON_Parse(resp);
        if (j) {
            cJSON *st = cJSON_GetObjectItem(j, "state");
            if (cJSON_IsString(st) && ha_state_valid_str(st->valuestring)) {
                snprintf(out_val, out_len, "%s", st->valuestring);
                ok = true;
            }
            if (out_unit && unit_len) {
                cJSON *attrs = cJSON_GetObjectItem(j, "attributes");
                cJSON *uom = attrs ? cJSON_GetObjectItem(attrs, "unit_of_measurement") : NULL;
                if (cJSON_IsString(uom)) snprintf(out_unit, unit_len, "%s", uom->valuestring);
            }
            cJSON_Delete(j);
        }
    }
    free(resp);
    return ok;
}

static bool ha_get_water_heater(const lm_cfg_t *cfg, const char *entity_id, float *out_cur_c, float *out_tgt_c)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/api/states/%s", cfg->url, entity_id);
    int code = 0;
    char *resp = lm_http_req("GET", url, cfg->token, NULL, &code, 2048);
    bool ok = false;
    if (resp && code == 200) {
        cJSON *j = cJSON_Parse(resp);
        cJSON *attrs = j ? cJSON_GetObjectItem(j, "attributes") : NULL;
        if (cJSON_IsObject(attrs)) {
            cJSON *uom = cJSON_GetObjectItem(attrs, "unit_of_measurement");
            bool is_f = (cJSON_IsString(uom) && strstr(uom->valuestring, "F") != NULL);
            cJSON *ct = cJSON_GetObjectItem(attrs, "current_temperature");
            cJSON *tt = cJSON_GetObjectItem(attrs, "temperature");
            if (cJSON_IsNumber(ct) && ct->valuedouble > 5.0) {
                float v = (float)ct->valuedouble;
                if (is_f) v = (v - 32.0f) * (5.0f / 9.0f);
                if (out_cur_c) *out_cur_c = v;
                ok = true;
            }
            if (cJSON_IsNumber(tt) && tt->valuedouble > 50.0) {
                float v = (float)tt->valuedouble;
                if (is_f) v = (v - 32.0f) * (5.0f / 9.0f);
                if (out_tgt_c) *out_tgt_c = v;
                ok = true;
            }
        }
        cJSON_Delete(j);
    }
    free(resp);
    return ok;
}

static int ha_call_service(const lm_cfg_t *cfg, const char *domain, const char *service, const char *json_body)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/api/services/%s/%s", cfg->url, domain, service);
    int code = 0;
    char *resp = lm_http_req("POST", url, cfg->token, json_body, &code, 512);
    free(resp);
    return code;
}

static void poll_home_assistant(const lm_cfg_t *cfg)
{
    char eid[96], val[48], unit[16];
    int http_code = 0;
    bool any_ok = false;
    bool got_cur_temp = false;
    uint32_t t0 = now_ms();

    lm_state_t ns;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    ns = s_st;
    xSemaphoreGive(s_mux);

    snprintf(eid, sizeof(eid), "switch.%s", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), NULL, 0, &http_code)) {
        ns.power_on = (strcasecmp(val, "on") == 0);
        any_ok = true;
    }

    snprintf(eid, sizeof(eid), "switch.%s_steam_boiler", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), NULL, 0, NULL)) {
        ns.steam_on = (strcasecmp(val, "on") == 0);
        any_ok = true;
    }

    float tmp_f = 0.0f;
    snprintf(eid, sizeof(eid), "number.%s_coffee_target_temperature", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), unit, sizeof(unit), NULL) && ha_parse_temp_c(val, unit, &tmp_f)) {
        ns.coffee_target_c = tmp_f;
        any_ok = true;
    }

    snprintf(eid, sizeof(eid), "sensor.%s_current_coffee_temperature", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), unit, sizeof(unit), NULL) && ha_parse_temp_c(val, unit, &tmp_f)) {
        ns.coffee_temp_c = tmp_f;
        ns.temp_is_estimated = false;
        got_cur_temp = true;
        any_ok = true;
    }

    if (!got_cur_temp) {
        snprintf(eid, sizeof(eid), "water_heater.%s_coffee_boiler", cfg->ha_prefix);
        float wh_cur = ns.coffee_temp_c, wh_tgt = ns.coffee_target_c;
        if (ha_get_water_heater(cfg, eid, &wh_cur, &wh_tgt)) {
            ns.coffee_temp_c = wh_cur;
            ns.coffee_target_c = wh_tgt;
            ns.temp_is_estimated = false;
            got_cur_temp = true;
            any_ok = true;
        }
    }

    snprintf(eid, sizeof(eid), "sensor.%s_current_steam_temperature", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), unit, sizeof(unit), NULL) && ha_parse_temp_c(val, unit, &tmp_f)) {
        ns.steam_temp_c = tmp_f;
        any_ok = true;
    }

    snprintf(eid, sizeof(eid), "binary_sensor.%s_water_tank_empty", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), NULL, 0, NULL)) {
        ns.water_ok = (strcasecmp(val, "on") != 0);
        any_ok = true;
    }

    snprintf(eid, sizeof(eid), "binary_sensor.%s_brewing_active", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), NULL, 0, NULL)) {
        ns.brewing = (strcasecmp(val, "on") == 0);
        any_ok = true;
    }

    snprintf(eid, sizeof(eid), "sensor.%s_total_coffees_made", cfg->ha_prefix);
    if (ha_get_state_ext(cfg, eid, val, sizeof(val), NULL, 0, NULL)) {
        ns.total_coffees = (uint32_t)strtoul(val, NULL, 10);
        any_ok = true;
    }

    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_diag.last_poll_http = http_code;
    s_diag.last_poll_dur_ms = now_ms() - t0;
    if (any_ok) {
        s_st = ns;
        s_st.live_connected = true;
        s_st.bridge_reachable = true;
        s_st.last_error[0] = '\0';
        s_diag.poll_ok_cnt++;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Live sync via Home Assistant (%s)", cfg->ha_prefix);
    } else {
        s_st.live_connected = false;
        s_st.bridge_reachable = (http_code > 0);
        s_diag.poll_fail_cnt++;
        snprintf(s_st.last_error, sizeof(s_st.last_error),
                 "HA HTTP %d for switch.%.48s (check URL, token & prefix)", http_code, cfg->ha_prefix);
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "%s", s_st.last_error);
    }
    format_diag_report_locked(cfg);
    s_state_gen++;
    xSemaphoreGive(s_mux);
}

static void lm_worker_task(void *arg)
{
    lm_cmd_t *cmd = (lm_cmd_t *)arg;
    lm_cfg_t cfg;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    cfg = s_cfg;
    xSemaphoreGive(s_mux);

    if (cfg.mode == 2 || !wifi_manager_is_connected()) {
        /* Local demo / offline mode: apply immediately to local state */
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_st.live_connected = false;
        if (cmd->type == LM_CMD_POWER) s_st.power_on = cmd->bval;
        else if (cmd->type == LM_CMD_STEAM) { s_st.steam_on = cmd->bval; if (cmd->uval >= 1 && cmd->uval <= 3) s_st.steam_level = cmd->uval; }
        else if (cmd->type == LM_CMD_SETTINGS) {
            s_st.coffee_target_c = cmd->preset.coffee_target_c;
            s_st.steam_on = (cmd->preset.steam_level > 0);
            if (s_st.steam_on) s_st.steam_level = cmd->preset.steam_level;
            s_st.prebrew_mode = cmd->preset.prebrew_mode;
            s_st.prebrew_on_s = cmd->preset.prebrew_on_s;
            s_st.prebrew_off_s = cmd->preset.prebrew_off_s;
            s_st.smart_standby_min = cmd->preset.smart_standby_min;
        } else if (cmd->type == LM_CMD_SCHEDULE) {
            s_sched = cmd->sched;
            s_st.smart_standby_min = s_sched.smart_standby_min;
        } else if (cmd->type == LM_CMD_BACKFLUSH) {
            s_st.total_flushes++;
        }
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 (cfg.mode == 2) ? "Local Demo Mode — switch to NAS Bridge or HA in SETUP"
                                 : "Wi-Fi offline — running local preview");
        s_state_gen++;
        xSemaphoreGive(s_mux);
        goto done;
    }

    if (cfg.mode == 0) {
        /* Mode 0: Synology NAS La Marzocco Bridge (JSON REST + Diagnostics) */
        char url[240];
        int code = 0;
        uint32_t t0 = now_ms();
        if (cmd->type == LM_CMD_POLL || cmd->type == LM_CMD_DIAG) {
            snprintf(url, sizeof(url), "%s/api/status%s", cfg.url, (cmd->type == LM_CMD_DIAG) ? "?force=1" : "");
            char *resp = lm_http_req("GET", url, cfg.token, NULL, &code, 4096);
            uint32_t dur = now_ms() - t0;
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_diag.last_poll_http = code;
            s_diag.last_poll_dur_ms = dur;
            if (resp && code == 200) s_diag.poll_ok_cnt++;
            else s_diag.poll_fail_cnt++;
            xSemaphoreGive(s_mux);

            if (resp && code == 200) {
                parse_nas_bridge_status(resp, &cfg);
            } else {
                xSemaphoreTake(s_mux, portMAX_DELAY);
                s_st.live_connected = false;
                s_st.bridge_reachable = (code > 0);
                snprintf(s_st.last_error, sizeof(s_st.last_error), "NAS Bridge HTTP %d (%.80s)", code, cfg.url);
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "%s", s_st.last_error);
                format_diag_report_locked(&cfg);
                s_state_gen++;
                xSemaphoreGive(s_mux);
            }
            free(resp);

            /* Also fetch /api/debug on explicit diagnostics run to read bridge + pylamarzocco versions */
            if (cmd->type == LM_CMD_DIAG) {
                snprintf(url, sizeof(url), "%s/api/debug", cfg.url);
                int dcode = 0;
                char *dresp = lm_http_req("GET", url, cfg.token, NULL, &dcode, 4096);
                xSemaphoreTake(s_mux, portMAX_DELAY);
                if (dresp && dcode == 200) {
                    cJSON *dj = cJSON_Parse(dresp);
                    if (dj) {
                        cJSON *bv = cJSON_GetObjectItem(dj, "bridge_version");
                        cJSON *pv = cJSON_GetObjectItem(dj, "pylamarzocco_version");
                        cJSON *le = cJSON_GetObjectItem(dj, "last_error");
                        if (cJSON_IsString(bv)) snprintf(s_diag.bridge_ver, sizeof(s_diag.bridge_ver), "v%s", bv->valuestring);
                        if (cJSON_IsString(pv)) snprintf(s_diag.pylm_ver, sizeof(s_diag.pylm_ver), "%s", pv->valuestring);
                        if (cJSON_IsString(le) && le->valuestring[0]) snprintf(s_st.last_error, sizeof(s_st.last_error), "%s", le->valuestring);
                        cJSON_Delete(dj);
                    }
                } else if (dcode == 404) {
                    snprintf(s_diag.bridge_ver, sizeof(s_diag.bridge_ver), "v1(OLD!)");
                    snprintf(s_st.last_error, sizeof(s_st.last_error),
                             "NAS runs OLD bridge v1 (/api/debug 404)! Update server.py & run: docker compose up -d --build");
                }
                format_diag_report_locked(&cfg);
                s_state_gen++;
                xSemaphoreGive(s_mux);
                free(dresp);
            }
        } else if (cmd->type == LM_CMD_RECONNECT) {
            snprintf(url, sizeof(url), "%s/api/reconnect", cfg.url);
            char *r = lm_http_req("POST", url, cfg.token, "{}", &code, 2048);
            char errb[96] = { 0 };
            extract_json_error(r, errb, sizeof(errb));
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "RECONNECT");
            s_diag.last_write_http = code;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s",
                     errb[0] ? errb : (code == 200 ? "OK" : (code == 404 ? "Old bridge v1 (rebuild!)" : "Failed")));
            if (code == 200 && r) {
                cJSON *rj = cJSON_Parse(r);
                cJSON *stj = rj ? cJSON_GetObjectItem(rj, "status") : NULL;
                if (cJSON_IsObject(stj)) parse_nas_bridge_obj_locked(stj, &cfg);
                if (rj) cJSON_Delete(rj);
            } else {
                snprintf(s_st.last_error, sizeof(s_st.last_error), "Reconnect HTTP %d: %.80s", code, s_diag.last_write_err);
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "%s", s_st.last_error);
                format_diag_report_locked(&cfg);
                s_state_gen++;
            }
            xSemaphoreGive(s_mux);
            free(r);
        } else if (cmd->type == LM_CMD_POWER) {
            char body[48], errb[96] = { 0 };
            snprintf(url, sizeof(url), "%s/api/power", cfg.url);
            snprintf(body, sizeof(body), "{\"on\":%s}", cmd->bval ? "true" : "false");
            char *r = lm_http_req("POST", url, cfg.token, body, &code, 1024);
            extract_json_error(r, errb, sizeof(errb));
            free(r);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "POWER");
            s_diag.last_write_http = code;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", errb[0] ? errb : (code == 200 ? "OK" : "Error"));
            if (code == 200) {
                s_st.power_on = cmd->bval;
                s_write_holdoff_until_ms = now_ms() + 6000U;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Power command sent to La Marzocco!");
            } else {
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Power failed (HTTP %d): %.72s", code, s_diag.last_write_err);
            }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_STEAM) {
            char body[64], errb[96] = { 0 };
            snprintf(url, sizeof(url), "%s/api/steam", cfg.url);
            snprintf(body, sizeof(body), "{\"on\":%s,\"level\":%u}", cmd->bval ? "true" : "false", (unsigned)(cmd->uval ? cmd->uval : 2));
            char *r = lm_http_req("POST", url, cfg.token, body, &code, 1024);
            extract_json_error(r, errb, sizeof(errb));
            free(r);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "STEAM");
            s_diag.last_write_http = code;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", errb[0] ? errb : (code == 200 ? "OK" : "Error"));
            if (code == 200) {
                s_st.steam_on = cmd->bval;
                if (cmd->uval >= 1 && cmd->uval <= 3) s_st.steam_level = cmd->uval;
                s_write_holdoff_until_ms = now_ms() + 6000U;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Steam boiler updated!");
            } else {
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Steam failed (HTTP %d): %.72s", code, s_diag.last_write_err);
            }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_SETTINGS) {
            char body[256], errb[96] = { 0 };
            const char *pbm = (cmd->preset.prebrew_mode == 2) ? "preinfusion" : (cmd->preset.prebrew_mode == 1 ? "prebrew" : "off");
            snprintf(url, sizeof(url), "%s/api/settings", cfg.url);
            snprintf(body, sizeof(body),
                     "{\"coffee_target_c\":%.1f,\"steam_on\":%s,\"steam_level\":%u,"
                     "\"prebrew_mode\":\"%s\",\"prebrew_on_s\":%.1f,\"prebrew_off_s\":%.1f,\"smart_standby_min\":%u}",
                     cmd->preset.coffee_target_c, (cmd->preset.steam_level > 0) ? "true" : "false",
                     (unsigned)(cmd->preset.steam_level ? cmd->preset.steam_level : 1),
                     pbm, cmd->preset.prebrew_on_s, cmd->preset.prebrew_off_s, (unsigned)cmd->preset.smart_standby_min);
            char *r = lm_http_req("POST", url, cfg.token, body, &code, 1024);
            extract_json_error(r, errb, sizeof(errb));
            free(r);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "SETTINGS");
            s_diag.last_write_http = code;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", errb[0] ? errb : (code == 200 ? "OK" : "Error"));
            if (code == 200) {
                s_st.coffee_target_c = cmd->preset.coffee_target_c;
                s_st.steam_on = (cmd->preset.steam_level > 0);
                if (s_st.steam_on) s_st.steam_level = cmd->preset.steam_level;
                s_st.prebrew_mode = cmd->preset.prebrew_mode;
                s_st.prebrew_on_s = cmd->preset.prebrew_on_s;
                s_st.prebrew_off_s = cmd->preset.prebrew_off_s;
                s_st.smart_standby_min = cmd->preset.smart_standby_min;
                s_write_holdoff_until_ms = now_ms() + 6000U;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Applied settings to La Marzocco!");
            } else {
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Settings failed (HTTP %d): %.68s", code, s_diag.last_write_err);
            }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_SCHEDULE) {
            char body[160], ws[8], ss[8], errb[96] = { 0 };
            fmt_hm(cmd->sched.wake_min, ws, sizeof(ws));
            fmt_hm(cmd->sched.sleep_min, ss, sizeof(ss));
            snprintf(url, sizeof(url), "%s/api/schedule", cfg.url);
            snprintf(body, sizeof(body),
                     "{\"enabled\":%s,\"wake_time\":\"%s\",\"sleep_time\":\"%s\",\"wake_min\":%u,\"sleep_min\":%u,\"days_mask\":%u,\"smart_standby_min\":%u}",
                     cmd->sched.enabled ? "true" : "false", ws, ss,
                     (unsigned)cmd->sched.wake_min, (unsigned)cmd->sched.sleep_min,
                     (unsigned)cmd->sched.days_mask, (unsigned)cmd->sched.smart_standby_min);
            char *r = lm_http_req("POST", url, cfg.token, body, &code, 1024);
            extract_json_error(r, errb, sizeof(errb));
            free(r);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "SCHEDULE");
            s_diag.last_write_http = code;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", errb[0] ? errb : (code == 200 ? "OK" : "Error"));
            if (code == 200) {
                s_write_holdoff_until_ms = now_ms() + 6000U;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Schedule pushed to La Marzocco!");
            } else {
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Schedule failed (HTTP %d): %.68s", code, s_diag.last_write_err);
            }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_BACKFLUSH) {
            char errb[96] = { 0 };
            snprintf(url, sizeof(url), "%s/api/backflush", cfg.url);
            char *r = lm_http_req("POST", url, cfg.token, "{}", &code, 512);
            extract_json_error(r, errb, sizeof(errb));
            free(r);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "BACKFLUSH");
            s_diag.last_write_http = code;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", errb[0] ? errb : (code == 200 ? "OK" : "Error"));
            if (code == 200) {
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Backflush cycle started on machine!");
            } else {
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Backflush failed (HTTP %d)", code);
            }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        }
    } else if (cfg.mode == 1) {
        /* Mode 1: Direct Home Assistant REST API */
        int hc = 0;
        if (cmd->type == LM_CMD_POLL || cmd->type == LM_CMD_DIAG || cmd->type == LM_CMD_RECONNECT) {
            poll_home_assistant(&cfg);
        } else if (cmd->type == LM_CMD_POWER) {
            char body[120];
            snprintf(body, sizeof(body), "{\"entity_id\":\"switch.%s\"}", cfg.ha_prefix);
            hc = ha_call_service(&cfg, "switch", cmd->bval ? "turn_on" : "turn_off", body);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "HA POWER");
            s_diag.last_write_http = hc;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", (hc >= 200 && hc < 300) ? "OK" : "Entity/Token err");
            if (hc >= 200 && hc < 300) { s_st.power_on = cmd->bval; s_write_holdoff_until_ms = now_ms() + 6000U; }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_STEAM) {
            char body[140];
            snprintf(body, sizeof(body), "{\"entity_id\":\"switch.%s_steam_boiler\"}", cfg.ha_prefix);
            hc = ha_call_service(&cfg, "switch", cmd->bval ? "turn_on" : "turn_off", body);
            if (cmd->bval && cmd->uval >= 1 && cmd->uval <= 3) {
                snprintf(body, sizeof(body), "{\"entity_id\":\"select.%s_steam_level\",\"option\":\"%u\"}", cfg.ha_prefix, (unsigned)cmd->uval);
                ha_call_service(&cfg, "select", "select_option", body);
            }
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "HA STEAM");
            s_diag.last_write_http = hc;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", (hc >= 200 && hc < 300) ? "OK" : "Entity/Token err");
            if (hc >= 200 && hc < 300) { s_st.steam_on = cmd->bval; if (cmd->uval >= 1 && cmd->uval <= 3) s_st.steam_level = cmd->uval; s_write_holdoff_until_ms = now_ms() + 6000U; }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_SETTINGS) {
            char body[160];
            snprintf(body, sizeof(body), "{\"entity_id\":\"number.%s_coffee_target_temperature\",\"value\":%.1f}",
                     cfg.ha_prefix, cmd->preset.coffee_target_c);
            hc = ha_call_service(&cfg, "number", "set_value", body);
            snprintf(body, sizeof(body), "{\"entity_id\":\"switch.%s_steam_boiler\"}", cfg.ha_prefix);
            ha_call_service(&cfg, "switch", (cmd->preset.steam_level > 0) ? "turn_on" : "turn_off", body);
            if (cmd->preset.steam_level > 0) {
                snprintf(body, sizeof(body), "{\"entity_id\":\"select.%s_steam_level\",\"option\":\"%u\"}",
                         cfg.ha_prefix, (unsigned)cmd->preset.steam_level);
                ha_call_service(&cfg, "select", "select_option", body);
            }
            snprintf(body, sizeof(body), "{\"entity_id\":\"number.%s_prebrew_on_time\",\"value\":%.1f}",
                     cfg.ha_prefix, cmd->preset.prebrew_on_s);
            ha_call_service(&cfg, "number", "set_value", body);
            snprintf(body, sizeof(body), "{\"entity_id\":\"number.%s_prebrew_off_time\",\"value\":%.1f}",
                     cfg.ha_prefix, cmd->preset.prebrew_off_s);
            ha_call_service(&cfg, "number", "set_value", body);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "HA SETTINGS");
            s_diag.last_write_http = hc;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", (hc >= 200 && hc < 300) ? "OK" : "Entity/Token err");
            if (hc >= 200 && hc < 300) {
                s_st.coffee_target_c = cmd->preset.coffee_target_c;
                s_write_holdoff_until_ms = now_ms() + 6000U;
            }
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_SCHEDULE) {
            char body[140];
            snprintf(body, sizeof(body), "{\"entity_id\":\"switch.%s_auto_on_off\"}", cfg.ha_prefix);
            hc = ha_call_service(&cfg, "switch", cmd->sched.enabled ? "turn_on" : "turn_off", body);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "HA SCHED");
            s_diag.last_write_http = hc;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", (hc >= 200 && hc < 300) ? "OK" : "Entity/Token err");
            if (hc >= 200 && hc < 300) s_write_holdoff_until_ms = now_ms() + 6000U;
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        } else if (cmd->type == LM_CMD_BACKFLUSH) {
            char body[140];
            snprintf(body, sizeof(body), "{\"entity_id\":\"button.%s_start_backflush\"}", cfg.ha_prefix);
            hc = ha_call_service(&cfg, "button", "press", body);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_diag.last_write_cmd, sizeof(s_diag.last_write_cmd), "HA FLUSH");
            s_diag.last_write_http = hc;
            snprintf(s_diag.last_write_err, sizeof(s_diag.last_write_err), "%s", (hc >= 200 && hc < 300) ? "OK" : "Entity/Token err");
            format_diag_report_locked(&cfg);
            s_state_gen++;
            xSemaphoreGive(s_mux);
        }
    }

done:
    free(cmd);
    s_net_busy = false;
    vTaskDelete(NULL);
}

static void dispatch_cmd(const lm_cmd_t *cmd)
{
    if (!cmd || s_net_busy) return;
    lm_cmd_t *copy = calloc(1, sizeof(lm_cmd_t));
    if (!copy) return;
    *copy = *cmd;
    s_net_busy = true;
    if (xTaskCreate(lm_worker_task, "lm_net", 8192, copy, 4, NULL) != pdTRUE) {
        free(copy);
        s_net_busy = false;
    }
}

/* -------------------- Callbacks -------------------- */

static void on_tab_click(lv_event_t *e) { switch_tab((lm_tab_t)(intptr_t)lv_event_get_user_data(e)); }

static void on_power_toggle(lv_event_t *e)
{
    (void)e;
    lm_cmd_t c = { .type = LM_CMD_POWER, .bval = !s_st.power_on };
    dispatch_cmd(&c);
}

static void on_steam_cycle(lv_event_t *e)
{
    (void)e;
    bool next_on = true;
    uint8_t next_lvl = 1;
    if (!s_st.steam_on) { next_on = true; next_lvl = 1; }
    else if (s_st.steam_level < 3) { next_on = true; next_lvl = (uint8_t)(s_st.steam_level + 1); }
    else { next_on = false; next_lvl = 1; }
    lm_cmd_t c = { .type = LM_CMD_STEAM, .bval = next_on, .uval = next_lvl };
    dispatch_cmd(&c);
}

static void on_temp_nudge(lv_event_t *e)
{
    int tenths = (int)(intptr_t)lv_event_get_user_data(e);
    float nt = roundf((s_st.coffee_target_c + (float)tenths * 0.1f) * 2.0f) / 2.0f;
    if (nt < 85.0f) nt = 85.0f;
    if (nt > 98.0f) nt = 98.0f;

    lm_cmd_t c = { .type = LM_CMD_SETTINGS };
    c.preset.coffee_target_c = nt;
    c.preset.steam_level = s_st.steam_on ? s_st.steam_level : 0;
    c.preset.prebrew_mode = s_st.prebrew_mode;
    c.preset.prebrew_on_s = s_st.prebrew_on_s;
    c.preset.prebrew_off_s = s_st.prebrew_off_s;
    c.preset.smart_standby_min = s_st.smart_standby_min;
    dispatch_cmd(&c);
}

static void on_quick_preset(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= LM_PRESET_COUNT) return;
    s_active_preset = idx;
    lm_cmd_t c = { .type = LM_CMD_SETTINGS, .preset = s_presets[idx] };
    dispatch_cmd(&c);
}

static void on_sw_toggle(lv_event_t *e)
{
    (void)e;
    if (s_sw_running) {
        s_sw_running = false;
    } else {
        s_sw_start_ms = now_ms() - (uint32_t)(s_sw_elapsed_s * 1000.0f);
        s_sw_running = true;
    }
}

static void on_sw_reset(lv_event_t *e)
{
    (void)e;
    s_sw_running = false;
    s_sw_elapsed_s = 0.0f;
}

static void on_sched_quick_toggle(lv_event_t *e)
{
    (void)e;
    s_sched.enabled = !s_sched.enabled;
    save_schedule_nvs();
    lm_cmd_t c = { .type = LM_CMD_SCHEDULE, .sched = s_sched };
    dispatch_cmd(&c);
}

static void on_backflush_click(lv_event_t *e)
{
    (void)e;
    uint32_t now = now_ms();
    if (s_bf_arm_ms > 0 && (now - s_bf_arm_ms) < 4000U) {
        s_bf_arm_ms = 0;
        lm_cmd_t c = { .type = LM_CMD_BACKFLUSH };
        dispatch_cmd(&c);
    } else {
        s_bf_arm_ms = now;
        if (s_btn_backflush) {
            lv_label_set_text(lv_obj_get_child(s_btn_backflush, 0), "TAP AGAIN!");
            lv_obj_set_style_bg_color(s_btn_backflush, lv_color_hex(LM_ROSSO), LV_PART_MAIN);
        }
    }
}

static void on_sync_now(lv_event_t *e)
{
    (void)e;
    lm_cmd_t c = { .type = LM_CMD_POLL };
    dispatch_cmd(&c);
}

/* Preset Editor callbacks */
static void refresh_preset_editor(void)
{
    const lm_preset_t *p = &s_presets[s_edit_preset];
    for (int i = 0; i < LM_PRESET_COUNT; i++) {
        if (!s_preset_btns[i] || !s_preset_lbls[i]) continue;
        char b[72];
        snprintf(b, sizeof(b), "%s\n%.1f°C  |  STM:%s  |  %s",
                 s_presets[i].name, s_presets[i].coffee_target_c,
                 s_presets[i].steam_level ? (s_presets[i].steam_level == 1 ? "1" : (s_presets[i].steam_level == 2 ? "2" : "3")) : "OFF",
                 PREBREW_NAMES[s_presets[i].prebrew_mode % 3]);
        lv_label_set_text(s_preset_lbls[i], b);
        bool sel = (i == s_edit_preset);
        lv_obj_set_style_border_color(s_preset_btns[i], lv_color_hex(sel ? LM_GOLD : LM_BORDER), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_preset_btns[i], lv_color_hex(sel ? 0x2C221B : LM_CARD_ALT), LV_PART_MAIN);
    }
    if (s_ta_pname) lv_textarea_set_text(s_ta_pname, p->name);
    char tb[24];
    if (s_lbl_p_temp)   { snprintf(tb, sizeof(tb), "%.1f °C", p->coffee_target_c); lv_label_set_text(s_lbl_p_temp, tb); }
    if (s_lbl_p_steam)  { snprintf(tb, sizeof(tb), p->steam_level ? "LEVEL %u" : "OFF", (unsigned)p->steam_level); lv_label_set_text(s_lbl_p_steam, tb); }
    if (s_lbl_p_pbmode) { lv_label_set_text(s_lbl_p_pbmode, PREBREW_NAMES[p->prebrew_mode % 3]); }
    if (s_lbl_p_pbon)   { snprintf(tb, sizeof(tb), "%.1f s", p->prebrew_on_s); lv_label_set_text(s_lbl_p_pbon, tb); }
    if (s_lbl_p_pboff)  { snprintf(tb, sizeof(tb), "%.1f s", p->prebrew_off_s); lv_label_set_text(s_lbl_p_pboff, tb); }
    if (s_lbl_p_stby)   { snprintf(tb, sizeof(tb), p->smart_standby_min ? "%u min" : "OFF", (unsigned)p->smart_standby_min); lv_label_set_text(s_lbl_p_stby, tb); }
}

static void on_select_preset_edit(lv_event_t *e) { s_edit_preset = (int)(intptr_t)lv_event_get_user_data(e); refresh_preset_editor(); }
static void on_p_temp(lv_event_t *e)  { float v = s_presets[s_edit_preset].coffee_target_c + (float)(int)(intptr_t)lv_event_get_user_data(e) * 0.1f; if (v < 85.0f) v = 85.0f; if (v > 98.0f) v = 98.0f; s_presets[s_edit_preset].coffee_target_c = roundf(v * 2.0f) / 2.0f; refresh_preset_editor(); }
static void on_p_steam(lv_event_t *e) { (void)e; s_presets[s_edit_preset].steam_level = (uint8_t)((s_presets[s_edit_preset].steam_level + 1) % 4); refresh_preset_editor(); }
static void on_p_pbmode(lv_event_t *e){ (void)e; s_presets[s_edit_preset].prebrew_mode = (uint8_t)((s_presets[s_edit_preset].prebrew_mode + 1) % 3); refresh_preset_editor(); }
static void on_p_pbon(lv_event_t *e)  { float v = s_presets[s_edit_preset].prebrew_on_s + (float)(int)(intptr_t)lv_event_get_user_data(e) * 0.1f; if (v < 0.0f) v = 0.0f; if (v > 10.0f) v = 10.0f; s_presets[s_edit_preset].prebrew_on_s = roundf(v * 2.0f) / 2.0f; refresh_preset_editor(); }
static void on_p_pboff(lv_event_t *e) { float v = s_presets[s_edit_preset].prebrew_off_s + (float)(int)(intptr_t)lv_event_get_user_data(e) * 0.1f; if (v < 0.0f) v = 0.0f; if (v > 10.0f) v = 10.0f; s_presets[s_edit_preset].prebrew_off_s = roundf(v * 2.0f) / 2.0f; refresh_preset_editor(); }
static void on_p_stby(lv_event_t *e)  { (void)e; static const uint8_t ST[6] = { 0, 15, 30, 45, 60, 90 }; int k = 0; for (int i = 0; i < 6; i++) if (s_presets[s_edit_preset].smart_standby_min == ST[i]) k = (i + 1) % 6; s_presets[s_edit_preset].smart_standby_min = ST[k]; refresh_preset_editor(); }

static void on_p_save(lv_event_t *e)
{
    bool also_apply = ((intptr_t)lv_event_get_user_data(e) == 1);
    if (s_kb_preset) lv_obj_add_flag(s_kb_preset, LV_OBJ_FLAG_HIDDEN);
    if (s_ta_pname) {
        const char *nm = lv_textarea_get_text(s_ta_pname);
        if (nm && nm[0]) snprintf(s_presets[s_edit_preset].name, sizeof(s_presets[s_edit_preset].name), "%s", nm);
    }
    save_preset_nvs(s_edit_preset);
    sync_presets_meta_to_web();
    refresh_preset_editor();
    if (also_apply) {
        s_active_preset = s_edit_preset;
        lm_cmd_t c = { .type = LM_CMD_SETTINGS, .preset = s_presets[s_edit_preset] };
        dispatch_cmd(&c);
        if (s_lbl_p_msg) lv_label_set_text(s_lbl_p_msg, "Saved to NVS & pushed to La Marzocco!");
    } else if (s_lbl_p_msg) {
        lv_label_set_text(s_lbl_p_msg, "Preset saved permanently to ESP32 NVS!");
    }
}

static void on_pname_focus(lv_event_t *e)
{
    if (s_kb_preset) { lv_keyboard_set_textarea(s_kb_preset, lv_event_get_target(e)); lv_obj_remove_flag(s_kb_preset, LV_OBJ_FLAG_HIDDEN); }
}
static void on_kb_hide(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY || c == LV_EVENT_CANCEL) lv_obj_add_flag(lv_event_get_target(e), LV_OBJ_FLAG_HIDDEN);
}

/* Schedule callbacks */
static void refresh_schedule_editor(void)
{
    if (s_btn_sc_en) {
        lv_label_set_text(lv_obj_get_child(s_btn_sc_en, 0), s_sched.enabled ? "AUTO SCHEDULE: ENABLED" : "AUTO SCHEDULE: DISABLED");
        lv_obj_set_style_bg_color(s_btn_sc_en, lv_color_hex(s_sched.enabled ? LM_EMERALD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_sc_en, 0), lv_color_hex(s_sched.enabled ? LM_BG : LM_IVORY), LV_PART_MAIN);
    }
    for (int d = 0; d < 7; d++) {
        if (!s_btn_sc_days[d]) continue;
        bool on = ((s_sched.days_mask & (1U << d)) != 0);
        lv_obj_set_style_bg_color(s_btn_sc_days[d], lv_color_hex(on ? LM_GOLD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_sc_days[d], 0), lv_color_hex(on ? LM_BG : LM_MUTED), LV_PART_MAIN);
    }
    char buf[16];
    if (s_lbl_sc_wake)  { fmt_hm(s_sched.wake_min, buf, sizeof(buf)); lv_label_set_text(s_lbl_sc_wake, buf); }
    if (s_lbl_sc_sleep) { fmt_hm(s_sched.sleep_min, buf, sizeof(buf)); lv_label_set_text(s_lbl_sc_sleep, buf); }
    if (s_lbl_sc_stby)  { snprintf(buf, sizeof(buf), s_sched.smart_standby_min ? "%u min" : "OFF", (unsigned)s_sched.smart_standby_min); lv_label_set_text(s_lbl_sc_stby, buf); }
}

static void on_sc_toggle(lv_event_t *e) { (void)e; s_sched.enabled = !s_sched.enabled; refresh_schedule_editor(); }
static void on_sc_day(lv_event_t *e)    { int d = (int)(intptr_t)lv_event_get_user_data(e); s_sched.days_mask ^= (uint8_t)(1U << d); refresh_schedule_editor(); }
static void on_sc_wake(lv_event_t *e)   { int d = (int)(intptr_t)lv_event_get_user_data(e); s_sched.wake_min = (uint16_t)((s_sched.wake_min + 1440 + d) % 1440); refresh_schedule_editor(); }
static void on_sc_sleep(lv_event_t *e)  { int d = (int)(intptr_t)lv_event_get_user_data(e); s_sched.sleep_min = (uint16_t)((s_sched.sleep_min + 1440 + d) % 1440); refresh_schedule_editor(); }
static void on_sc_stby(lv_event_t *e)   { (void)e; static const uint8_t ST[6] = { 0, 15, 30, 45, 60, 90 }; int k = 0; for (int i = 0; i < 6; i++) if (s_sched.smart_standby_min == ST[i]) k = (i + 1) % 6; s_sched.smart_standby_min = ST[k]; refresh_schedule_editor(); }
static void on_sc_push(lv_event_t *e)
{
    (void)e;
    save_schedule_nvs();
    lm_cmd_t c = { .type = LM_CMD_SCHEDULE, .sched = s_sched };
    dispatch_cmd(&c);
    if (s_lbl_sc_msg) lv_label_set_text(s_lbl_sc_msg, "Schedule saved to NVS & synced with machine!");
}

/* Setup callbacks */
static void refresh_setup_modes(void)
{
    for (int i = 0; i < 3; i++) {
        if (!s_btn_modes[i]) continue;
        bool act = (s_cfg.mode == (uint8_t)i);
        lv_obj_set_style_bg_color(s_btn_modes[i], lv_color_hex(act ? LM_GOLD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_modes[i], 0), lv_color_hex(act ? LM_BG : LM_IVORY), LV_PART_MAIN);
    }
}

static void on_mode_pick(lv_event_t *e)
{
    s_cfg.mode = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    if (s_ta_url) {
        if (s_cfg.mode == 0 && strstr(lv_textarea_get_text(s_ta_url), ":8123")) lv_textarea_set_text(s_ta_url, "http://192.168.178.193:8144");
        if (s_cfg.mode == 1 && strstr(lv_textarea_get_text(s_ta_url), ":8144")) lv_textarea_set_text(s_ta_url, "http://192.168.178.193:8123");
    }
    refresh_setup_modes();
}

static void on_setup_ta_focus(lv_event_t *e)
{
    if (s_kb_setup) { lv_keyboard_set_textarea(s_kb_setup, lv_event_get_target(e)); lv_obj_remove_flag(s_kb_setup, LV_OBJ_FLAG_HIDDEN); }
}

static void on_setup_save(lv_event_t *e)
{
    (void)e;
    if (s_kb_setup) lv_obj_add_flag(s_kb_setup, LV_OBJ_FLAG_HIDDEN);
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_ta_url) snprintf(s_cfg.url, sizeof(s_cfg.url), "%s", lv_textarea_get_text(s_ta_url));
    if (s_ta_pfx) snprintf(s_cfg.ha_prefix, sizeof(s_cfg.ha_prefix), "%s", lv_textarea_get_text(s_ta_pfx));
    const char *tk = s_ta_tok ? lv_textarea_get_text(s_ta_tok) : "";
    if (tk[0]) snprintf(s_cfg.token, sizeof(s_cfg.token), "%s", tk);
    size_t ul = strlen(s_cfg.url);
    while (ul > 1 && s_cfg.url[ul - 1] == '/') s_cfg.url[--ul] = '\0';
    wifi_manager_set_lm_cfg(&s_cfg);
    xSemaphoreGive(s_mux);

    if (s_lbl_set_msg) lv_label_set_text(s_lbl_set_msg, "Saved to NVS — running diagnostics now...");
    lm_cmd_t c = { .type = LM_CMD_DIAG };
    dispatch_cmd(&c);
}

static void on_run_diag(lv_event_t *e)
{
    (void)e;
    if (s_lbl_set_msg) lv_label_set_text(s_lbl_set_msg, "Probing bridge / cloud diagnostics...");
    lm_cmd_t c = { .type = LM_CMD_DIAG };
    dispatch_cmd(&c);
}

static void on_bridge_reconnect(lv_event_t *e)
{
    (void)e;
    if (s_lbl_set_msg) lv_label_set_text(s_lbl_set_msg, "Requesting NAS Bridge to reconnect La Marzocco Cloud...");
    lm_cmd_t c = { .type = LM_CMD_RECONNECT };
    dispatch_cmd(&c);
}

/* -------------------- Luxury UI Builders -------------------- */

static void build_status_pane(lv_obj_t *pane)
{
    /* === COLUMN 1 (LEFT): COFFEE BOILER ARC GAUGE + POWER / STEAM === */
    lv_obj_t *c1 = make_card(pane, 8, 4, 324, 472);

    lv_obj_t *h1 = lv_label_create(c1);
    lv_label_set_text(h1, "COFFEE BOILER  //  PID");
    lv_obj_set_pos(h1, 2, 0);
    lv_obj_set_style_text_color(h1, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(h1, &lv_font_montserrat_12, LV_PART_MAIN);

    s_arc_coffee = lv_arc_create(c1);
    lv_obj_set_size(s_arc_coffee, 206, 206);
    lv_obj_set_pos(s_arc_coffee, 46, 22);
    lv_arc_set_rotation(s_arc_coffee, 135);
    lv_arc_set_bg_angles(s_arc_coffee, 0, 270);
    lv_arc_set_range(s_arc_coffee, 800, 1000); /* 80.0 .. 100.0 C (tenths) */
    lv_arc_set_value(s_arc_coffee, 935);
    lv_obj_remove_style(s_arc_coffee, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_arc_coffee, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_color(s_arc_coffee, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc_coffee, 14, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc_coffee, lv_color_hex(LM_GOLD), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_arc_coffee, 14, LV_PART_INDICATOR);

    s_lbl_temp_big = lv_label_create(s_arc_coffee);
    lv_label_set_text(s_lbl_temp_big, "93.5°C");
    lv_obj_align(s_lbl_temp_big, LV_ALIGN_CENTER, 0, -10);
    lv_obj_set_style_text_color(s_lbl_temp_big, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_temp_big, &lv_font_montserrat_26, LV_PART_MAIN);

    s_lbl_temp_tgt = lv_label_create(s_arc_coffee);
    lv_label_set_text(s_lbl_temp_tgt, "TARGET 93.5°");
    lv_obj_align(s_lbl_temp_tgt, LV_ALIGN_CENTER, 0, 20);
    lv_obj_set_style_text_color(s_lbl_temp_tgt, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_temp_tgt, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_boiler_st = lv_label_create(s_arc_coffee);
    lv_label_set_text(s_lbl_boiler_st, "READY");
    lv_obj_align(s_lbl_boiler_st, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_text_color(s_lbl_boiler_st, lv_color_hex(LM_EMERALD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_boiler_st, &lv_font_montserrat_14, LV_PART_MAIN);

    /* Target temp steppers */
    lv_obj_t *b;
    b = make_btn(c1, "-0.5°C", 88, 38, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_14, on_temp_nudge, (void *)(intptr_t)-5);
    lv_obj_set_pos(b, 4, 236);
    lv_obj_t *tl = lv_label_create(c1);
    lv_label_set_text(tl, "BREW TEMP");
    lv_obj_set_pos(tl, 110, 248);
    lv_obj_set_style_text_color(tl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(tl, &lv_font_montserrat_12, LV_PART_MAIN);
    b = make_btn(c1, "+0.5°C", 88, 38, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_14, on_temp_nudge, (void *)(intptr_t)5);
    lv_obj_set_pos(b, 206, 236);

    /* Big Power & Steam Rocker Buttons */
    s_btn_power = make_btn(c1, LV_SYMBOL_POWER "  POWER: ON", 290, 56, LM_EMERALD, LM_EMERALD, LM_BG, &lv_font_montserrat_16, on_power_toggle, NULL);
    lv_obj_set_pos(s_btn_power, 4, 294);

    s_btn_steam_cyc = make_btn(c1, "STEAM BOILER: LEVEL 2", 290, 52, LM_CARD_ALT, LM_STEAM_COL, LM_STEAM_COL, &lv_font_montserrat_14, on_steam_cycle, NULL);
    lv_obj_set_pos(s_btn_steam_cyc, 4, 360);

    s_lbl_footer = lv_label_create(c1);
    lv_obj_set_pos(s_lbl_footer, 4, 424);
    lv_obj_set_width(s_lbl_footer, 290);
    lv_label_set_long_mode(s_lbl_footer, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_footer, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_footer, &lv_font_montserrat_12, LV_PART_MAIN);

    /* === COLUMN 2 (CENTER): SHOT TIMER + HEALTH GRID + QUICK BEAN PRESETS === */
    lv_obj_t *c2 = make_card(pane, 340, 4, 344, 472);

    lv_obj_t *sh = lv_label_create(c2);
    lv_label_set_text(sh, "EXTRACTION TIMER  //  SHOT TELEMETRY");
    lv_obj_set_pos(sh, 0, 0);
    lv_obj_set_style_text_color(sh, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(sh, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *sbox = make_card(c2, 0, 22, 318, 128);
    lv_obj_set_style_bg_color(sbox, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_pad_all(sbox, 10, LV_PART_MAIN);

    s_lbl_shot_s = lv_label_create(sbox);
    lv_label_set_text(s_lbl_shot_s, "00.0 s");
    lv_obj_set_pos(s_lbl_shot_s, 4, 0);
    lv_obj_set_style_text_color(s_lbl_shot_s, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_shot_s, &lv_font_montserrat_26, LV_PART_MAIN);

    s_lbl_shot_zone = lv_label_create(sbox);
    lv_label_set_text(s_lbl_shot_zone, "IDLE");
    lv_obj_align(s_lbl_shot_zone, LV_ALIGN_TOP_RIGHT, -4, 6);
    lv_obj_set_style_text_color(s_lbl_shot_zone, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_shot_zone, &lv_font_montserrat_12, LV_PART_MAIN);

    s_bar_shot = lv_bar_create(sbox);
    lv_obj_set_pos(s_bar_shot, 4, 42);
    lv_obj_set_size(s_bar_shot, 288, 12);
    lv_bar_set_range(s_bar_shot, 0, 400); /* 0.0 .. 40.0 s */
    lv_obj_set_style_bg_color(s_bar_shot, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_shot, lv_color_hex(LM_GOLD), LV_PART_INDICATOR);

    s_btn_sw = make_btn(sbox, LV_SYMBOL_PLAY " START SHOT", 184, 38, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_sw_toggle, NULL);
    lv_obj_set_pos(s_btn_sw, 4, 66);
    b = make_btn(sbox, "RESET", 96, 38, LM_CARD_ALT, LM_BORDER, LM_MUTED, &lv_font_montserrat_12, on_sw_reset, NULL);
    lv_obj_set_pos(b, 196, 66);

    /* 2x2 Machine Health Grid */
    s_card_water = make_card(c2, 0, 160, 154, 72);
    lv_obj_set_style_bg_color(s_card_water, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_card_water, 8, LV_PART_MAIN);
    lv_obj_t *wt = lv_label_create(s_card_water);
    lv_label_set_text(wt, "WATER TANK");
    lv_obj_set_style_text_color(wt, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(wt, &lv_font_montserrat_12, LV_PART_MAIN);
    s_lbl_water = lv_label_create(s_card_water);
    lv_obj_set_pos(s_lbl_water, 0, 24);
    lv_obj_set_style_text_font(s_lbl_water, &lv_font_montserrat_18, LV_PART_MAIN);

    lv_obj_t *cpb = make_card(c2, 164, 160, 154, 72);
    lv_obj_set_style_bg_color(cpb, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
    lv_obj_set_style_pad_all(cpb, 8, LV_PART_MAIN);
    lv_obj_t *pt = lv_label_create(cpb);
    lv_label_set_text(pt, "PRE-BREW");
    lv_obj_set_style_text_color(pt, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(pt, &lv_font_montserrat_12, LV_PART_MAIN);
    s_lbl_prebrew = lv_label_create(cpb);
    lv_obj_set_pos(s_lbl_prebrew, 0, 24);
    lv_obj_set_style_text_color(s_lbl_prebrew, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_prebrew, &lv_font_montserrat_14, LV_PART_MAIN);

    lv_obj_t *csc = make_card(c2, 0, 240, 154, 72);
    lv_obj_set_style_bg_color(csc, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
    lv_obj_set_style_pad_all(csc, 8, LV_PART_MAIN);
    lv_obj_t *sct = lv_label_create(csc);
    lv_label_set_text(sct, "NEXT WAKE");
    lv_obj_set_style_text_color(sct, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(sct, &lv_font_montserrat_12, LV_PART_MAIN);
    s_lbl_sched_mini = lv_label_create(csc);
    lv_obj_set_pos(s_lbl_sched_mini, 0, 24);
    lv_obj_set_style_text_color(s_lbl_sched_mini, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sched_mini, &lv_font_montserrat_14, LV_PART_MAIN);

    lv_obj_t *ctot = make_card(c2, 164, 240, 154, 72);
    lv_obj_set_style_bg_color(ctot, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
    lv_obj_set_style_pad_all(ctot, 8, LV_PART_MAIN);
    lv_obj_t *tt = lv_label_create(ctot);
    lv_label_set_text(tt, "TOTAL SHOTS");
    lv_obj_set_style_text_color(tt, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(tt, &lv_font_montserrat_12, LV_PART_MAIN);
    s_lbl_shots_tot = lv_label_create(ctot);
    lv_obj_set_pos(s_lbl_shots_tot, 0, 24);
    lv_obj_set_style_text_color(s_lbl_shots_tot, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_shots_tot, &lv_font_montserrat_16, LV_PART_MAIN);

    /* Quick 1-Tap Bean Presets (4 slots) */
    lv_obj_t *qph = lv_label_create(c2);
    lv_label_set_text(qph, "ONE-TAP BEAN PRESETS");
    lv_obj_set_pos(qph, 0, 324);
    lv_obj_set_style_text_color(qph, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(qph, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int i = 0; i < 4; i++) {
        char qb[44];
        snprintf(qb, sizeof(qb), "%.14s\n%.1f°C", s_presets[i].name, s_presets[i].coffee_target_c);
        s_btn_qpreset[i] = make_btn(c2, qb, 154, 46, LM_CARD_ALT, LM_BORDER, LM_IVORY,
                                    &lv_font_montserrat_12, on_quick_preset, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_qpreset[i], (i % 2) * 164, 346 + (i / 2) * 52);
    }

    /* === COLUMN 3 (RIGHT): STEAM BOILER + SCHEDULED TIME + MAINTENANCE === */
    lv_obj_t *c3 = make_card(pane, 692, 4, 324, 472);

    /* Steam Boiler Card */
    lv_obj_t *stm_h = lv_label_create(c3);
    lv_label_set_text(stm_h, "STEAM BOILER");
    lv_obj_set_pos(stm_h, 0, 0);
    lv_obj_set_style_text_color(stm_h, lv_color_hex(LM_STEAM_COL), LV_PART_MAIN);
    lv_obj_set_style_text_font(stm_h, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *stcard = make_card(c3, 0, 22, 298, 92);
    lv_obj_set_style_bg_color(stcard, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_pad_all(stcard, 12, LV_PART_MAIN);

    s_lbl_steam_temp = lv_label_create(stcard);
    lv_label_set_text(s_lbl_steam_temp, "126°C");
    lv_obj_set_pos(s_lbl_steam_temp, 0, 4);
    lv_obj_set_style_text_color(s_lbl_steam_temp, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_steam_temp, &lv_font_montserrat_24, LV_PART_MAIN);

    for (int i = 0; i < 3; i++) {
        lv_obj_t *seg = lv_obj_create(stcard);
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(seg, 44, 16);
        lv_obj_set_pos(seg, 126 + i * 50, 14);
        lv_obj_set_style_bg_color(seg, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_width(seg, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(seg, 4, LV_PART_MAIN);
        s_steam_segs[i] = seg;
    }

    lv_obj_t *stsub = lv_label_create(stcard);
    lv_label_set_text(stsub, "1.3 – 1.8 bar  |  Level 1 / 2 / 3");
    lv_obj_set_pos(stsub, 0, 46);
    lv_obj_set_style_text_color(stsub, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(stsub, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Scheduled Time & Ambient Clock Card */
    lv_obj_t *sch_h = lv_label_create(c3);
    lv_label_set_text(sch_h, "SCHEDULED WAKE / SLEEP");
    lv_obj_set_pos(sch_h, 0, 128);
    lv_obj_set_style_text_color(sch_h, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(sch_h, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *sccard = make_card(c3, 0, 150, 298, 224);
    lv_obj_set_style_bg_color(sccard, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_pad_all(sccard, 12, LV_PART_MAIN);

    s_lbl_clock_big = lv_label_create(sccard);
    lv_label_set_text(s_lbl_clock_big, "--:--");
    lv_obj_set_pos(s_lbl_clock_big, 0, 0);
    lv_obj_set_style_text_color(s_lbl_clock_big, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_clock_big, &lv_font_montserrat_26, LV_PART_MAIN);

    s_btn_sched_tog = make_btn(sccard, "AUTO: ON", 104, 34, LM_EMERALD, LM_EMERALD, LM_BG, &lv_font_montserrat_12, on_sched_quick_toggle, NULL);
    lv_obj_align(s_btn_sched_tog, LV_ALIGN_TOP_RIGHT, 0, 0);

    s_lbl_sched_detail = lv_label_create(sccard);
    lv_obj_set_pos(s_lbl_sched_detail, 0, 44);
    lv_obj_set_width(s_lbl_sched_detail, 272);
    lv_obj_set_style_text_color(s_lbl_sched_detail, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sched_detail, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_sched_detail, 6, LV_PART_MAIN);

    /* 7 Day Indicator Dots */
    for (int d = 0; d < 7; d++) {
        lv_obj_t *pill = lv_obj_create(sccard);
        lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(pill, 34, 34);
        lv_obj_set_pos(pill, d * 39, 152);
        lv_obj_set_style_radius(pill, 17, LV_PART_MAIN);
        lv_obj_set_style_bg_color(pill, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(pill, lv_color_hex(LM_BORDER), LV_PART_MAIN);
        lv_obj_set_style_border_width(pill, 1, LV_PART_MAIN);
        lv_obj_t *dl = lv_label_create(pill);
        lv_label_set_text(dl, DAY_SHORT[d]);
        lv_obj_set_style_text_color(dl, lv_color_hex(LM_IVORY), LV_PART_MAIN);
        lv_obj_set_style_text_font(dl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(dl);
        s_day_dots[d] = pill;
    }

    /* Maintenance / Sync Action Row */
    s_btn_backflush = make_btn(c3, "BACKFLUSH", 144, 52, LM_CARD_ALT, LM_ROSSO, LM_IVORY, &lv_font_montserrat_12, on_backflush_click, NULL);
    lv_obj_set_pos(s_btn_backflush, 0, 392);
    b = make_btn(c3, LV_SYMBOL_REFRESH " SYNC NOW", 144, 52, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_sync_now, NULL);
    lv_obj_set_pos(b, 154, 392);
}

static void build_presets_pane(lv_obj_t *pane)
{
    lv_obj_t *left = make_card(pane, 8, 4, 386, 472);
    lv_obj_t *h1 = lv_label_create(left);
    lv_label_set_text(h1, "SAVED BEAN PRESETS (NVS)");
    lv_obj_set_pos(h1, 0, 0);
    lv_obj_set_style_text_color(h1, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(h1, &lv_font_montserrat_14, LV_PART_MAIN);

    for (int i = 0; i < LM_PRESET_COUNT; i++) {
        lv_obj_t *b = make_btn(left, NULL, 360, 62, LM_CARD_ALT, LM_BORDER, LM_IVORY, NULL, on_select_preset_edit, (void *)(intptr_t)i);
        lv_obj_set_pos(b, 0, 28 + i * 70);
        lv_obj_set_style_pad_hor(b, 12, LV_PART_MAIN);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_width(l, 334);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(l, lv_color_hex(LM_IVORY), LV_PART_MAIN);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
        s_preset_btns[i] = b;
        s_preset_lbls[i] = l;
    }

    lv_obj_t *right = make_card(pane, 402, 4, 614, 472);
    lv_obj_set_style_pad_all(right, 16, LV_PART_MAIN);

    lv_obj_t *h2 = lv_label_create(right);
    lv_label_set_text(h2, "EDIT PROFILE PARAMETERS");
    lv_obj_set_pos(h2, 0, 0);
    lv_obj_set_style_text_color(h2, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(h2, &lv_font_montserrat_14, LV_PART_MAIN);

    s_ta_pname = lv_textarea_create(right);
    lv_textarea_set_one_line(s_ta_pname, true);
    lv_obj_set_pos(s_ta_pname, 0, 26);
    lv_obj_set_size(s_ta_pname, 580, 40);
    lv_obj_add_event_cb(s_ta_pname, on_pname_focus, LV_EVENT_FOCUSED, NULL);

    /* Parameter rows */
    int y = 80;
    lv_obj_t *lbl, *b;

    /* Row 1: Coffee Temp */
    lbl = lv_label_create(right); lv_label_set_text(lbl, "Coffee Boiler Temp"); lv_obj_set_pos(lbl, 0, y + 10);
    lv_obj_set_style_text_color(lbl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    b = make_btn(right, "-0.5°", 72, 38, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_14, on_p_temp, (void *)(intptr_t)-5); lv_obj_set_pos(b, 240, y);
    s_lbl_p_temp = lv_label_create(right); lv_obj_set_pos(s_lbl_p_temp, 340, y + 8); lv_obj_set_style_text_color(s_lbl_p_temp, lv_color_hex(LM_GOLD), LV_PART_MAIN); lv_obj_set_style_text_font(s_lbl_p_temp, &lv_font_montserrat_18, LV_PART_MAIN);
    b = make_btn(right, "+0.5°", 72, 38, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_14, on_p_temp, (void *)(intptr_t)5); lv_obj_set_pos(b, 460, y);
    y += 48;

    /* Row 2: Steam Level */
    lbl = lv_label_create(right); lv_label_set_text(lbl, "Steam Boiler Level"); lv_obj_set_pos(lbl, 0, y + 10);
    lv_obj_set_style_text_color(lbl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    s_lbl_p_steam = lv_label_create(right); lv_obj_set_pos(s_lbl_p_steam, 240, y + 10); lv_obj_set_style_text_color(s_lbl_p_steam, lv_color_hex(LM_STEAM_COL), LV_PART_MAIN); lv_obj_set_style_text_font(s_lbl_p_steam, &lv_font_montserrat_16, LV_PART_MAIN);
    b = make_btn(right, "CYCLE LEVEL", 132, 38, LM_CARD_ALT, LM_STEAM_COL, LM_STEAM_COL, &lv_font_montserrat_12, on_p_steam, NULL); lv_obj_set_pos(b, 400, y);
    y += 48;

    /* Row 3: Pre-Brew Mode */
    lbl = lv_label_create(right); lv_label_set_text(lbl, "Pre-Brew / Pre-Infusion"); lv_obj_set_pos(lbl, 0, y + 10);
    lv_obj_set_style_text_color(lbl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    s_lbl_p_pbmode = lv_label_create(right); lv_obj_set_pos(s_lbl_p_pbmode, 240, y + 10); lv_obj_set_style_text_color(s_lbl_p_pbmode, lv_color_hex(LM_IVORY), LV_PART_MAIN); lv_obj_set_style_text_font(s_lbl_p_pbmode, &lv_font_montserrat_16, LV_PART_MAIN);
    b = make_btn(right, "CYCLE MODE", 132, 38, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_p_pbmode, NULL); lv_obj_set_pos(b, 400, y);
    y += 48;

    /* Row 4: Wet Time */
    lbl = lv_label_create(right); lv_label_set_text(lbl, "Pre-Brew Wet / On (s)"); lv_obj_set_pos(lbl, 0, y + 10);
    lv_obj_set_style_text_color(lbl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    b = make_btn(right, "-0.5s", 72, 36, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_p_pbon, (void *)(intptr_t)-5); lv_obj_set_pos(b, 240, y);
    s_lbl_p_pbon = lv_label_create(right); lv_obj_set_pos(s_lbl_p_pbon, 346, y + 8); lv_obj_set_style_text_color(s_lbl_p_pbon, lv_color_hex(LM_IVORY), LV_PART_MAIN); lv_obj_set_style_text_font(s_lbl_p_pbon, &lv_font_montserrat_16, LV_PART_MAIN);
    b = make_btn(right, "+0.5s", 72, 36, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_p_pbon, (void *)(intptr_t)5); lv_obj_set_pos(b, 460, y);
    y += 46;

    /* Row 5: Pause Time */
    lbl = lv_label_create(right); lv_label_set_text(lbl, "Pre-Brew Pause / Off (s)"); lv_obj_set_pos(lbl, 0, y + 10);
    lv_obj_set_style_text_color(lbl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    b = make_btn(right, "-0.5s", 72, 36, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_p_pboff, (void *)(intptr_t)-5); lv_obj_set_pos(b, 240, y);
    s_lbl_p_pboff = lv_label_create(right); lv_obj_set_pos(s_lbl_p_pboff, 346, y + 8); lv_obj_set_style_text_color(s_lbl_p_pboff, lv_color_hex(LM_IVORY), LV_PART_MAIN); lv_obj_set_style_text_font(s_lbl_p_pboff, &lv_font_montserrat_16, LV_PART_MAIN);
    b = make_btn(right, "+0.5s", 72, 36, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_p_pboff, (void *)(intptr_t)5); lv_obj_set_pos(b, 460, y);
    y += 46;

    /* Row 6: Smart Standby */
    lbl = lv_label_create(right); lv_label_set_text(lbl, "Smart Standby Timeout"); lv_obj_set_pos(lbl, 0, y + 10);
    lv_obj_set_style_text_color(lbl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    s_lbl_p_stby = lv_label_create(right); lv_obj_set_pos(s_lbl_p_stby, 240, y + 10); lv_obj_set_style_text_color(s_lbl_p_stby, lv_color_hex(LM_IVORY), LV_PART_MAIN); lv_obj_set_style_text_font(s_lbl_p_stby, &lv_font_montserrat_16, LV_PART_MAIN);
    b = make_btn(right, "CYCLE TIME", 132, 36, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_p_stby, NULL); lv_obj_set_pos(b, 400, y);
    y += 50;

    b = make_btn(right, LV_SYMBOL_SAVE "  SAVE PRESET", 268, 48, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_14, on_p_save, (void *)(intptr_t)0);
    lv_obj_set_pos(b, 0, y);
    b = make_btn(right, LV_SYMBOL_OK "  SAVE & APPLY NOW", 296, 48, LM_GOLD, LM_GOLD, LM_BG, &lv_font_montserrat_14, on_p_save, (void *)(intptr_t)1);
    lv_obj_set_pos(b, 282, y);

    s_lbl_p_msg = lv_label_create(right);
    lv_obj_set_pos(s_lbl_p_msg, 0, y + 54);
    lv_obj_set_width(s_lbl_p_msg, 578);
    lv_obj_set_style_text_color(s_lbl_p_msg, lv_color_hex(LM_EMERALD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_p_msg, &lv_font_montserrat_12, LV_PART_MAIN);
    wifi_mgr_status_t ws = { 0 };
    wifi_manager_get_status(&ws);
    lm_barcode_t bcs[LM_MAX_BARCODES];
    size_t bc_cnt = wifi_manager_get_lm_barcodes(bcs, LM_MAX_BARCODES);
    char pm[128];
    snprintf(pm, sizeof(pm), "Phone Barcode Scanner: http://%s/coffee-scan  (%u bags mapped)",
             ws.ip_str[0] ? ws.ip_str : "<ESP-IP>", (unsigned)bc_cnt);
    lv_label_set_text(s_lbl_p_msg, pm);
    s_lbl_scan_hint = s_lbl_p_msg;

    s_kb_preset = lv_keyboard_create(right);
    lv_obj_set_size(s_kb_preset, 580, 210);
    lv_obj_align(s_kb_preset, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb_preset, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb_preset, on_kb_hide, LV_EVENT_ALL, NULL);

    refresh_preset_editor();
}

/* -------------------- Illustrated 6-Step Barista Workflow Guide -------------------- */

typedef struct {
    const char *title;
    const char *badge;
    const char *steps;
    const uint8_t *jpg_start;
    const uint8_t *jpg_end;
} lm_guide_step_t;

static void get_guide_step_info(int idx, lm_guide_step_t *out)
{
    static const char *TITLES[LM_GUIDE_STEPS] = {
        "1. PREHEAT & GROUP FLUSH",
        "2. WEIGH & GRIND FRESH BEANS",
        "3. WDT DISTRIBUTE & LEVEL TAMP",
        "4. LOCK IN & PULL ESPRESSO",
        "5. STEAM SILKY MICROFOAM",
        "6. POUR, FLUSH & WIPE CLEAN",
    };
    static const char *BADGES[LM_GUIDE_STEPS] = {
        "MACHINE: READY  |  2s FLUSH",
        "GRINDER: 18.0g IN  |  FINE ESPRESSO",
        "PUCK PREP: FLAT & EVEN  |  ~15 kg",
        "TARGET: 36.0g OUT IN 27-31 s",
        "STEAM: 1-2s PURGE  |  ROLL TO 60°C",
        "CARE: KNOCK, 2s FLUSH & WIPE",
    };
    static const char *BODIES[LM_GUIDE_STEPS] = {
        "• Confirm Coffee Boiler shows READY (e.g. 93.5°C) and Water Tank is OK.\n\n"
        "• Keep the portafilter locked in during warm-up so metal stays hot.\n\n"
        "• Pull a quick 2-second blank flush to stabilize group temperature & clear old oils.",

        "• Scan the coffee bag barcode on your phone (/coffee-scan) to auto-set the preset.\n\n"
        "• Weigh 18.0 g of beans on your scale; verify grinder dial (finer = slower shot, coarser = faster).\n\n"
        "• Grind directly into a clean, dry 18 g basket (single-dose & tap chute for zero retention).",

        "• Stir the grounds thoroughly with your WDT needle tool from bottom to top to break clumps.\n\n"
        "• Give one gentle vertical tap on the tamping mat to settle the coffee bed evenly.\n\n"
        "• Tamp straight down until the puck stops compressing — keep your elbow vertical & level!",

        "• Wipe stray grounds off the basket rim and lock the portafilter firmly into the group head.\n\n"
        "• Place a preheated cup on your scale, tare to 0.0 g, and slide the brew paddle left.\n\n"
        "• Watch the live Shot Timer: aim for 1:2 ratio (36 g out) in 27–31 s (Sweet Spot!).",

        "• Pour cold milk just below the pitcher spout; open steam wand 1 s to purge condensation.\n\n"
        "• Submerge tip 2 mm below surface off-center: stretch (gentle paper-tearing hiss) for 3–5 s.\n\n"
        "• Dip slightly deeper to spin a glossy vortex until pitcher feels hot (~60°C); wipe & purge wand!",

        "• Swirl pitcher & espresso cup, pour smoothly from center to create creamy microfoam latte art.\n\n"
        "• Unlock portafilter, knock out the spent puck, and run a 2-second group flush to rinse the screen.\n\n"
        "• Wipe basket dry, lock portafilter back in, and run Backflush at the end of your session.",
    };
    const uint8_t *starts[LM_GUIDE_STEPS] = {
        lm_step1_jpg_start, lm_step2_jpg_start, lm_step3_jpg_start,
        lm_step4_jpg_start, lm_step5_jpg_start, lm_step6_jpg_start,
    };
    const uint8_t *ends[LM_GUIDE_STEPS] = {
        lm_step1_jpg_end, lm_step2_jpg_end, lm_step3_jpg_end,
        lm_step4_jpg_end, lm_step5_jpg_end, lm_step6_jpg_end,
    };
    if (idx < 0) idx = 0;
    if (idx >= LM_GUIDE_STEPS) idx = LM_GUIDE_STEPS - 1;
    out->title = TITLES[idx];
    out->badge = BADGES[idx];
    out->steps = BODIES[idx];
    out->jpg_start = starts[idx];
    out->jpg_end = ends[idx];
}

static bool decode_guide_step_jpg(int idx, uint16_t *dst_fb)
{
    if (!dst_fb) return false;
    lm_guide_step_t info;
    get_guide_step_info(idx, &info);
    size_t jsz = (size_t)(info.jpg_end - info.jpg_start);
    if (jsz < 64) return false;

    jpeg_decoder_handle_t dec = NULL;
    jpeg_decode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 250 };
    if (jpeg_new_decoder_engine(&ecfg, &dec) != ESP_OK) return false;

    size_t in_cap = 0, out_cap = 0;
    jpeg_decode_memory_alloc_cfg_t tx = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t rx = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    uint8_t *jin = (uint8_t *)jpeg_alloc_decoder_mem(jsz + 64, &tx, &in_cap);
    if (!jin) { jpeg_del_decoder_engine(dec); return false; }
    memcpy(jin, info.jpg_start, jsz);

    jpeg_decode_picture_info_t pi = { 0 };
    if (jpeg_decoder_get_info(jin, (uint32_t)jsz, &pi) != ESP_OK || pi.width == 0) {
        free(jin);
        jpeg_del_decoder_engine(dec);
        return false;
    }
    uint32_t aw = (pi.width + 15U) & ~15U;
    uint32_t ah = (pi.height + 15U) & ~15U;
    uint8_t *jout = (uint8_t *)jpeg_alloc_decoder_mem((size_t)aw * (size_t)ah * 2U, &rx, &out_cap);
    if (!jout) {
        free(jin);
        jpeg_del_decoder_engine(dec);
        return false;
    }
    jpeg_decode_cfg_t dcfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t out_sz = 0;
    bool ok = (jpeg_decoder_process(dec, &dcfg, jin, (uint32_t)jsz, jout, (uint32_t)out_cap, &out_sz) == ESP_OK);
    free(jin);
    jpeg_del_decoder_engine(dec);
    if (ok && aw == LM_GUIDE_W && ah == LM_GUIDE_H) {
        memcpy(dst_fb, jout, LM_GUIDE_W * LM_GUIDE_H * sizeof(uint16_t));
    }
    free(jout);
    return ok;
}

static void refresh_guide_pane(void)
{
    lm_guide_step_t info;
    get_guide_step_info(s_guide_step, &info);
    if (s_guide_fb && decode_guide_step_jpg(s_guide_step, s_guide_fb) && s_guide_canvas) {
        lv_obj_invalidate(s_guide_canvas);
    }
    if (s_guide_title) lv_label_set_text(s_guide_title, info.title);
    if (s_guide_badge) lv_label_set_text(s_guide_badge, info.badge);
    if (s_guide_body)  lv_label_set_text(s_guide_body, info.steps);
    for (int i = 0; i < LM_GUIDE_STEPS; i++) {
        if (!s_guide_btns[i]) continue;
        bool act = (i == s_guide_step);
        lv_obj_set_style_bg_color(s_guide_btns[i], lv_color_hex(act ? LM_GOLD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_guide_btns[i], 0), lv_color_hex(act ? LM_BG : LM_IVORY), LV_PART_MAIN);
    }
}

static void update_guide_tab_visibility(void)
{
    if (!s_btn_tabs[LM_TAB_GUIDE]) return;
    if (s_hue.guide_enabled) lv_obj_remove_flag(s_btn_tabs[LM_TAB_GUIDE], LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_btn_tabs[LM_TAB_GUIDE], LV_OBJ_FLAG_HIDDEN);
}

static void on_guide_nav(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    s_guide_step = (s_guide_step + LM_GUIDE_STEPS + delta) % LM_GUIDE_STEPS;
    refresh_guide_pane();
}
static void on_guide_jump(lv_event_t *e)
{
    s_guide_step = (int)(intptr_t)lv_event_get_user_data(e);
    refresh_guide_pane();
}
static void on_guide_disable(lv_event_t *e)
{
    (void)e;
    s_hue.guide_enabled = false;
    wifi_manager_set_lm_hue_cfg(&s_hue);
    update_guide_tab_visibility();
    switch_tab(LM_TAB_STATUS);
}

static void build_guide_pane(lv_obj_t *pane)
{
    lv_obj_t *card = make_card(pane, 8, 4, 1008, 472);
    lv_obj_set_style_pad_all(card, 18, LV_PART_MAIN);

    /* Left: Framed 320x240 Editorial Espresso Step Photo + Nav */
    lv_obj_t *frame = make_card(card, 0, 0, 344, 264);
    lv_obj_set_style_bg_color(frame, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(frame, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_pad_all(frame, 10, LV_PART_MAIN);

    if (!s_guide_fb) {
        s_guide_fb = heap_caps_calloc(LM_GUIDE_W * LM_GUIDE_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_guide_canvas = lv_canvas_create(frame);
    lv_obj_set_size(s_guide_canvas, LM_GUIDE_W, LM_GUIDE_H);
    lv_obj_center(s_guide_canvas);
    if (s_guide_fb) {
        lv_canvas_set_buffer(s_guide_canvas, s_guide_fb, LM_GUIDE_W, LM_GUIDE_H, LV_COLOR_FORMAT_RGB565);
    }

    /* 6 Quick-Jump Step Pills */
    for (int i = 0; i < LM_GUIDE_STEPS; i++) {
        char nb[4];
        snprintf(nb, sizeof(nb), "%d", i + 1);
        s_guide_btns[i] = make_btn(card, nb, 50, 44, LM_CARD_ALT, LM_GOLD, LM_IVORY,
                                   &lv_font_montserrat_16, on_guide_jump, (void *)(intptr_t)i);
        lv_obj_set_pos(s_guide_btns[i], i * 58, 282);
    }

    lv_obj_t *bprev = make_btn(card, LV_SYMBOL_LEFT "  PREV STEP", 164, 52, LM_CARD_ALT, LM_BORDER, LM_IVORY,
                               &lv_font_montserrat_14, on_guide_nav, (void *)(intptr_t)-1);
    lv_obj_set_pos(bprev, 0, 342);
    lv_obj_t *bnext = make_btn(card, "NEXT STEP  " LV_SYMBOL_RIGHT, 168, 52, LM_GOLD, LM_GOLD, LM_BG,
                               &lv_font_montserrat_14, on_guide_nav, (void *)(intptr_t)1);
    lv_obj_set_pos(bnext, 176, 342);

    /* Right: Detailed Machine + Grinder Instructions */
    lv_obj_t *rc = make_card(card, 366, 0, 606, 394);
    lv_obj_set_style_bg_color(rc, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_pad_all(rc, 20, LV_PART_MAIN);

    s_guide_title = lv_label_create(rc);
    lv_obj_set_pos(s_guide_title, 0, 0);
    lv_obj_set_style_text_color(s_guide_title, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_guide_title, &lv_font_montserrat_22, LV_PART_MAIN);

    s_guide_badge = lv_label_create(rc);
    lv_obj_set_pos(s_guide_badge, 0, 34);
    lv_obj_set_style_text_color(s_guide_badge, lv_color_hex(LM_EMERALD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_guide_badge, &lv_font_montserrat_14, LV_PART_MAIN);

    s_guide_body = lv_label_create(rc);
    lv_obj_set_pos(s_guide_body, 0, 74);
    lv_obj_set_width(s_guide_body, 560);
    lv_label_set_long_mode(s_guide_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_guide_body, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_guide_body, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_guide_body, 7, LV_PART_MAIN);

    lv_obj_t *bh = make_btn(card, "DEACTIVATE WORKFLOW GUIDE (RE-ENABLE IN SETUP)", 420, 36,
                            LM_CARD_ALT, LM_ROSSO, LM_MUTED, &lv_font_montserrat_12, on_guide_disable, NULL);
    lv_obj_set_pos(bh, 552, 404);

    refresh_guide_pane();
}

/* -------------------- Philips Hue Thermal Ramp Engine & Pane -------------------- */

typedef enum {
    HUE_OP_THERMAL = 0,
    HUE_OP_PAIR,
    HUE_OP_SCAN,
    HUE_OP_TEST_RAMP,
} hue_op_t;

typedef struct {
    hue_op_t op;
    lm_hue_cfg_t cfg;
    bool turn_on;
    float prog;          /* 0.0 (cold) .. 1.0 (at brew temp) */
    uint16_t trans_ds;   /* Philips Hue transitiontime in deciseconds (10 = 1s) */
} hue_cmd_t;

static void build_hue_state_json(const lm_hue_cfg_t *cfg, bool turn_on, float prog, uint16_t trans_ds,
                                 char *out, size_t out_len)
{
    if (!turn_on) {
        snprintf(out, out_len, "{\"on\":false,\"transitiontime\":%u}", (unsigned)trans_ds);
        return;
    }
    if (prog < 0.0f) prog = 0.0f;
    if (prog > 1.0f) prog = 1.0f;
    int bri = (int)roundf((float)cfg->min_bri + prog * (float)(cfg->max_bri - cfg->min_bri));
    if (bri < 1) bri = 1;
    if (bri > 254) bri = 254;

    if (cfg->curve == 2) {
        /* Warm White CT Kelvin ramp: 2000K (ct=500) -> 4200K (ct=238) */
        int ct = (int)roundf(500.0f - prog * 262.0f);
        snprintf(out, out_len, "{\"on\":true,\"bri\":%d,\"ct\":%d,\"transitiontime\":%u}",
                 bri, ct, (unsigned)trans_ds);
    } else if (cfg->curve == 1) {
        /* Fiery Hearth: Deep Red (hue=0, sat=254) -> Warm Orange (hue=6500, sat=220) -> Warm White (hue=8500, sat=60) */
        int hue, sat;
        if (prog < 0.7f) {
            float u = prog / 0.7f;
            hue = (int)(u * 6500.0f);
            sat = (int)(254.0f - u * 34.0f);
        } else {
            float u = (prog - 0.7f) / 0.3f;
            hue = (int)(6500.0f + u * 2000.0f);
            sat = (int)(220.0f - u * 165.0f);
        }
        snprintf(out, out_len, "{\"on\":true,\"bri\":%d,\"hue\":%d,\"sat\":%d,\"transitiontime\":%u}",
                 bri, hue, sat, (unsigned)trans_ds);
    } else {
        /* Espresso Dawn (default): Cold Blue (46000) -> Amber/Gold (8500) -> Ready Soft Gold/Emerald Glow (10500/24000) */
        int hue, sat;
        if (prog < 0.85f) {
            float u = prog / 0.85f;
            /* Sweep smoothly through Indigo -> Crimson -> Warm Amber -> Golden Crema */
            float h = 46000.0f + u * (65535.0f - 46000.0f + 8800.0f);
            if (h >= 65535.0f) h -= 65535.0f;
            hue = (int)h;
            sat = (int)(240.0f - u * 70.0f);
        } else {
            float u = (prog - 0.85f) / 0.15f;
            hue = (int)(8800.0f + u * 3200.0f);
            sat = (int)(170.0f - u * 90.0f);
        }
        snprintf(out, out_len, "{\"on\":true,\"bri\":%d,\"hue\":%d,\"sat\":%d,\"transitiontime\":%u}",
                 bri, hue, sat, (unsigned)trans_ds);
    }
}

static void hue_worker_task(void *arg)
{
    hue_cmd_t *hc = (hue_cmd_t *)arg;
    char url[224], body[160];
    int code = 0;

    if (hc->op == HUE_OP_PAIR) {
        snprintf(url, sizeof(url), "http://%s/api", hc->cfg.bridge_ip);
        char *r = lm_http_req("POST", url, NULL, "{\"devicetype\":\"ko2_studio#lm\"}", &code, 1024);
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (r && code == 200) {
            cJSON *arr = cJSON_Parse(r);
            cJSON *it = (cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0) ? cJSON_GetArrayItem(arr, 0) : NULL;
            cJSON *suc = it ? cJSON_GetObjectItem(it, "success") : NULL;
            cJSON *usr = suc ? cJSON_GetObjectItem(suc, "username") : NULL;
            cJSON *err = it ? cJSON_GetObjectItem(it, "error") : NULL;
            cJSON *dsc = err ? cJSON_GetObjectItem(err, "description") : NULL;
            if (cJSON_IsString(usr) && usr->valuestring[0]) {
                snprintf(s_hue.api_user, sizeof(s_hue.api_user), "%s", usr->valuestring);
                snprintf(s_hue.bridge_ip, sizeof(s_hue.bridge_ip), "%s", hc->cfg.bridge_ip);
                wifi_manager_set_lm_hue_cfg(&s_hue);
                snprintf(s_hue_msg, sizeof(s_hue_msg), "Paired! Tap SCAN LIGHTS to pick your Hue lamp.");
            } else if (cJSON_IsString(dsc)) {
                snprintf(s_hue_msg, sizeof(s_hue_msg), "Hue Bridge: %.72s (press round Link button first!)", dsc->valuestring);
            } else {
                snprintf(s_hue_msg, sizeof(s_hue_msg), "Hue pair unexpected reply (HTTP %d)", code);
            }
            cJSON_Delete(arr);
        } else {
            snprintf(s_hue_msg, sizeof(s_hue_msg), "Cannot reach Hue Bridge at %.32s (HTTP %d)", hc->cfg.bridge_ip, code);
        }
        s_state_gen++;
        xSemaphoreGive(s_mux);
        free(r);
    } else if (hc->op == HUE_OP_SCAN) {
        snprintf(url, sizeof(url), "http://%s/api/%s/lights", hc->cfg.bridge_ip, hc->cfg.api_user);
        char *r = lm_http_req("GET", url, NULL, NULL, &code, 16384);
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (r && code == 200) {
            cJSON *j = cJSON_Parse(r);
            if (cJSON_IsObject(j)) {
                s_hue_light_cnt = 0;
                cJSON *child = NULL;
                cJSON_ArrayForEach(child, j) {
                    if (s_hue_light_cnt >= HUE_MAX_LIGHTS) break;
                    int lid = atoi(child->string ? child->string : "0");
                    cJSON *nm = cJSON_GetObjectItem(child, "name");
                    if (lid > 0 && lid <= 64 && cJSON_IsString(nm)) {
                        s_hue_lights[s_hue_light_cnt].id = (uint8_t)lid;
                        snprintf(s_hue_lights[s_hue_light_cnt].name, sizeof(s_hue_lights[s_hue_light_cnt].name), "%s", nm->valuestring);
                        s_hue_light_cnt++;
                    }
                }
                snprintf(s_hue_msg, sizeof(s_hue_msg), "Found %u Hue light(s) — tap one below to select!", (unsigned)s_hue_light_cnt);
            } else {
                snprintf(s_hue_msg, sizeof(s_hue_msg), "Hue scan error — check IP & pair first");
            }
            cJSON_Delete(j);
        } else {
            snprintf(s_hue_msg, sizeof(s_hue_msg), "Hue scan failed (HTTP %d)", code);
        }
        s_state_gen++;
        xSemaphoreGive(s_mux);
        free(r);
    } else if (hc->op == HUE_OP_TEST_RAMP) {
        snprintf(url, sizeof(url), "http://%s/api/%s/lights/%u/state",
                 hc->cfg.bridge_ip, hc->cfg.api_user, (unsigned)hc->cfg.light_id);
        for (int step = 0; step <= 4; step++) {
            float p = (float)step * 0.25f;
            build_hue_state_json(&hc->cfg, true, p, 12, body, sizeof(body));
            char *r = lm_http_req("PUT", url, NULL, body, &code, 256);
            free(r);
            vTaskDelay(pdMS_TO_TICKS(1300));
        }
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (code == 200) {
            snprintf(s_hue_msg, sizeof(s_hue_msg), "Thermal ramp preview complete on Light #%u!", (unsigned)hc->cfg.light_id);
        } else {
            snprintf(s_hue_msg, sizeof(s_hue_msg), "Hue PUT failed (HTTP %d)", code);
        }
        s_state_gen++;
        xSemaphoreGive(s_mux);
    } else {
        snprintf(url, sizeof(url), "http://%s/api/%s/lights/%u/state",
                 hc->cfg.bridge_ip, hc->cfg.api_user, (unsigned)hc->cfg.light_id);
        build_hue_state_json(&hc->cfg, hc->turn_on, hc->prog, hc->trans_ds, body, sizeof(body));
        char *r = lm_http_req("PUT", url, NULL, body, &code, 256);
        free(r);
    }

    free(hc);
    s_hue_busy = false;
    vTaskDelete(NULL);
}

static void dispatch_hue(const hue_cmd_t *cmd)
{
    if (!cmd || s_hue_busy || !wifi_manager_is_connected()) return;
    hue_cmd_t *copy = calloc(1, sizeof(hue_cmd_t));
    if (!copy) return;
    *copy = *cmd;
    s_hue_busy = true;
    if (xTaskCreate(hue_worker_task, "lm_hue", 6144, copy, 3, NULL) != pdTRUE) {
        free(copy);
        s_hue_busy = false;
    }
}

static void refresh_hue_pane(void)
{
    if (s_btn_hue_en) {
        lv_label_set_text(lv_obj_get_child(s_btn_hue_en, 0), s_hue.enabled ? "HUE THERMAL RAMP: ON" : "HUE THERMAL RAMP: OFF");
        lv_obj_set_style_bg_color(s_btn_hue_en, lv_color_hex(s_hue.enabled ? LM_EMERALD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_hue_en, 0), lv_color_hex(s_hue.enabled ? LM_BG : LM_IVORY), LV_PART_MAIN);
    }
    for (int i = 0; i < 3; i++) {
        if (!s_btn_hue_curves[i]) continue;
        bool act = (s_hue.curve == (uint8_t)i);
        lv_obj_set_style_bg_color(s_btn_hue_curves[i], lv_color_hex(act ? LM_GOLD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_hue_curves[i], 0), lv_color_hex(act ? LM_BG : LM_IVORY), LV_PART_MAIN);
    }
    if (s_lbl_hue_bri) {
        char bb[48];
        snprintf(bb, sizeof(bb), "MIN: %u%%   ->   MAX: %u%%",
                 (unsigned)((s_hue.min_bri * 100U) / 254U), (unsigned)((s_hue.max_bri * 100U) / 254U));
        lv_label_set_text(s_lbl_hue_bri, bb);
    }
    if (s_btn_hue_stby) {
        lv_label_set_text(lv_obj_get_child(s_btn_hue_stby, 0), s_hue.off_on_standby ? "STANDBY OFF: YES" : "STANDBY OFF: NO");
        lv_obj_set_style_border_color(s_btn_hue_stby, lv_color_hex(s_hue.off_on_standby ? LM_GOLD : LM_BORDER), LV_PART_MAIN);
    }
    if (s_lbl_hue_light) {
        char lb[64];
        snprintf(lb, sizeof(lb), "TARGET LIGHT: #%u — %s  (%s)",
                 (unsigned)s_hue.light_id, s_hue.light_name[0] ? s_hue.light_name : "Unnamed",
                 s_hue.api_user[0] ? "PAIRED" : "NOT PAIRED");
        lv_label_set_text(s_lbl_hue_light, lb);
    }
    for (int i = 0; i < HUE_MAX_LIGHTS; i++) {
        if (!s_btn_hue_lights[i]) continue;
        if ((size_t)i < s_hue_light_cnt) {
            char lt[40];
            snprintf(lt, sizeof(lt), "#%u %.18s", (unsigned)s_hue_lights[i].id, s_hue_lights[i].name);
            lv_label_set_text(lv_obj_get_child(s_btn_hue_lights[i], 0), lt);
            bool sel = (s_hue.light_id == s_hue_lights[i].id);
            lv_obj_set_style_bg_color(s_btn_hue_lights[i], lv_color_hex(sel ? LM_GOLD : LM_CARD_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_hue_lights[i], 0), lv_color_hex(sel ? LM_BG : LM_IVORY), LV_PART_MAIN);
            lv_obj_remove_flag(s_btn_hue_lights[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_btn_hue_lights[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_lbl_hue_status) lv_label_set_text(s_lbl_hue_status, s_hue_msg);
}

static void on_hue_ta_focus(lv_event_t *e)
{
    if (s_kb_hue) { lv_keyboard_set_textarea(s_kb_hue, lv_event_get_target(e)); lv_obj_remove_flag(s_kb_hue, LV_OBJ_FLAG_HIDDEN); }
}
static void on_hue_toggle(lv_event_t *e) { (void)e; s_hue.enabled = !s_hue.enabled; wifi_manager_set_lm_hue_cfg(&s_hue); s_hue_last_prog = -1.0f; refresh_hue_pane(); }
static void on_hue_curve(lv_event_t *e)  { s_hue.curve = (uint8_t)(intptr_t)lv_event_get_user_data(e); wifi_manager_set_lm_hue_cfg(&s_hue); s_hue_last_prog = -1.0f; refresh_hue_pane(); }
static void on_hue_stby(lv_event_t *e)   { (void)e; s_hue.off_on_standby = !s_hue.off_on_standby; wifi_manager_set_lm_hue_cfg(&s_hue); refresh_hue_pane(); }
static void on_hue_bri(lv_event_t *e)
{
    int code = (int)(intptr_t)lv_event_get_user_data(e);
    if (code == -1) s_hue.min_bri = (s_hue.min_bri > 25) ? (uint8_t)(s_hue.min_bri - 15) : 10;
    else if (code == 1) s_hue.min_bri = (s_hue.min_bri + 15 < s_hue.max_bri) ? (uint8_t)(s_hue.min_bri + 15) : (uint8_t)(s_hue.max_bri - 15);
    else if (code == -2) s_hue.max_bri = (s_hue.max_bri > s_hue.min_bri + 30) ? (uint8_t)(s_hue.max_bri - 20) : (uint8_t)(s_hue.min_bri + 20);
    else if (code == 2) s_hue.max_bri = (s_hue.max_bri < 234) ? (uint8_t)(s_hue.max_bri + 20) : 254;
    wifi_manager_set_lm_hue_cfg(&s_hue);
    refresh_hue_pane();
}
static void on_hue_light_step(lv_event_t *e)
{
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    int nid = (int)s_hue.light_id + d;
    if (nid < 1) nid = 1;
    if (nid > 64) nid = 64;
    s_hue.light_id = (uint8_t)nid;
    snprintf(s_hue.light_name, sizeof(s_hue.light_name), "Light %d", nid);
    wifi_manager_set_lm_hue_cfg(&s_hue);
    refresh_hue_pane();
}
static void on_hue_pick_light(lv_event_t *e)
{
    size_t idx = (size_t)(intptr_t)lv_event_get_user_data(e);
    if (idx < s_hue_light_cnt) {
        s_hue.light_id = s_hue_lights[idx].id;
        snprintf(s_hue.light_name, sizeof(s_hue.light_name), "%s", s_hue_lights[idx].name);
        wifi_manager_set_lm_hue_cfg(&s_hue);
        refresh_hue_pane();
    }
}
static void on_hue_action(lv_event_t *e)
{
    hue_op_t op = (hue_op_t)(intptr_t)lv_event_get_user_data(e);
    if (s_kb_hue) lv_obj_add_flag(s_kb_hue, LV_OBJ_FLAG_HIDDEN);
    if (s_ta_hue_ip) snprintf(s_hue.bridge_ip, sizeof(s_hue.bridge_ip), "%s", lv_textarea_get_text(s_ta_hue_ip));
    wifi_manager_set_lm_hue_cfg(&s_hue);
    hue_cmd_t c = { .op = op, .cfg = s_hue };
    if (op == HUE_OP_PAIR) snprintf(s_hue_msg, sizeof(s_hue_msg), "Pairing with Hue Bridge at %.32s...", s_hue.bridge_ip);
    else if (op == HUE_OP_SCAN) snprintf(s_hue_msg, sizeof(s_hue_msg), "Scanning lights on Hue Bridge...");
    else if (op == HUE_OP_TEST_RAMP) snprintf(s_hue_msg, sizeof(s_hue_msg), "Previewing thermal ramp (cold -> ready) on Light #%u...", (unsigned)s_hue.light_id);
    refresh_hue_pane();
    dispatch_hue(&c);
}

static void build_hue_pane(lv_obj_t *pane)
{
    lv_obj_t *card = make_card(pane, 8, 4, 1008, 472);
    lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);

    lv_obj_t *h = lv_label_create(card);
    lv_label_set_text(h, "PHILIPS HUE THERMAL RAMP  //  BRIGHTNESS & COLOR FOLLOW BOILER TEMP");
    lv_obj_set_pos(h, 0, 0);
    lv_obj_set_style_text_color(h, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(h, &lv_font_montserrat_16, LV_PART_MAIN);

    s_btn_hue_en = make_btn(card, "HUE THERMAL RAMP: OFF", 260, 42, LM_CARD_ALT, LM_GOLD, LM_IVORY,
                            &lv_font_montserrat_14, on_hue_toggle, NULL);
    lv_obj_set_pos(s_btn_hue_en, 0, 32);

    s_btn_hue_stby = make_btn(card, "STANDBY OFF: YES", 190, 42, LM_CARD_ALT, LM_GOLD, LM_IVORY,
                              &lv_font_montserrat_12, on_hue_stby, NULL);
    lv_obj_set_pos(s_btn_hue_stby, 274, 32);

    lv_obj_t *bt = make_btn(card, LV_SYMBOL_PLAY " TEST RAMP (0->100%)", 230, 42, LM_GOLD, LM_GOLD, LM_BG,
                            &lv_font_montserrat_12, on_hue_action, (void *)(intptr_t)HUE_OP_TEST_RAMP);
    lv_obj_set_pos(bt, 478, 32);

    /* Bridge IP + Pair + Scan */
    lv_obj_t *l1 = lv_label_create(card);
    lv_label_set_text(l1, "Philips Hue Bridge IP (press round Link button on Bridge before tapping PAIR)");
    lv_obj_set_pos(l1, 0, 86);
    lv_obj_set_style_text_color(l1, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(l1, &lv_font_montserrat_12, LV_PART_MAIN);

    s_ta_hue_ip = lv_textarea_create(card);
    lv_textarea_set_one_line(s_ta_hue_ip, true);
    lv_obj_set_pos(s_ta_hue_ip, 0, 104);
    lv_obj_set_size(s_ta_hue_ip, 360, 40);
    lv_textarea_set_text(s_ta_hue_ip, s_hue.bridge_ip);
    lv_obj_add_event_cb(s_ta_hue_ip, on_hue_ta_focus, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *bp = make_btn(card, "1. PAIR HUE BRIDGE", 196, 40, LM_CARD_ALT, LM_EMERALD, LM_EMERALD,
                            &lv_font_montserrat_12, on_hue_action, (void *)(intptr_t)HUE_OP_PAIR);
    lv_obj_set_pos(bp, 374, 104);

    lv_obj_t *bs = make_btn(card, "2. SCAN LIGHTS", 180, 40, LM_CARD_ALT, LM_STEAM_COL, LM_STEAM_COL,
                            &lv_font_montserrat_12, on_hue_action, (void *)(intptr_t)HUE_OP_SCAN);
    lv_obj_set_pos(bs, 584, 104);

    lv_obj_t *bm = make_btn(card, "ID -", 68, 40, LM_CARD_ALT, LM_BORDER, LM_IVORY,
                            &lv_font_montserrat_12, on_hue_light_step, (void *)(intptr_t)-1);
    lv_obj_set_pos(bm, 778, 104);
    lv_obj_t *bpl = make_btn(card, "ID +", 68, 40, LM_CARD_ALT, LM_GOLD, LM_GOLD,
                             &lv_font_montserrat_12, on_hue_light_step, (void *)(intptr_t)1);
    lv_obj_set_pos(bpl, 856, 104);

    /* Color Curve Picker */
    lv_obj_t *lc = lv_label_create(card);
    lv_label_set_text(lc, "THERMAL COLOR & INTENSITY CURVE");
    lv_obj_set_pos(lc, 0, 158);
    lv_obj_set_style_text_color(lc, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(lc, &lv_font_montserrat_12, LV_PART_MAIN);

    static const char *CN[3] = { "ESPRESSO DAWN (Blue -> Amber -> Gold)", "FIERY HEARTH (Red -> Orange -> White)", "WARM WHITE (2000K -> 4200K)" };
    for (int i = 0; i < 3; i++) {
        s_btn_hue_curves[i] = make_btn(card, CN[i], 314, 40, LM_CARD_ALT, LM_GOLD, LM_IVORY,
                                       &lv_font_montserrat_12, on_hue_curve, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_hue_curves[i], i * 326, 178);
    }

    /* Brightness Min / Max Row */
    lv_obj_t *b1 = make_btn(card, "MIN -", 88, 36, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_hue_bri, (void *)(intptr_t)-1);
    lv_obj_set_pos(b1, 0, 232);
    lv_obj_t *b2 = make_btn(card, "MIN +", 88, 36, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_hue_bri, (void *)(intptr_t)1);
    lv_obj_set_pos(b2, 96, 232);

    s_lbl_hue_bri = lv_label_create(card);
    lv_obj_set_pos(s_lbl_hue_bri, 210, 240);
    lv_obj_set_style_text_color(s_lbl_hue_bri, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hue_bri, &lv_font_montserrat_16, LV_PART_MAIN);

    lv_obj_t *b3 = make_btn(card, "MAX -", 88, 36, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_hue_bri, (void *)(intptr_t)-2);
    lv_obj_set_pos(b3, 470, 232);
    lv_obj_t *b4 = make_btn(card, "MAX +", 88, 36, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_hue_bri, (void *)(intptr_t)2);
    lv_obj_set_pos(b4, 566, 232);

    /* Active Light & Scanned Lights Grid */
    s_lbl_hue_light = lv_label_create(card);
    lv_obj_set_pos(s_lbl_hue_light, 0, 282);
    lv_obj_set_style_text_color(s_lbl_hue_light, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hue_light, &lv_font_montserrat_14, LV_PART_MAIN);

    for (int i = 0; i < HUE_MAX_LIGHTS; i++) {
        s_btn_hue_lights[i] = make_btn(card, "Light", 232, 38, LM_CARD_ALT, LM_BORDER, LM_IVORY,
                                       &lv_font_montserrat_12, on_hue_pick_light, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_hue_lights[i], (i % 4) * 244, 308 + (i / 4) * 44);
        lv_obj_add_flag(s_btn_hue_lights[i], LV_OBJ_FLAG_HIDDEN);
    }

    s_lbl_hue_status = lv_label_create(card);
    lv_obj_set_pos(s_lbl_hue_status, 0, 410);
    lv_obj_set_width(s_lbl_hue_status, 960);
    lv_obj_set_style_text_color(s_lbl_hue_status, lv_color_hex(LM_EMERALD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hue_status, &lv_font_montserrat_14, LV_PART_MAIN);

    s_kb_hue = lv_keyboard_create(card);
    lv_obj_set_size(s_kb_hue, 974, 200);
    lv_obj_align(s_kb_hue, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb_hue, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb_hue, on_kb_hide, LV_EVENT_ALL, NULL);

    refresh_hue_pane();
}

static void build_schedule_pane(lv_obj_t *pane)
{
    lv_obj_t *card = make_card(pane, 8, 4, 1008, 472);
    lv_obj_set_style_pad_all(card, 20, LV_PART_MAIN);

    lv_obj_t *h = lv_label_create(card);
    lv_label_set_text(h, "WEEKLY AUTO-WAKE & SMART STANDBY SCHEDULE");
    lv_obj_set_pos(h, 0, 0);
    lv_obj_set_style_text_color(h, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(h, &lv_font_montserrat_18, LV_PART_MAIN);

    s_btn_sc_en = make_btn(card, "AUTO SCHEDULE: ENABLED", 280, 46, LM_EMERALD, LM_EMERALD, LM_BG, &lv_font_montserrat_14, on_sc_toggle, NULL);
    lv_obj_set_pos(s_btn_sc_en, 0, 38);

    lv_obj_t *dh = lv_label_create(card);
    lv_label_set_text(dh, "ACTIVE DAYS OF WEEK");
    lv_obj_set_pos(dh, 0, 104);
    lv_obj_set_style_text_color(dh, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(dh, &lv_font_montserrat_12, LV_PART_MAIN);

    for (int d = 0; d < 7; d++) {
        s_btn_sc_days[d] = make_btn(card, DAY_FULL[d], 124, 52, LM_CARD_ALT, LM_GOLD, LM_IVORY,
                                    &lv_font_montserrat_14, on_sc_day, (void *)(intptr_t)d);
        lv_obj_set_pos(s_btn_sc_days[d], d * 136, 128);
    }

    /* Wake-Up Time Box */
    lv_obj_t *wb = make_card(card, 0, 204, 306, 134);
    lv_obj_set_style_bg_color(wb, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_t *wl = lv_label_create(wb);
    lv_label_set_text(wl, "AUTO WAKE-UP (PREHEAT)");
    lv_obj_set_style_text_color(wl, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(wl, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_sc_wake = lv_label_create(wb);
    lv_obj_set_pos(s_lbl_sc_wake, 92, 28);
    lv_obj_set_style_text_color(s_lbl_sc_wake, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sc_wake, &lv_font_montserrat_26, LV_PART_MAIN);

    lv_obj_t *b;
    b = make_btn(wb, "-15 min", 124, 38, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_sc_wake, (void *)(intptr_t)-15);
    lv_obj_set_pos(b, 0, 70);
    b = make_btn(wb, "+15 min", 124, 38, LM_CARD_ALT, LM_GOLD, LM_GOLD, &lv_font_montserrat_12, on_sc_wake, (void *)(intptr_t)15);
    lv_obj_set_pos(b, 152, 70);

    /* Sleep Time Box */
    lv_obj_t *sb = make_card(card, 326, 204, 306, 134);
    lv_obj_set_style_bg_color(sb, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_t *sl = lv_label_create(sb);
    lv_label_set_text(sl, "AUTO STANDBY / SLEEP");
    lv_obj_set_style_text_color(sl, lv_color_hex(LM_STEAM_COL), LV_PART_MAIN);
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_sc_sleep = lv_label_create(sb);
    lv_obj_set_pos(s_lbl_sc_sleep, 92, 28);
    lv_obj_set_style_text_color(s_lbl_sc_sleep, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sc_sleep, &lv_font_montserrat_26, LV_PART_MAIN);

    b = make_btn(sb, "-15 min", 124, 38, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_sc_sleep, (void *)(intptr_t)-15);
    lv_obj_set_pos(b, 0, 70);
    b = make_btn(sb, "+15 min", 124, 38, LM_CARD_ALT, LM_STEAM_COL, LM_STEAM_COL, &lv_font_montserrat_12, on_sc_sleep, (void *)(intptr_t)15);
    lv_obj_set_pos(b, 152, 70);

    /* Smart Standby Box */
    lv_obj_t *stb = make_card(card, 652, 204, 306, 134);
    lv_obj_set_style_bg_color(stb, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_t *stl = lv_label_create(stb);
    lv_label_set_text(stl, "SMART STANDBY IDLE");
    lv_obj_set_style_text_color(stl, lv_color_hex(LM_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(stl, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_sc_stby = lv_label_create(stb);
    lv_obj_set_pos(s_lbl_sc_stby, 88, 28);
    lv_obj_set_style_text_color(s_lbl_sc_stby, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sc_stby, &lv_font_montserrat_24, LV_PART_MAIN);

    b = make_btn(stb, "CYCLE TIMEOUT", 276, 38, LM_CARD_ALT, LM_BORDER, LM_IVORY, &lv_font_montserrat_12, on_sc_stby, NULL);
    lv_obj_set_pos(b, 0, 70);

    b = make_btn(card, LV_SYMBOL_UPLOAD "  SAVE & PUSH SCHEDULE TO MACHINE", 420, 52, LM_GOLD, LM_GOLD, LM_BG, &lv_font_montserrat_14, on_sc_push, NULL);
    lv_obj_set_pos(b, 0, 362);

    s_lbl_sc_msg = lv_label_create(card);
    lv_obj_set_pos(s_lbl_sc_msg, 444, 378);
    lv_obj_set_style_text_color(s_lbl_sc_msg, lv_color_hex(LM_EMERALD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_sc_msg, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_sc_msg, "Tip: Set wake-up 15 min before your first espresso!");

    refresh_schedule_editor();
}

static void on_toggle_guide_en(lv_event_t *e)
{
    (void)e;
    s_hue.guide_enabled = !s_hue.guide_enabled;
    wifi_manager_set_lm_hue_cfg(&s_hue);
    update_guide_tab_visibility();
    if (s_btn_guide_en) {
        lv_label_set_text(lv_obj_get_child(s_btn_guide_en, 0), s_hue.guide_enabled ? "GUIDE: ON" : "GUIDE: OFF");
        lv_obj_set_style_bg_color(s_btn_guide_en, lv_color_hex(s_hue.guide_enabled ? LM_EMERALD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_guide_en, 0), lv_color_hex(s_hue.guide_enabled ? LM_BG : LM_IVORY), LV_PART_MAIN);
    }
}

static void build_setup_pane(lv_obj_t *pane)
{
    lv_obj_t *card = make_card(pane, 8, 4, 1008, 472);
    lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);

    lv_obj_t *h = lv_label_create(card);
    lv_label_set_text(h, "LA MARZOCCO HOME INTEGRATION (NAS BRIDGE OR HOME ASSISTANT)");
    lv_obj_set_pos(h, 0, 0);
    lv_obj_set_style_text_color(h, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(h, &lv_font_montserrat_16, LV_PART_MAIN);

    static const char *MN[3] = { "1. SYNOLOGY NAS BRIDGE (:8144)", "2. HOME ASSISTANT (:8123)", "3. LOCAL DEMO" };
    for (int i = 0; i < 3; i++) {
        s_btn_modes[i] = make_btn(card, MN[i], 308, 38, LM_CARD_ALT, LM_GOLD, LM_IVORY, &lv_font_montserrat_12, on_mode_pick, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_modes[i], i * 324, 30);
    }

    lv_obj_t *l1 = lv_label_create(card); lv_label_set_text(l1, "Bridge / Home Assistant URL"); lv_obj_set_pos(l1, 0, 78);
    lv_obj_set_style_text_color(l1, lv_color_hex(LM_MUTED), LV_PART_MAIN); lv_obj_set_style_text_font(l1, &lv_font_montserrat_12, LV_PART_MAIN);
    s_ta_url = lv_textarea_create(card); lv_textarea_set_one_line(s_ta_url, true);
    lv_obj_set_pos(s_ta_url, 0, 96); lv_obj_set_size(s_ta_url, 520, 40);
    lv_textarea_set_text(s_ta_url, s_cfg.url);
    lv_obj_add_event_cb(s_ta_url, on_setup_ta_focus, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *l2 = lv_label_create(card); lv_label_set_text(l2, "HA Entity Prefix (e.g. linea_micra)"); lv_obj_set_pos(l2, 540, 78);
    lv_obj_set_style_text_color(l2, lv_color_hex(LM_MUTED), LV_PART_MAIN); lv_obj_set_style_text_font(l2, &lv_font_montserrat_12, LV_PART_MAIN);
    s_ta_pfx = lv_textarea_create(card); lv_textarea_set_one_line(s_ta_pfx, true);
    lv_obj_set_pos(s_ta_pfx, 540, 96); lv_obj_set_size(s_ta_pfx, 434, 40);
    lv_textarea_set_text(s_ta_pfx, s_cfg.ha_prefix);
    lv_obj_add_event_cb(s_ta_pfx, on_setup_ta_focus, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *l3 = lv_label_create(card); lv_label_set_text(l3, "API Token (Optional for NAS Bridge; Long-Lived Token for Home Assistant)"); lv_obj_set_pos(l3, 0, 144);
    lv_obj_set_style_text_color(l3, lv_color_hex(LM_MUTED), LV_PART_MAIN); lv_obj_set_style_text_font(l3, &lv_font_montserrat_12, LV_PART_MAIN);
    s_ta_tok = lv_textarea_create(card); lv_textarea_set_one_line(s_ta_tok, true); lv_textarea_set_password_mode(s_ta_tok, true);
    lv_obj_set_pos(s_ta_tok, 0, 162); lv_obj_set_size(s_ta_tok, 480, 40);
    lv_textarea_set_placeholder_text(s_ta_tok, s_cfg.token[0] ? "(Token saved in NVS)" : "Leave empty for open LAN NAS bridge");
    lv_obj_add_event_cb(s_ta_tok, on_setup_ta_focus, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *bs = make_btn(card, LV_SYMBOL_OK " SAVE", 118, 42, LM_GOLD, LM_GOLD, LM_BG, &lv_font_montserrat_12, on_setup_save, NULL);
    lv_obj_set_pos(bs, 492, 161);
    lv_obj_t *bd = make_btn(card, "DIAG", 86, 42, LM_CARD_ALT, LM_STEAM_COL, LM_STEAM_COL, &lv_font_montserrat_12, on_run_diag, NULL);
    lv_obj_set_pos(bd, 618, 161);
    lv_obj_t *br = make_btn(card, "RECONN", 96, 42, LM_CARD_ALT, LM_EMERALD, LM_EMERALD, &lv_font_montserrat_12, on_bridge_reconnect, NULL);
    lv_obj_set_pos(br, 712, 161);
    s_btn_guide_en = make_btn(card, s_hue.guide_enabled ? "GUIDE: ON" : "GUIDE: OFF", 156, 42,
                              s_hue.guide_enabled ? LM_EMERALD : LM_CARD_ALT, LM_GOLD,
                              s_hue.guide_enabled ? LM_BG : LM_IVORY, &lv_font_montserrat_12, on_toggle_guide_en, NULL);
    lv_obj_set_pos(s_btn_guide_en, 816, 161);

    wifi_mgr_status_t ws = { 0 };
    wifi_manager_get_status(&ws);
    s_lbl_set_msg = lv_label_create(card);
    lv_obj_set_pos(s_lbl_set_msg, 0, 210);
    lv_obj_set_width(s_lbl_set_msg, 974);
    lv_label_set_long_mode(s_lbl_set_msg, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_set_msg, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_set_msg, &lv_font_montserrat_12, LV_PART_MAIN);
    char guide[192];
    snprintf(guide, sizeof(guide),
             "Web Setup: http://%s/  |  Phone Barcode Scanner: http://%s/coffee-scan",
             ws.ip_str[0] ? ws.ip_str : "<ESP-IP>", ws.ip_str[0] ? ws.ip_str : "<ESP-IP>");
    lv_label_set_text(s_lbl_set_msg, guide);

    /* Live Diagnostics Console Card */
    lv_obj_t *dcard = make_card(card, 0, 234, 974, 206);
    lv_obj_set_style_bg_color(dcard, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(dcard, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_pad_all(dcard, 12, LV_PART_MAIN);

    s_lbl_diag_box = lv_label_create(dcard);
    lv_obj_set_pos(s_lbl_diag_box, 0, 0);
    lv_obj_set_width(s_lbl_diag_box, 946);
    lv_label_set_long_mode(s_lbl_diag_box, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_lbl_diag_box, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_diag_box, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(s_lbl_diag_box, 5, LV_PART_MAIN);

    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    format_diag_report_locked(&s_cfg);
    lv_label_set_text(s_lbl_diag_box, s_diag.diag_report);
    xSemaphoreGive(s_mux);

    s_kb_setup = lv_keyboard_create(card);
    lv_obj_set_size(s_kb_setup, 974, 200);
    lv_obj_align(s_kb_setup, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb_setup, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb_setup, on_kb_hide, LV_EVENT_ALL, NULL);

    refresh_setup_modes();
    lm_cmd_t c = { .type = LM_CMD_DIAG };
    dispatch_cmd(&c);
}

static void switch_tab(lm_tab_t t)
{
    if (t == LM_TAB_GUIDE && !s_hue.guide_enabled) t = LM_TAB_STATUS;
    s_tab = t;
    for (int i = 0; i < LM_TAB_COUNT; i++) {
        if (s_btn_tabs[i]) {
            bool act = (i == (int)t);
            lv_obj_set_style_bg_color(s_btn_tabs[i], lv_color_hex(act ? LM_GOLD : LM_CARD_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_tabs[i], 0), lv_color_hex(act ? LM_BG : LM_IVORY), LV_PART_MAIN);
        }
    }
    if (!s_pane_host) return;
    lv_obj_clean(s_pane_host);
    clear_pane_ptrs();
    s_prev_gen = 0xFFFFFFFFU;

    switch (t) {
    case LM_TAB_STATUS:   build_status_pane(s_pane_host); break;
    case LM_TAB_PRESETS:  build_presets_pane(s_pane_host); break;
    case LM_TAB_SCHEDULE: build_schedule_pane(s_pane_host); break;
    case LM_TAB_GUIDE:    build_guide_pane(s_pane_host); break;
    case LM_TAB_HUE:      build_hue_pane(s_pane_host); break;
    case LM_TAB_SETUP:    build_setup_pane(s_pane_host); break;
    default: break;
    }
}

/* -------------------- Live Polling, 25FPS Shot Timer, Barcode Auto-Apply & Hue Ramp -------------------- */

static void lm_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t now = now_ms();

    /* 1. Check if phone scanned a coffee bag barcode (/coffee-scan -> auto-apply preset!) */
    uint8_t scan_pidx = 0;
    char scan_bean[28] = "", scan_code[24] = "";
    if (wifi_manager_pop_lm_scan(&scan_pidx, scan_bean, sizeof(scan_bean), scan_code, sizeof(scan_code))) {
        if (scan_pidx < LM_PRESET_COUNT) {
            s_active_preset = (int)scan_pidx;
            lm_cmd_t c = { .type = LM_CMD_SETTINGS, .preset = s_presets[scan_pidx] };
            dispatch_cmd(&c);
            ensure_mux();
            xSemaphoreTake(s_mux, portMAX_DELAY);
            snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                     "SCANNED: %.24s -> %.18s (%.1f°C)!", scan_bean, s_presets[scan_pidx].name, s_presets[scan_pidx].coffee_target_c);
            s_state_gen++;
            xSemaphoreGive(s_mux);
            if (s_lbl_scan_hint) lv_label_set_text(s_lbl_scan_hint, s_st.status_msg);
        }
    }

    /* 2. Accelerated polling (500ms while shot is running, 3000ms idle) */
    uint32_t poll_period = s_auto_brew_active ? 500U : 3000U;
    bool in_holdoff = (s_write_holdoff_until_ms > 0 && (int32_t)(now - s_write_holdoff_until_ms) < 0);
    if (s_cfg.mode != 2 && wifi_manager_is_connected() && !s_net_busy && !in_holdoff && (now - s_last_poll_ms) >= poll_period) {
        s_last_poll_ms = now;
        lm_cmd_t c = { .type = LM_CMD_POLL };
        dispatch_cmd(&c);
    }

    /* Gentle demo temperature ramp ONLY in explicit Local Demo mode (mode == 2) */
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_cfg.mode == 2) {
        float tgt = s_st.power_on ? s_st.coffee_target_c : 28.0f;
        float diff = tgt - s_st.coffee_temp_c;
        if (fabsf(diff) > 0.05f) {
            s_st.coffee_temp_c += diff * 0.06f;
            s_state_gen++;
        }
        float stgt = (s_st.power_on && s_st.steam_on) ? (120.0f + (float)s_st.steam_level * 3.0f) : 28.0f;
        s_st.steam_temp_c += (stgt - s_st.steam_temp_c) * 0.05f;
    }
    lm_state_t st = s_st;
    lm_schedule_t sc = s_sched;
    uint32_t gen = s_state_gen;
    char diag_copy[512];
    snprintf(diag_copy, sizeof(diag_copy), "%s", s_diag.diag_report);
    xSemaphoreGive(s_mux);

    /* 3. Buttery-smooth 25 FPS interpolated Shot Timer (live during auto brew or manual stopwatch!) */
    if (st.brewing) {
        if (!s_auto_brew_active) {
            s_auto_brew_active = true;
            uint32_t seed_ms = (st.shot_timer_s > 0.05f && st.shot_timer_s < 120.0f)
                                   ? (uint32_t)(st.shot_timer_s * 1000.0f) : 0U;
            s_auto_brew_start_ms = now - seed_ms;
        }
        s_last_shot_final_s = (float)(now - s_auto_brew_start_ms) / 1000.0f;
        s_last_shot_hold_until_ms = now + 15000U;
    } else if (s_auto_brew_active) {
        s_auto_brew_active = false;
        s_last_shot_hold_until_ms = now + 15000U;
    }

    if (s_sw_running) s_sw_elapsed_s = (float)(now - s_sw_start_ms) / 1000.0f;

    bool shot_active = s_auto_brew_active || s_sw_running;
    float disp_shot = 0.0f;
    if (s_auto_brew_active) disp_shot = s_last_shot_final_s;
    else if (s_sw_running || s_sw_elapsed_s > 0.01f) disp_shot = s_sw_elapsed_s;
    else if (s_last_shot_hold_until_ms > 0 && (int32_t)(now - s_last_shot_hold_until_ms) < 0) disp_shot = s_last_shot_final_s;

    /* Reset Backflush arming after 4s */
    if (s_bf_arm_ms > 0 && (now - s_bf_arm_ms) >= 4000U) {
        s_bf_arm_ms = 0;
        if (s_btn_backflush) {
            lv_label_set_text(lv_obj_get_child(s_btn_backflush, 0), "BACKFLUSH");
            lv_obj_set_style_bg_color(s_btn_backflush, lv_color_hex(LM_CARD_ALT), LV_PART_MAIN);
        }
    }

    /* Update top live status pill */
    bool boiler_ready = st.power_on && (strcasecmp(st.boiler_status, "Ready") == 0 ||
                                        (st.boiler_status[0] == '\0' && fabsf(st.coffee_temp_c - st.coffee_target_c) <= 0.8f));
    bool boiler_heating = st.power_on && (strcasecmp(st.boiler_status, "HeatingUp") == 0 ||
                                          (!boiler_ready && (st.live_connected || s_cfg.mode == 2)));

    /* 4. Philips Hue Automatic Thermal Ramp (slowly raises brightness & shifts color as boiler heats!) */
    if (s_hue.enabled && s_hue.api_user[0] && s_hue.bridge_ip[0] && !s_hue_busy &&
        (st.live_connected || s_cfg.mode == 2) && (now - s_hue_last_push_ms) >= 3500U) {
        bool want_on = st.power_on || !s_hue.off_on_standby;
        float prog = 0.0f;
        if (st.power_on) {
            if (boiler_ready) {
                prog = 1.0f;
                s_heat_start_ms = 0;
            } else if (!st.temp_is_estimated) {
                float denom = (st.coffee_target_c > 30.0f) ? (st.coffee_target_c - 25.0f) : 68.0f;
                prog = (st.coffee_temp_c - 25.0f) / denom;
            } else {
                if (s_heat_start_ms == 0) s_heat_start_ms = now;
                prog = (float)(now - s_heat_start_ms) / 420000.0f; /* smooth 7-min warm-up curve */
                if (prog > 0.92f) prog = 0.92f;
            }
            if (prog < 0.0f) prog = 0.0f;
            if (prog > 1.0f) prog = 1.0f;
        } else {
            s_heat_start_ms = 0;
        }

        if (s_hue_last_prog < 0.0f || want_on != s_hue_last_on || fabsf(prog - s_hue_last_prog) >= 0.03f) {
            s_hue_last_push_ms = now;
            s_hue_last_prog = prog;
            s_hue_last_on = want_on;
            hue_cmd_t hc = {
                .op = HUE_OP_THERMAL,
                .cfg = s_hue,
                .turn_on = want_on,
                .prog = prog,
                .trans_ds = 25, /* 2.5s silky Hue bulb transition */
            };
            dispatch_hue(&hc);
        }
    }

    if (s_lbl_model) lv_label_set_text(s_lbl_model, st.model);
    if (s_lbl_state_pill && s_dot_state) {
        char sp[44];
        uint32_t col = LM_MUTED;
        if (s_cfg.mode != 2 && !st.live_connected) {
            snprintf(sp, sizeof(sp), st.bridge_reachable ? "BRIDGE: NO CLOUD" : "OFFLINE");
            col = LM_ROSSO;
        } else if (st.brewing) {
            snprintf(sp, sizeof(sp), "BREWING %.2fs", disp_shot);
            col = LM_ROSSO;
        } else if (!st.power_on) {
            snprintf(sp, sizeof(sp), st.live_connected ? "STANDBY" : "DEMO • STANDBY");
            col = LM_MUTED;
        } else if (boiler_ready) {
            snprintf(sp, sizeof(sp), st.live_connected ? "READY • %.1f°C" : "DEMO • %.1f°C", st.coffee_target_c);
            col = st.live_connected ? LM_EMERALD : LM_GOLD;
        } else {
            snprintf(sp, sizeof(sp), "HEATING • %.1f°C", st.temp_is_estimated ? st.coffee_target_c : st.coffee_temp_c);
            col = LM_GOLD;
        }
        lv_label_set_text(s_lbl_state_pill, sp);
        lv_obj_set_style_bg_color(s_dot_state, lv_color_hex(col), LV_PART_MAIN);
    }

    if (s_tab == LM_TAB_SETUP) {
        if (gen != s_prev_gen && s_lbl_diag_box) {
            s_prev_gen = gen;
            lv_label_set_text(s_lbl_diag_box, diag_copy);
        }
        return;
    }
    if (s_tab == LM_TAB_HUE) {
        if (gen != s_prev_gen) {
            s_prev_gen = gen;
            refresh_hue_pane();
        }
        return;
    }

    if (s_tab != LM_TAB_STATUS) return;

    /* Live 25 FPS Shot Timer UI (shows hundredths 00.00 s while active for crisp feedback!) */
    if (s_lbl_shot_s && s_bar_shot && s_lbl_shot_zone) {
        char sb[20];
        if (shot_active) snprintf(sb, sizeof(sb), "%05.2f s", disp_shot);
        else snprintf(sb, sizeof(sb), "%04.1f s", disp_shot);
        lv_label_set_text(s_lbl_shot_s, sb);
        int bval = (int)(disp_shot * 10.0f);
        if (bval > 400) bval = 400;
        lv_bar_set_value(s_bar_shot, bval, LV_ANIM_OFF);
        uint32_t zc = LM_MUTED;
        const char *zt = "IDLE";
        if (disp_shot > 0.05f && disp_shot < 8.0f) { zc = LM_STEAM_COL; zt = "PRE-INFUSION"; }
        else if (disp_shot >= 8.0f && disp_shot < 24.0f) { zc = LM_GOLD; zt = "EXTRACTING"; }
        else if (disp_shot >= 24.0f && disp_shot <= 33.0f) { zc = LM_EMERALD; zt = "SWEET SPOT"; }
        else if (disp_shot > 33.0f) { zc = LM_ROSSO; zt = "OVER-EXTRACT"; }
        lv_label_set_text(s_lbl_shot_zone, zt);
        lv_obj_set_style_text_color(s_lbl_shot_zone, lv_color_hex(zc), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_bar_shot, lv_color_hex(zc), LV_PART_INDICATOR);
    }
    if (s_btn_sw) {
        lv_label_set_text(lv_obj_get_child(s_btn_sw, 0), s_sw_running ? LV_SYMBOL_PAUSE " PAUSE SHOT" : LV_SYMBOL_PLAY " START SHOT");
    }

    /* Update ambient clock once per second */
    static uint32_t s_last_clk = 0;
    if (s_lbl_clock_big && (now - s_last_clk) >= 1000U) {
        s_last_clk = now;
        time_t tv = time(NULL);
        struct tm tmv;
        localtime_r(&tv, &tmv);
        if (tmv.tm_year + 1900 >= 2024) {
            char cb[16];
            strftime(cb, sizeof(cb), "%H:%M", &tmv);
            lv_label_set_text(s_lbl_clock_big, cb);
        } else {
            lv_label_set_text(s_lbl_clock_big, "FIRENZE");
        }
    }

    if (gen == s_prev_gen) return;
    s_prev_gen = gen;

    /* Boiler arc & temperatures */
    if (s_arc_coffee) {
        float arc_t = (st.live_connected && st.temp_is_estimated)
                          ? (boiler_ready ? st.coffee_target_c : (boiler_heating ? (st.coffee_target_c - 4.0f) : 80.0f))
                          : st.coffee_temp_c;
        int v = (int)roundf(arc_t * 10.0f);
        if (v < 800) v = 800;
        if (v > 1000) v = 1000;
        lv_arc_set_value(s_arc_coffee, v);
        lv_obj_set_style_arc_color(s_arc_coffee,
                                   lv_color_hex(!st.power_on ? LM_BORDER : (boiler_ready ? LM_GOLD : LM_ROSSO)),
                                   LV_PART_INDICATOR);
    }
    if (s_lbl_temp_big) {
        char tb[20];
        if (s_cfg.mode != 2 && !st.live_connected) {
            snprintf(tb, sizeof(tb), "--.-°C");
        } else if (st.live_connected && st.temp_is_estimated) {
            if (!st.power_on) snprintf(tb, sizeof(tb), "STBY");
            else if (boiler_ready) snprintf(tb, sizeof(tb), "%.1f°C", st.coffee_target_c);
            else snprintf(tb, sizeof(tb), "HEAT");
        } else {
            snprintf(tb, sizeof(tb), "%.1f°C", st.coffee_temp_c);
        }
        lv_label_set_text(s_lbl_temp_big, tb);
    }
    if (s_lbl_temp_tgt) {
        char tb[24];
        snprintf(tb, sizeof(tb), "TARGET %.1f°C", st.coffee_target_c);
        lv_label_set_text(s_lbl_temp_tgt, tb);
    }
    if (s_lbl_boiler_st) {
        const char *bs = (s_cfg.mode != 2 && !st.live_connected) ? (st.bridge_reachable ? "NO CLOUD" : "OFFLINE")
                         : (!st.power_on ? "STANDBY" : (boiler_ready ? "READY" : "HEATING"));
        uint32_t bc = (s_cfg.mode != 2 && !st.live_connected) ? LM_ROSSO
                      : (!st.power_on ? LM_MUTED : (boiler_ready ? LM_EMERALD : LM_ROSSO));
        lv_label_set_text(s_lbl_boiler_st, bs);
        lv_obj_set_style_text_color(s_lbl_boiler_st, lv_color_hex(bc), LV_PART_MAIN);
    }
    if (s_btn_power) {
        lv_label_set_text(lv_obj_get_child(s_btn_power, 0), st.power_on ? LV_SYMBOL_POWER "  POWER: ON" : LV_SYMBOL_POWER "  STANDBY");
        lv_obj_set_style_bg_color(s_btn_power, lv_color_hex(st.power_on ? LM_EMERALD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_btn_power, lv_color_hex(st.power_on ? LM_EMERALD : LM_ROSSO), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_power, 0), lv_color_hex(st.power_on ? LM_BG : LM_IVORY), LV_PART_MAIN);
    }
    if (s_btn_steam_cyc) {
        char sb[32];
        if (st.steam_on) snprintf(sb, sizeof(sb), "STEAM BOILER: LEVEL %u", (unsigned)st.steam_level);
        else snprintf(sb, sizeof(sb), "STEAM BOILER: OFF");
        lv_label_set_text(lv_obj_get_child(s_btn_steam_cyc, 0), sb);
        lv_obj_set_style_border_color(s_btn_steam_cyc, lv_color_hex(st.steam_on ? LM_STEAM_COL : LM_BORDER), LV_PART_MAIN);
    }
    if (s_lbl_water && s_card_water) {
        lv_label_set_text(s_lbl_water, st.water_ok ? "OK" : "REFILL!");
        lv_obj_set_style_text_color(s_lbl_water, lv_color_hex(st.water_ok ? LM_EMERALD : LM_ROSSO), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_card_water, lv_color_hex(st.water_ok ? LM_BORDER : LM_ROSSO), LV_PART_MAIN);
    }
    if (s_lbl_prebrew) {
        char pb[32];
        if (st.prebrew_mode == 0) snprintf(pb, sizeof(pb), "OFF");
        else snprintf(pb, sizeof(pb), "%.1fs / %.1fs", st.prebrew_on_s, st.prebrew_off_s);
        lv_label_set_text(s_lbl_prebrew, pb);
    }
    if (s_lbl_sched_mini) {
        char ws[8], sm[24];
        fmt_hm(sc.wake_min, ws, sizeof(ws));
        snprintf(sm, sizeof(sm), sc.enabled ? "%s ON" : "OFF", ws);
        lv_label_set_text(s_lbl_sched_mini, sm);
    }
    if (s_lbl_shots_tot) {
        char tb[24];
        snprintf(tb, sizeof(tb), "%u", (unsigned)st.total_coffees);
        lv_label_set_text(s_lbl_shots_tot, tb);
    }
    for (int i = 0; i < 4; i++) {
        if (!s_btn_qpreset[i]) continue;
        bool act = (i == s_active_preset);
        lv_obj_set_style_border_color(s_btn_qpreset[i], lv_color_hex(act ? LM_GOLD : LM_BORDER), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_btn_qpreset[i], lv_color_hex(act ? 0x2C221B : LM_CARD_ALT), LV_PART_MAIN);
    }
    if (s_lbl_steam_temp) {
        char tb[16];
        snprintf(tb, sizeof(tb), st.steam_on ? "%.0f°C" : "OFF", st.steam_temp_c);
        lv_label_set_text(s_lbl_steam_temp, tb);
    }
    for (int i = 0; i < 3; i++) {
        if (!s_steam_segs[i]) continue;
        bool lit = (st.steam_on && (i + 1) <= (int)st.steam_level);
        lv_obj_set_style_bg_color(s_steam_segs[i], lv_color_hex(lit ? LM_STEAM_COL : LM_CARD_ALT), LV_PART_MAIN);
    }
    if (s_btn_sched_tog) {
        lv_label_set_text(lv_obj_get_child(s_btn_sched_tog, 0), sc.enabled ? "AUTO: ON" : "AUTO: OFF");
        lv_obj_set_style_bg_color(s_btn_sched_tog, lv_color_hex(sc.enabled ? LM_EMERALD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_sched_tog, 0), lv_color_hex(sc.enabled ? LM_BG : LM_MUTED), LV_PART_MAIN);
    }
    if (s_lbl_sched_detail) {
        char ws[8], ss[8], ds[36], db[128];
        fmt_hm(sc.wake_min, ws, sizeof(ws));
        fmt_hm(sc.sleep_min, ss, sizeof(ss));
        fmt_days_summary(sc.days_mask, ds, sizeof(ds));
        snprintf(db, sizeof(db),
                 "Wake-Up:  %s   |   Sleep:  %s\n"
                 "Days:  %s\n"
                 "Smart Standby:  %s",
                 ws, ss, ds, sc.smart_standby_min ? (sc.smart_standby_min == 15 ? "15 min" : sc.smart_standby_min == 30 ? "30 min" : sc.smart_standby_min == 45 ? "45 min" : sc.smart_standby_min == 60 ? "60 min" : "90 min") : "OFF");
        lv_label_set_text(s_lbl_sched_detail, db);
    }
    for (int d = 0; d < 7; d++) {
        if (!s_day_dots[d]) continue;
        bool on = sc.enabled && ((sc.days_mask & (1U << d)) != 0);
        lv_obj_set_style_bg_color(s_day_dots[d], lv_color_hex(on ? LM_GOLD : LM_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_day_dots[d], 0), lv_color_hex(on ? LM_BG : LM_MUTED), LV_PART_MAIN);
    }
    if (s_lbl_footer) lv_label_set_text(s_lbl_footer, st.status_msg);
}

/* -------------------- App Lifecycle -------------------- */

static void la_marzocco_open(lv_obj_t *parent)
{
    ensure_mux();
    init_styles();
    load_presets_and_schedule();
    sync_presets_meta_to_web();
    wifi_manager_get_lm_cfg(&s_cfg);
    wifi_manager_get_lm_hue_cfg(&s_hue);
    s_hue_last_prog = -1.0f;
    s_auto_brew_active = false;

    lv_obj_set_layout(parent, LV_LAYOUT_NONE);
    lv_obj_set_style_bg_color(parent, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, LV_PART_MAIN);

    /* Signature La Marzocco Firenze Header Bar */
    lv_obj_t *hdr = make_card(parent, 8, 4, 1008, 48);
    lv_obj_set_style_pad_hor(hdr, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(hdr, 4, LV_PART_MAIN);

    /* Rosso Corsa LM Emblem */
    lv_obj_t *emblem = lv_obj_create(hdr);
    lv_obj_remove_flag(emblem, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(emblem, 0, 2);
    lv_obj_set_size(emblem, 40, 34);
    lv_obj_set_style_bg_color(emblem, lv_color_hex(LM_ROSSO), LV_PART_MAIN);
    lv_obj_set_style_border_color(emblem, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_border_width(emblem, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(emblem, 8, LV_PART_MAIN);
    lv_obj_t *el = lv_label_create(emblem);
    lv_label_set_text(el, "LM");
    lv_obj_set_style_text_color(el, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(el, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_center(el);

    lv_obj_t *brand = lv_label_create(hdr);
    lv_label_set_text(brand, "LA MARZOCCO");
    lv_obj_set_pos(brand, 48, 2);
    lv_obj_set_style_text_color(brand, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(brand, &lv_font_montserrat_16, LV_PART_MAIN);

    s_lbl_model = lv_label_create(hdr);
    lv_label_set_text(s_lbl_model, s_st.model);
    lv_obj_set_pos(s_lbl_model, 48, 22);
    lv_obj_set_style_text_color(s_lbl_model, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_model, &lv_font_montserrat_12, LV_PART_MAIN);

    /* 6 Navigation Tabs (GUIDE tab can be deactivated cleanly in SETUP) */
    static const char *TABS[LM_TAB_COUNT] = { "STATUS", "PRESETS", "SCHED", "GUIDE", "HUE", "SETUP" };
    for (int i = 0; i < LM_TAB_COUNT; i++) {
        s_btn_tabs[i] = make_btn(hdr, TABS[i], 82, 34, LM_CARD_ALT, LM_GOLD, LM_IVORY,
                                 &lv_font_montserrat_12, on_tab_click, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_tabs[i], 196 + i * 86, 2);
    }
    update_guide_tab_visibility();

    /* Right Live Machine Status Pill */
    lv_obj_t *pill = lv_obj_create(hdr);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(pill, 214, 34);
    lv_obj_align(pill, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(LM_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(pill, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_border_width(pill, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(pill, 17, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(pill, 12, LV_PART_MAIN);

    s_dot_state = lv_obj_create(pill);
    lv_obj_remove_flag(s_dot_state, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_dot_state, 10, 10);
    lv_obj_align(s_dot_state, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(s_dot_state, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_dot_state, lv_color_hex(LM_GOLD), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_dot_state, 0, LV_PART_MAIN);

    s_lbl_state_pill = lv_label_create(pill);
    lv_label_set_text(s_lbl_state_pill, "CONNECTING...");
    lv_obj_align(s_lbl_state_pill, LV_ALIGN_LEFT_MID, 18, 0);
    lv_obj_set_style_text_color(s_lbl_state_pill, lv_color_hex(LM_IVORY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_state_pill, &lv_font_montserrat_12, LV_PART_MAIN);

    s_pane_host = lv_obj_create(parent);
    lv_obj_remove_flag(s_pane_host, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_pane_host, 0, 56);
    lv_obj_set_size(s_pane_host, UI_SCREEN_WIDTH, UI_CONTENT_HEIGHT - 56);
    lv_obj_set_style_bg_opa(s_pane_host, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_pane_host, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_pane_host, 0, LV_PART_MAIN);

    s_last_poll_ms = 0;
    switch_tab(LM_TAB_STATUS);
    s_timer = lv_timer_create(lm_timer_cb, 40, NULL); /* 25 FPS smooth shot timer */
}

static void la_marzocco_close(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_pane_host = s_dot_state = s_lbl_state_pill = s_lbl_model = NULL;
    memset(s_btn_tabs, 0, sizeof(s_btn_tabs));
    clear_pane_ptrs();
    if (s_guide_fb) {
        free(s_guide_fb);
        s_guide_fb = NULL;
    }
}

static const app_desc_t s_desc = {
    .id = APP_ID_LA_MARZOCCO,
    .title = "La Marzocco",
    .subtitle = "Live espresso telemetry, bean presets & schedule",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_CHARGE,
    .accent_hex = UI_ACCENT_LM,
    .on_open = la_marzocco_open,
    .on_close = la_marzocco_close,
};

const app_desc_t *app_la_marzocco_desc(void)
{
    return &s_desc;
}
