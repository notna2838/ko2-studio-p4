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
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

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
    LM_TAB_SETUP,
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
static lm_state_t s_st;
static lm_diag_t s_diag;
static lm_preset_t s_presets[LM_PRESET_COUNT];
static lm_schedule_t s_sched;
static bool s_data_loaded = false;
static int s_active_preset = 1;
static int s_edit_preset = 1;

static volatile bool s_net_busy = false;
static uint32_t s_state_gen = 0;
static uint32_t s_prev_gen = 0xFFFFFFFFU;
static uint32_t s_last_poll_ms = 0;
static uint32_t s_write_holdoff_until_ms = 0;

/* Manual barista stopwatch (works alongside auto brew detection) */
static bool s_sw_running = false;
static uint32_t s_sw_start_ms = 0;
static float s_sw_elapsed_s = 0.0f;
static uint32_t s_bf_arm_ms = 0;

/* LVGL UI handles */
static lm_tab_t s_tab = LM_TAB_STATUS;
static lv_obj_t *s_pane_host = NULL;
static lv_obj_t *s_btn_tabs[4];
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
    s_ta_url = s_ta_tok = s_ta_pfx = s_lbl_set_msg = s_lbl_diag_box = s_kb_setup = NULL;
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
    esp_http_client_config_t cfg = {
        .url = url,
        .method = (strcmp(method, "POST") == 0) ? HTTP_METHOD_POST : HTTP_METHOD_GET,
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
    lv_obj_set_style_text_color(s_lbl_p_msg, lv_color_hex(LM_EMERALD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_p_msg, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_p_msg, "Presets persist permanently in ESP32 NVS across reboots.");

    s_kb_preset = lv_keyboard_create(right);
    lv_obj_set_size(s_kb_preset, 580, 210);
    lv_obj_align(s_kb_preset, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb_preset, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb_preset, on_kb_hide, LV_EVENT_ALL, NULL);

    refresh_preset_editor();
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

    lv_obj_t *bs = make_btn(card, LV_SYMBOL_OK " SAVE", 140, 42, LM_GOLD, LM_GOLD, LM_BG, &lv_font_montserrat_12, on_setup_save, NULL);
    lv_obj_set_pos(bs, 494, 161);
    lv_obj_t *bd = make_btn(card, LV_SYMBOL_REFRESH " DIAGNOSTICS", 168, 42, LM_CARD_ALT, LM_STEAM_COL, LM_STEAM_COL, &lv_font_montserrat_12, on_run_diag, NULL);
    lv_obj_set_pos(bd, 646, 161);
    lv_obj_t *br = make_btn(card, "RECONNECT", 148, 42, LM_CARD_ALT, LM_EMERALD, LM_EMERALD, &lv_font_montserrat_12, on_bridge_reconnect, NULL);
    lv_obj_set_pos(br, 826, 161);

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
             "Web Setup: http://%s/  |  Phone app stays connected safely (separate Cloud InstallationKey)",
             ws.ip_str[0] ? ws.ip_str : "<ESP-IP>");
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
    s_tab = t;
    for (int i = 0; i < 4; i++) {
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
    case LM_TAB_SETUP:    build_setup_pane(s_pane_host); break;
    }
}

/* -------------------- Live Polling & Smooth UI Refresh -------------------- */

static void lm_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t now = now_ms();

    /* Auto-poll machine status every 3s while app is active (respecting post-write holdoff) */
    bool in_holdoff = (s_write_holdoff_until_ms > 0 && (int32_t)(now - s_write_holdoff_until_ms) < 0);
    if (s_cfg.mode != 2 && wifi_manager_is_connected() && !s_net_busy && !in_holdoff && (now - s_last_poll_ms) >= 3000U) {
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
            s_st.coffee_temp_c += diff * 0.12f;
            s_state_gen++;
        }
        float stgt = (s_st.power_on && s_st.steam_on) ? (120.0f + (float)s_st.steam_level * 3.0f) : 28.0f;
        s_st.steam_temp_c += (stgt - s_st.steam_temp_c) * 0.10f;
    }
    lm_state_t st = s_st;
    lm_schedule_t sc = s_sched;
    uint32_t gen = s_state_gen;
    char diag_copy[512];
    snprintf(diag_copy, sizeof(diag_copy), "%s", s_diag.diag_report);
    xSemaphoreGive(s_mux);

    /* Update live stopwatch */
    if (s_sw_running) s_sw_elapsed_s = (float)(now - s_sw_start_ms) / 1000.0f;
    float disp_shot = st.brewing ? ((st.shot_timer_s > 0.1f) ? st.shot_timer_s : s_sw_elapsed_s) : s_sw_elapsed_s;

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
                                          (!boiler_ready && st.live_connected));
    if (s_lbl_model) lv_label_set_text(s_lbl_model, st.model);
    if (s_lbl_state_pill && s_dot_state) {
        char sp[44];
        uint32_t col = LM_MUTED;
        if (s_cfg.mode != 2 && !st.live_connected) {
            snprintf(sp, sizeof(sp), st.bridge_reachable ? "BRIDGE: NO CLOUD" : "OFFLINE");
            col = LM_ROSSO;
        } else if (st.brewing) {
            snprintf(sp, sizeof(sp), "BREWING  %.1fs", disp_shot);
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

    /* Refresh diagnostics box on SETUP tab when state changes */
    if (s_tab == LM_TAB_SETUP) {
        if (gen != s_prev_gen && s_lbl_diag_box) {
            s_prev_gen = gen;
            lv_label_set_text(s_lbl_diag_box, diag_copy);
        }
        return;
    }

    if (s_tab != LM_TAB_STATUS) return;

    /* Live shot timer UI (updates every tick when active) */
    if (s_lbl_shot_s && s_bar_shot && s_lbl_shot_zone) {
        char sb[20];
        snprintf(sb, sizeof(sb), "%04.1f s", disp_shot);
        lv_label_set_text(s_lbl_shot_s, sb);
        int bval = (int)(disp_shot * 10.0f);
        if (bval > 400) bval = 400;
        lv_bar_set_value(s_bar_shot, bval, LV_ANIM_OFF);
        uint32_t zc = LM_MUTED;
        const char *zt = "IDLE";
        if (disp_shot > 0.1f && disp_shot < 8.0f) { zc = LM_STEAM_COL; zt = "PRE-INFUSION"; }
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
    wifi_manager_get_lm_cfg(&s_cfg);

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

    /* 4 Navigation Tabs */
    static const char *TABS[4] = { "STATUS", "PRESETS", "SCHEDULE", "SETUP" };
    for (int i = 0; i < 4; i++) {
        s_btn_tabs[i] = make_btn(hdr, TABS[i], 96, 34, LM_CARD_ALT, LM_GOLD, LM_IVORY,
                                 &lv_font_montserrat_12, on_tab_click, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_tabs[i], 216 + i * 104, 2);
    }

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
    s_timer = lv_timer_create(lm_timer_cb, 100, NULL);
}

static void la_marzocco_close(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_pane_host = s_dot_state = s_lbl_state_pill = s_lbl_model = NULL;
    memset(s_btn_tabs, 0, sizeof(s_btn_tabs));
    clear_pane_ptrs();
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
