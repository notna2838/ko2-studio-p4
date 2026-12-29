#include "app_registry.h"
#include "lcd7b.h"
#include "ui_theme.h"
#include "core/wifi_manager.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

static const char *TAG = "app_jellyfin";

#define JF_MAX_ITEMS     64
#define JF_MAX_SESSIONS  16
#define JF_PAGE_SIZE     8
#define JF_ART_W         220
#define JF_ART_H         220
#define JF_ART_BYTES     (JF_ART_W * JF_ART_H * 2)
#define JF_PHOTO_W       960
#define JF_PHOTO_H       500
#define JF_PHOTO_BYTES   (JF_PHOTO_W * JF_PHOTO_H * 2)
#define JF_VU_BARS       12
#define JF_AUTH_HDR_BASE "MediaBrowser Client=\"KO2 Studio P4\", Device=\"ESP32-P4\", DeviceId=\"ko2-studio-p4-01\", Version=\"1.0.0\""

typedef enum {
    JF_TAB_MUSIC = 0,
    JF_TAB_MEDIA,
    JF_TAB_REMOTE,
    JF_TAB_SETUP,
} jf_tab_t;

typedef enum {
    JF_FILTER_ALBUMS = 0,
    JF_FILTER_TRACKS,
    JF_FILTER_PLAYLISTS,
    JF_FILTER_MOVIES,
    JF_FILTER_SHOWS,
    JF_FILTER_PHOTOS,
    JF_FILTER_CHILDREN,
} jf_filter_t;

typedef struct {
    char id[40];
    char name[64];
    char sub[56];       /* Artist / Year / Type */
    char album[56];
    char album_id[40];
    char type[24];      /* Audio, MusicAlbum, Playlist, Movie, Series, Episode, Photo */
    char overview[220];
    uint32_t run_sec;
    int year;
    bool has_image;
} jf_item_t;

typedef struct {
    char id[64];
    char device[40];
    char client[32];
    char user[32];
    char now_playing[64];
    bool is_paused;
    int volume;
} jf_session_t;

typedef enum {
    JF_JOB_NONE = 0,
    JF_JOB_CONNECT_TOKEN,
    JF_JOB_LOGIN_PASS,
    JF_JOB_LOAD_ITEMS,
    JF_JOB_LOAD_SESSIONS,
    JF_JOB_REMOTE_CMD,
    JF_JOB_CAST_ITEM,
    JF_JOB_FETCH_ART,
    JF_JOB_FETCH_PHOTO,
} jf_job_type_t;

typedef struct {
    jf_job_type_t type;
    jf_filter_t filter;
    char arg1[128]; /* parent_id / item_id / session_id / password */
    char arg2[64];  /* command / art_id */
} jf_job_t;

/* Singleton ES8311 DAC handle (initialized once lazily) */
static esp_codec_dev_handle_t s_dac = NULL;

/* Shared synchronization */
static SemaphoreHandle_t s_mux = NULL;
static bool s_styles_ready = false;
static lv_style_t s_st_card;
static lv_style_t s_st_btn;

/* Config & Connection State */
static jellyfin_cfg_t s_cfg;
static bool s_connected = false;
static char s_server_info[80] = "Not connected";
static char s_status_msg[112] = "Configure server in SETUP tab or at http://<ESP-IP>/";
static uint32_t s_state_gen = 0;

/* Library & Sessions (PSRAM) */
static jf_item_t *s_items = NULL;
static size_t s_item_count = 0;
static jf_filter_t s_music_filter = JF_FILTER_ALBUMS;
static jf_filter_t s_media_filter = JF_FILTER_MOVIES;
static char s_parent_id[40] = { 0 };
static char s_parent_title[56] = { 0 };
static int s_list_page = 0;
static int s_selected_idx = -1;

static jf_session_t *s_sessions = NULL;
static size_t s_session_count = 0;
static int s_sel_session = 0;

/* Audio Streaming State */
static volatile bool s_audio_running = false;
static volatile bool s_audio_stop_req = false;
static volatile bool s_audio_paused = false;
static volatile bool s_audio_auto_next = false;
static volatile int s_audio_vol = 75;
static volatile uint32_t s_audio_elapsed_s = 0;
static volatile uint8_t s_vu_bars[JF_VU_BARS];
static jf_item_t s_now_track;
static bool s_has_now_track = false;
static int s_now_track_idx = -1;

/* Cover Art & Fullscreen Photo buffers (PSRAM) */
static uint16_t *s_art_fb = NULL;
static bool s_art_ready = false;
static uint32_t s_art_gen = 0;
static lv_image_dsc_t s_art_dsc;

static uint16_t *s_photo_fb = NULL;
static bool s_photo_ready = false;
static uint32_t s_photo_gen = 0;
static lv_image_dsc_t s_photo_dsc;

/* Background API worker flag */
static volatile bool s_api_busy = false;

/* LVGL UI Handles */
static jf_tab_t s_tab = JF_TAB_MUSIC;
static lv_obj_t *s_pane_host = NULL;
static lv_obj_t *s_btn_tabs[4];
static lv_obj_t *s_lbl_conn = NULL;
static lv_obj_t *s_lbl_bar_status = NULL;
static lv_timer_t *s_ui_timer = NULL;

/* Lazy Pane Handles */
static lv_obj_t *s_list_btns[JF_PAGE_SIZE];
static lv_obj_t *s_list_lbls[JF_PAGE_SIZE];
static lv_obj_t *s_lbl_pg = NULL;
static lv_obj_t *s_lbl_crumb = NULL;
static lv_obj_t *s_img_art = NULL;
static lv_obj_t *s_lbl_np_title = NULL;
static lv_obj_t *s_lbl_np_sub = NULL;
static lv_obj_t *s_lbl_np_time = NULL;
static lv_obj_t *s_bar_np = NULL;
static lv_obj_t *s_btn_play = NULL;
static lv_obj_t *s_lbl_vol = NULL;
static lv_obj_t *s_vu_objs[JF_VU_BARS];

static lv_obj_t *s_lbl_med_title = NULL;
static lv_obj_t *s_lbl_med_meta = NULL;
static lv_obj_t *s_lbl_med_ov = NULL;
static lv_obj_t *s_btn_med_act = NULL;
static lv_obj_t *s_photo_modal = NULL;
static lv_obj_t *s_photo_img = NULL;

static lv_obj_t *s_sess_btns[6];
static lv_obj_t *s_sess_lbls[6];
static lv_obj_t *s_lbl_rem_target = NULL;
static lv_obj_t *s_lbl_rem_np = NULL;

static lv_obj_t *s_ta_url = NULL;
static lv_obj_t *s_ta_user = NULL;
static lv_obj_t *s_ta_pass = NULL;
static lv_obj_t *s_lbl_setup_st = NULL;
static lv_obj_t *s_kb = NULL;

static uint32_t s_prev_state_gen = 0xFFFFFFFFU;
static uint32_t s_prev_art_gen = 0xFFFFFFFFU;
static uint32_t s_prev_photo_gen = 0xFFFFFFFFU;

static void switch_tab(jf_tab_t t);
static void start_api_job(const jf_job_t *job);
static void start_audio_track(int item_idx);
static void stop_audio_playback(bool wait_stop);

/* -------------------- Utilities & Shared Styles -------------------- */

static void ensure_mux(void)
{
    if (!s_mux) s_mux = xSemaphoreCreateMutex();
}

static void set_status_locked(const char *msg)
{
    if (msg) snprintf(s_status_msg, sizeof(s_status_msg), "%s", msg);
    s_state_gen++;
}

static void set_status(const char *msg)
{
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    set_status_locked(msg);
    xSemaphoreGive(s_mux);
}

static void init_styles(void)
{
    if (s_styles_ready) return;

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
    lv_style_set_radius(&s_st_btn, 8);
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
                          lv_event_cb_t cb, void *udata)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_add_style(b, &s_st_btn, LV_PART_MAIN);
    lv_obj_set_size(b, w, h);
    if (bg != UI_COL_SURFACE_ALT) lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    if (border != UI_COL_BORDER) lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, udata);

    if (txt) {
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_color(l, lv_color_hex(fg), LV_PART_MAIN);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(l);
    }
    return b;
}

static void clear_pane_ptrs(void)
{
    memset(s_list_btns, 0, sizeof(s_list_btns));
    memset(s_list_lbls, 0, sizeof(s_list_lbls));
    memset(s_vu_objs, 0, sizeof(s_vu_objs));
    memset(s_sess_btns, 0, sizeof(s_sess_btns));
    memset(s_sess_lbls, 0, sizeof(s_sess_lbls));
    s_lbl_pg = s_lbl_crumb = s_img_art = NULL;
    s_lbl_np_title = s_lbl_np_sub = s_lbl_np_time = s_bar_np = s_btn_play = s_lbl_vol = NULL;
    s_lbl_med_title = s_lbl_med_meta = s_lbl_med_ov = s_btn_med_act = NULL;
    s_photo_modal = s_photo_img = NULL;
    s_lbl_rem_target = s_lbl_rem_np = NULL;
    s_ta_url = s_ta_user = s_ta_pass = s_lbl_setup_st = s_kb = NULL;
}

static void trim_trailing_slash(char *s)
{
    size_t n = strlen(s);
    while (n > 1 && s[n - 1] == '/') s[--n] = '\0';
}

/* -------------------- Jellyfin HTTP Client Helpers -------------------- */

static void build_auth_header(const char *token, char *out, size_t out_len)
{
    if (token && token[0]) {
        snprintf(out, out_len, "%s, Token=\"%s\"", JF_AUTH_HDR_BASE, token);
    } else {
        snprintf(out, out_len, "%s", JF_AUTH_HDR_BASE);
    }
}

static char *jf_http_request(const char *method_str, const char *full_url,
                             const char *token, const char *post_body,
                             int *out_status, size_t max_resp)
{
    if (out_status) *out_status = -1;
    bool is_https = (strncasecmp(full_url, "https://", 8) == 0);
    esp_http_client_method_t m = HTTP_METHOD_GET;
    if (strcmp(method_str, "POST") == 0) m = HTTP_METHOD_POST;

    esp_http_client_config_t cfg = {
        .url = full_url,
        .method = m,
        .timeout_ms = 10000,
        .buffer_size = 4096,
        .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return NULL;

    char auth[256];
    build_auth_header(token, auth, sizeof(auth));
    esp_http_client_set_header(cli, "Authorization", auth);
    esp_http_client_set_header(cli, "Accept", "application/json");
    if (token && token[0]) esp_http_client_set_header(cli, "X-Emby-Token", token);
    if (post_body) esp_http_client_set_header(cli, "Content-Type", "application/json");

    int body_len = post_body ? (int)strlen(post_body) : 0;
    char *resp = NULL;
    if (esp_http_client_open(cli, body_len) == ESP_OK) {
        if (body_len > 0) esp_http_client_write(cli, post_body, body_len);
        esp_http_client_fetch_headers(cli);
        int code = esp_http_client_get_status_code(cli);
        if (out_status) *out_status = code;

        if (max_resp > 0) {
            resp = (char *)heap_caps_malloc(max_resp + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!resp) resp = malloc(max_resp + 1);
            if (resp) {
                size_t got = 0;
                int r;
                while (got < max_resp && (r = esp_http_client_read(cli, resp + got, (int)((max_resp - got > 4096) ? 4096 : (max_resp - got)))) > 0) {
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

/* Download a JPEG from Jellyfin and HW-JPEG decode + fit-scale into dst_fb (dw x dh) */
static bool jf_fetch_and_decode_jpeg(const char *full_url, const char *token,
                                     uint16_t *dst_fb, uint32_t dw, uint32_t dh)
{
    if (!dst_fb || !full_url || !full_url[0]) return false;

    bool is_https = (strncasecmp(full_url, "https://", 8) == 0);
    esp_http_client_config_t cfg = {
        .url = full_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 10000,
        .buffer_size = 4096,
        .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return false;

    if (token && token[0]) esp_http_client_set_header(cli, "X-Emby-Token", token);

    const size_t max_jpg = 384 * 1024;
    uint8_t *raw = (uint8_t *)heap_caps_malloc(max_jpg, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t jlen = 0;
    bool got_ok = false;

    if (raw && esp_http_client_open(cli, 0) == ESP_OK) {
        esp_http_client_fetch_headers(cli);
        if (esp_http_client_get_status_code(cli) == 200) {
            int r;
            while (jlen < max_jpg && (r = esp_http_client_read(cli, (char *)raw + jlen, 4096)) > 0) {
                jlen += (size_t)r;
            }
            got_ok = (jlen > 64 && raw[0] == 0xFF && raw[1] == 0xD8);
        }
        esp_http_client_close(cli);
    }
    esp_http_client_cleanup(cli);

    if (!got_ok) { free(raw); return false; }

    jpeg_decoder_handle_t dec = NULL;
    jpeg_decode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 200 };
    if (jpeg_new_decoder_engine(&ecfg, &dec) != ESP_OK) { free(raw); return false; }

    size_t in_cap = 0, out_cap = 0;
    jpeg_decode_memory_alloc_cfg_t tx = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t rx = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    uint8_t *jin = (uint8_t *)jpeg_alloc_decoder_mem(jlen + 64, &tx, &in_cap);
    if (!jin) { free(raw); jpeg_del_decoder_engine(dec); return false; }
    memcpy(jin, raw, jlen);
    free(raw);

    jpeg_decode_picture_info_t info = { 0 };
    bool ok = false;
    if (jpeg_decoder_get_info(jin, (uint32_t)jlen, &info) == ESP_OK && info.width > 0 && info.height > 0) {
        uint32_t aw = (info.width + 15U) & ~15U;
        uint32_t ah = (info.height + 15U) & ~15U;
        size_t need = (size_t)aw * (size_t)ah * 2U;
        if (need <= 4 * 1024 * 1024) {
            uint8_t *jout = (uint8_t *)jpeg_alloc_decoder_mem(need, &rx, &out_cap);
            if (jout) {
                jpeg_decode_cfg_t dcfg = {
                    .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
                    .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
                    .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
                };
                uint32_t out_sz = 0;
                if (jpeg_decoder_process(dec, &dcfg, jin, (uint32_t)jlen, jout, (uint32_t)out_cap, &out_sz) == ESP_OK) {
                    /* Aspect-preserving fit into dst_fb */
                    for (uint32_t i = 0; i < dw * dh; i++) dst_fb[i] = 0x10A2;
                    float sx = (float)dw / (float)info.width;
                    float sy = (float)dh / (float)info.height;
                    float sc = (sx < sy) ? sx : sy;
                    uint32_t rw = (uint32_t)roundf((float)info.width * sc);
                    uint32_t rh = (uint32_t)roundf((float)info.height * sc);
                    if (rw > dw) rw = dw;
                    if (rh > dh) rh = dh;
                    uint32_t ox = (dw - rw) / 2U;
                    uint32_t oy = (dh - rh) / 2U;
                    const uint16_t *src = (const uint16_t *)jout;
                    for (uint32_t y = 0; y < rh; y++) {
                        uint32_t syi = (y * info.height) / rh;
                        uint16_t *drow = &dst_fb[(oy + y) * dw + ox];
                        const uint16_t *srow = &src[syi * aw];
                        for (uint32_t x = 0; x < rw; x++) {
                            drow[x] = srow[(x * info.width) / rw];
                        }
                    }
                    ok = true;
                }
                free(jout);
            }
        }
    }

    free(jin);
    jpeg_del_decoder_engine(dec);
    return ok;
}

/* -------------------- ES8311 Live Audio Streaming Task -------------------- */

static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd_u16le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void update_vu_from_pcm(const int16_t *samples, size_t count)
{
    if (count < 24) return;
    /* Lightweight 12-bar pseudo-spectrum from sliding delta / RMS buckets */
    size_t step = count / JF_VU_BARS;
    if (step < 2) step = 2;
    for (int b = 0; b < JF_VU_BARS; b++) {
        uint32_t acc = 0;
        size_t base = (size_t)b * step;
        for (size_t i = 0; i < step && (base + i + 1) < count; i++) {
            int32_t v = samples[base + i];
            int32_t d = samples[base + i + 1] - v;
            int32_t mag = (b < 4) ? abs(v) : (b < 8 ? (abs(v) + abs(d)) / 2 : abs(d));
            acc += (uint32_t)mag;
        }
        uint32_t avg = acc / (uint32_t)step;
        int pct = (int)((avg * 100U) / 9000U);
        if (pct > 100) pct = 100;
        uint8_t cur = s_vu_bars[b];
        s_vu_bars[b] = (pct > (int)cur) ? (uint8_t)pct : (uint8_t)((cur * 3 + (uint8_t)pct) / 4);
    }
}

typedef struct {
    char item_id[40];
    char url[128];
    char token[96];
} audio_job_t;

static void jf_audio_task(void *arg)
{
    audio_job_t *job = (audio_job_t *)arg;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(4096);

    char stream_url[340];
    snprintf(stream_url, sizeof(stream_url),
             "%s/Audio/%s/stream?static=false&audioCodec=pcm_s16le&audioSampleRate=44100&maxAudioChannels=1&container=wav&api_key=%s",
             job->url, job->item_id, job->token);

    bool is_https = (strncasecmp(stream_url, "https://", 8) == 0);
    esp_http_client_config_t cfg = {
        .url = stream_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 12000,
        .buffer_size = 8192,
        .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    bool dac_opened = false;
    bool finished_clean = false;

    if (!s_dac) {
        s_dac = lcd7b_codec(false);
    }

    if (cli && buf && s_dac) {
        if (job->token[0]) esp_http_client_set_header(cli, "X-Emby-Token", job->token);
        if (esp_http_client_open(cli, 0) == ESP_OK) {
            esp_http_client_fetch_headers(cli);
            int code = esp_http_client_get_status_code(cli);
            if (code == 200) {
                /* Read initial header bytes to detect WAV fmt/data */
                int hdr_got = 0;
                while (hdr_got < 128 && !s_audio_stop_req) {
                    int r = esp_http_client_read(cli, (char *)buf + hdr_got, 128 - hdr_got);
                    if (r <= 0) break;
                    hdr_got += r;
                }

                uint32_t sr = 44100;
                uint16_t ch = 1;
                uint16_t bits = 16;
                int data_off = 0;
                if (hdr_got >= 44 && memcmp(buf, "RIFF", 4) == 0 && memcmp(&buf[8], "WAVE", 4) == 0) {
                    int pos = 12;
                    while (pos + 8 <= hdr_got) {
                        uint32_t csz = rd_u32le(&buf[pos + 4]);
                        if (memcmp(&buf[pos], "fmt ", 4) == 0 && pos + 24 <= hdr_got) {
                            ch = rd_u16le(&buf[pos + 10]);
                            sr = rd_u32le(&buf[pos + 12]);
                            bits = rd_u16le(&buf[pos + 22]);
                            if (sr < 8000 || sr > 48000) sr = 44100;
                            if (ch < 1 || ch > 2) ch = 1;
                            if (bits != 16) bits = 16;
                        } else if (memcmp(&buf[pos], "data", 4) == 0) {
                            data_off = pos + 8;
                            break;
                        }
                        pos += 8 + (int)csz + (int)(csz & 1U);
                    }
                    if (data_off == 0) data_off = 44;
                }

                esp_codec_dev_sample_info_t fs = {
                    .bits_per_sample = (uint8_t)bits,
                    .channel = (uint8_t)ch,
                    .sample_rate = sr,
                };
                if (esp_codec_dev_open(s_dac, &fs) == ESP_OK) {
                    dac_opened = true;
                    int last_vol = s_audio_vol;
                    esp_codec_dev_set_out_vol(s_dac, last_vol);

                    uint64_t bytes_played = 0;
                    uint32_t bps = sr * ch * (bits / 8U);
                    if (bps == 0) bps = 88200;

                    if (hdr_got > data_off) {
                        int rem = (hdr_got - data_off) & ~3;
                        if (rem > 0) {
                            esp_codec_dev_write(s_dac, &buf[data_off], rem);
                            bytes_played += (uint64_t)rem;
                        }
                    }

                    ESP_LOGI(TAG, "Streaming Jellyfin audio: %u Hz, %u ch, %u-bit", (unsigned)sr, (unsigned)ch, (unsigned)bits);
                    set_status("Streaming live audio via ES8311 speaker");

                    while (!s_audio_stop_req) {
                        if (s_audio_paused) {
                            memset((void *)s_vu_bars, 0, sizeof(s_vu_bars));
                            vTaskDelay(pdMS_TO_TICKS(40));
                            continue;
                        }
                        if (s_audio_vol != last_vol) {
                            last_vol = s_audio_vol;
                            esp_codec_dev_set_out_vol(s_dac, last_vol);
                        }
                        int r = esp_http_client_read(cli, (char *)buf, 4096);
                        if (r <= 0) {
                            finished_clean = !s_audio_stop_req;
                            break;
                        }
                        int wr = r & ~1;
                        if (wr > 0) {
                            esp_codec_dev_write(s_dac, buf, wr);
                            update_vu_from_pcm((const int16_t *)buf, (size_t)(wr / 2));
                            bytes_played += (uint64_t)wr;
                            s_audio_elapsed_s = (uint32_t)(bytes_played / bps);
                        }
                    }
                } else {
                    set_status("Failed opening ES8311 DAC");
                }
            } else {
                char emsg[64];
                snprintf(emsg, sizeof(emsg), "Audio stream HTTP %d (check Jellyfin transcode)", code);
                set_status(emsg);
            }
            esp_http_client_close(cli);
        } else {
            set_status("Cannot reach Jellyfin audio stream");
        }
    } else if (!s_dac) {
        set_status("ES8311 audio codec unavailable");
    }

    if (dac_opened && s_dac) esp_codec_dev_close(s_dac);
    if (cli) esp_http_client_cleanup(cli);
    free(buf);
    free(job);
    memset((void *)s_vu_bars, 0, sizeof(s_vu_bars));
    s_audio_running = false;
    if (finished_clean) s_audio_auto_next = true;
    vTaskDelete(NULL);
}

static void stop_audio_playback(bool wait_stop)
{
    s_audio_stop_req = true;
    s_audio_paused = false;
    s_audio_auto_next = false;
    if (wait_stop) {
        for (int i = 0; i < 60 && s_audio_running; i++) {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
}

static void start_audio_track(int item_idx)
{
    ensure_mux();
    jf_item_t trk;
    jellyfin_cfg_t cfg_snap;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_items || item_idx < 0 || (size_t)item_idx >= s_item_count) {
        xSemaphoreGive(s_mux);
        return;
    }
    trk = s_items[item_idx];
    cfg_snap = s_cfg;
    s_now_track = trk;
    s_has_now_track = true;
    s_now_track_idx = item_idx;
    s_audio_elapsed_s = 0;
    s_state_gen++;
    xSemaphoreGive(s_mux);

    stop_audio_playback(true);

    audio_job_t *job = calloc(1, sizeof(audio_job_t));
    if (!job) return;
    snprintf(job->item_id, sizeof(job->item_id), "%s", trk.id);
    snprintf(job->url, sizeof(job->url), "%s", cfg_snap.url);
    snprintf(job->token, sizeof(job->token), "%s", cfg_snap.token);

    s_audio_stop_req = false;
    s_audio_paused = false;
    s_audio_auto_next = false;
    s_audio_running = true;

    if (xTaskCreate(jf_audio_task, "jf_audio", 8192, job, 6, NULL) != pdTRUE) {
        free(job);
        s_audio_running = false;
        set_status("Out of memory starting audio stream");
        return;
    }

    /* Also fetch cover art (prefer album_id if present, else track id) */
    jf_job_t ajob = { .type = JF_JOB_FETCH_ART };
    snprintf(ajob.arg1, sizeof(ajob.arg1), "%s", trk.album_id[0] ? trk.album_id : trk.id);
    start_api_job(&ajob);
}

/* -------------------- Background Jellyfin REST API Worker -------------------- */

static void parse_items_json(const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) return;
    cJSON *arr = cJSON_GetObjectItem(root, "Items");
    if (!cJSON_IsArray(arr)) arr = root;

    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_item_count = 0;
    if (s_items && cJSON_IsArray(arr)) {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, arr) {
            if (s_item_count >= JF_MAX_ITEMS) break;
            cJSON *jid = cJSON_GetObjectItem(it, "Id");
            cJSON *jnm = cJSON_GetObjectItem(it, "Name");
            if (!cJSON_IsString(jid) || !cJSON_IsString(jnm)) continue;

            jf_item_t *o = &s_items[s_item_count++];
            memset(o, 0, sizeof(*o));
            snprintf(o->id, sizeof(o->id), "%s", jid->valuestring);
            snprintf(o->name, sizeof(o->name), "%s", jnm->valuestring);

            cJSON *jtp = cJSON_GetObjectItem(it, "Type");
            if (cJSON_IsString(jtp)) snprintf(o->type, sizeof(o->type), "%s", jtp->valuestring);

            cJSON *jalb = cJSON_GetObjectItem(it, "Album");
            if (cJSON_IsString(jalb)) snprintf(o->album, sizeof(o->album), "%s", jalb->valuestring);
            cJSON *jaid = cJSON_GetObjectItem(it, "AlbumId");
            if (cJSON_IsString(jaid)) snprintf(o->album_id, sizeof(o->album_id), "%s", jaid->valuestring);

            cJSON *jyr = cJSON_GetObjectItem(it, "ProductionYear");
            if (cJSON_IsNumber(jyr)) o->year = jyr->valueint;

            cJSON *jrt = cJSON_GetObjectItem(it, "RunTimeTicks");
            if (cJSON_IsNumber(jrt) && jrt->valuedouble > 0.0) {
                o->run_sec = (uint32_t)(jrt->valuedouble / 10000000.0);
            }

            cJSON *jov = cJSON_GetObjectItem(it, "Overview");
            if (cJSON_IsString(jov)) snprintf(o->overview, sizeof(o->overview), "%s", jov->valuestring);

            cJSON *jarts = cJSON_GetObjectItem(it, "Artists");
            if (cJSON_IsArray(jarts) && cJSON_GetArraySize(jarts) > 0) {
                cJSON *a0 = cJSON_GetArrayItem(jarts, 0);
                if (cJSON_IsString(a0)) snprintf(o->sub, sizeof(o->sub), "%s", a0->valuestring);
            } else {
                cJSON *jaa = cJSON_GetObjectItem(it, "AlbumArtist");
                if (cJSON_IsString(jaa)) snprintf(o->sub, sizeof(o->sub), "%s", jaa->valuestring);
                else if (o->year > 0) snprintf(o->sub, sizeof(o->sub), "%d", o->year);
                else snprintf(o->sub, sizeof(o->sub), "%s", o->type);
            }
            o->has_image = (cJSON_GetObjectItem(it, "ImageTags") != NULL);
        }
    }
    s_list_page = 0;
    s_selected_idx = (s_item_count > 0) ? 0 : -1;
    s_state_gen++;
    xSemaphoreGive(s_mux);
    cJSON_Delete(root);
}

static void parse_sessions_json(const char *json_str)
{
    cJSON *arr = cJSON_Parse(json_str);
    if (!cJSON_IsArray(arr)) { if (arr) cJSON_Delete(arr); return; }

    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_session_count = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (!s_sessions || s_session_count >= JF_MAX_SESSIONS) break;
        cJSON *jid = cJSON_GetObjectItem(it, "Id");
        cJSON *jdev = cJSON_GetObjectItem(it, "DeviceName");
        if (!cJSON_IsString(jid) || !cJSON_IsString(jdev)) continue;
        /* Skip our own ESP32-P4 device ID */
        cJSON *jdid = cJSON_GetObjectItem(it, "DeviceId");
        if (cJSON_IsString(jdid) && strcmp(jdid->valuestring, "ko2-studio-p4-01") == 0) continue;

        jf_session_t *s = &s_sessions[s_session_count++];
        memset(s, 0, sizeof(*s));
        snprintf(s->id, sizeof(s->id), "%s", jid->valuestring);
        snprintf(s->device, sizeof(s->device), "%s", jdev->valuestring);
        cJSON *jcl = cJSON_GetObjectItem(it, "Client");
        if (cJSON_IsString(jcl)) snprintf(s->client, sizeof(s->client), "%s", jcl->valuestring);
        cJSON *jun = cJSON_GetObjectItem(it, "UserName");
        if (cJSON_IsString(jun)) snprintf(s->user, sizeof(s->user), "%s", jun->valuestring);

        cJSON *np = cJSON_GetObjectItem(it, "NowPlayingItem");
        if (cJSON_IsObject(np)) {
            cJSON *nn = cJSON_GetObjectItem(np, "Name");
            if (cJSON_IsString(nn)) snprintf(s->now_playing, sizeof(s->now_playing), "%s", nn->valuestring);
        }
        cJSON *ps = cJSON_GetObjectItem(it, "PlayState");
        if (cJSON_IsObject(ps)) {
            cJSON *ip = cJSON_GetObjectItem(ps, "IsPaused");
            if (cJSON_IsBool(ip)) s->is_paused = cJSON_IsTrue(ip);
            cJSON *vl = cJSON_GetObjectItem(ps, "VolumeLevel");
            if (cJSON_IsNumber(vl)) s->volume = vl->valueint;
        }
    }
    if (s_sel_session >= (int)s_session_count) s_sel_session = 0;
    s_state_gen++;
    xSemaphoreGive(s_mux);
    cJSON_Delete(arr);
}

static void jf_api_task(void *arg)
{
    jf_job_t *job = (jf_job_t *)arg;
    jellyfin_cfg_t cfg;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    cfg = s_cfg;
    xSemaphoreGive(s_mux);
    trim_trailing_slash(cfg.url);

    if (!wifi_manager_is_connected()) {
        set_status("Wi-Fi not connected (open Setup tile first)");
        goto done;
    }

    if (job->type == JF_JOB_LOGIN_PASS || job->type == JF_JOB_CONNECT_TOKEN) {
        set_status("Connecting to Jellyfin server...");
        char url[256];
        snprintf(url, sizeof(url), "%s/System/Info/Public", cfg.url);
        int code = 0;
        char *pub = jf_http_request("GET", url, NULL, NULL, &code, 4096);
        if (!pub || code != 200) {
            free(pub);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_connected = false;
            snprintf(s_server_info, sizeof(s_server_info), "Unreachable (HTTP %d)", code);
            set_status_locked("Cannot reach Jellyfin URL — check IP & port 8096");
            xSemaphoreGive(s_mux);
            goto done;
        }
        char srv_name[40] = "Jellyfin", srv_ver[20] = "";
        cJSON *jp = cJSON_Parse(pub);
        if (jp) {
            cJSON *sn = cJSON_GetObjectItem(jp, "ServerName");
            cJSON *sv = cJSON_GetObjectItem(jp, "Version");
            if (cJSON_IsString(sn)) snprintf(srv_name, sizeof(srv_name), "%s", sn->valuestring);
            if (cJSON_IsString(sv)) snprintf(srv_ver, sizeof(srv_ver), "%s", sv->valuestring);
            cJSON_Delete(jp);
        }
        free(pub);

        if (job->type == JF_JOB_LOGIN_PASS) {
            snprintf(url, sizeof(url), "%s/Users/AuthenticateByName", cfg.url);
            cJSON *req = cJSON_CreateObject();
            cJSON_AddStringToObject(req, "Username", cfg.user);
            cJSON_AddStringToObject(req, "Pw", job->arg1);
            char *rbody = cJSON_PrintUnformatted(req);
            cJSON_Delete(req);
            char *aresp = jf_http_request("POST", url, NULL, rbody, &code, 16384);
            free(rbody);
            if (aresp && code == 200) {
                cJSON *aj = cJSON_Parse(aresp);
                if (aj) {
                    cJSON *tok = cJSON_GetObjectItem(aj, "AccessToken");
                    cJSON *usr = cJSON_GetObjectItem(aj, "User");
                    cJSON *uid = usr ? cJSON_GetObjectItem(usr, "Id") : NULL;
                    if (cJSON_IsString(tok)) snprintf(cfg.token, sizeof(cfg.token), "%s", tok->valuestring);
                    if (cJSON_IsString(uid)) snprintf(cfg.user_id, sizeof(cfg.user_id), "%s", uid->valuestring);
                    cJSON_Delete(aj);
                }
                free(aresp);
            } else {
                free(aresp);
                xSemaphoreTake(s_mux, portMAX_DELAY);
                s_connected = false;
                snprintf(s_server_info, sizeof(s_server_info), "%s %s (Auth failed)", srv_name, srv_ver);
                set_status_locked("Login rejected — check username/password or API Key");
                xSemaphoreGive(s_mux);
                goto done;
            }
        } else if (cfg.token[0] && !cfg.user_id[0]) {
            /* Resolve user_id automatically using API Key */
            snprintf(url, sizeof(url), "%s/Users", cfg.url);
            char *uresp = jf_http_request("GET", url, cfg.token, NULL, &code, 32768);
            if (uresp && code == 200) {
                cJSON *ua = cJSON_Parse(uresp);
                if (cJSON_IsArray(ua)) {
                    cJSON *u = NULL;
                    cJSON_ArrayForEach(u, ua) {
                        cJSON *un = cJSON_GetObjectItem(u, "Name");
                        cJSON *ui = cJSON_GetObjectItem(u, "Id");
                        if (!cJSON_IsString(ui)) continue;
                        if (!cfg.user_id[0]) {
                            snprintf(cfg.user_id, sizeof(cfg.user_id), "%s", ui->valuestring);
                            if (!cfg.user[0] && cJSON_IsString(un)) snprintf(cfg.user, sizeof(cfg.user), "%s", un->valuestring);
                        }
                        if (cfg.user[0] && cJSON_IsString(un) && strcasecmp(un->valuestring, cfg.user) == 0) {
                            snprintf(cfg.user_id, sizeof(cfg.user_id), "%s", ui->valuestring);
                            break;
                        }
                    }
                }
                if (ua) cJSON_Delete(ua);
            }
            free(uresp);
        }

        wifi_manager_set_jellyfin_cfg(&cfg);
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_cfg = cfg;
        s_connected = (cfg.token[0] != '\0' && cfg.user_id[0] != '\0');
        snprintf(s_server_info, sizeof(s_server_info), "%s v%s", srv_name, srv_ver);
        if (s_connected) {
            char okb[112];
            snprintf(okb, sizeof(okb), "Connected to %s as %s!", srv_name, cfg.user[0] ? cfg.user : "User");
            set_status_locked(okb);
        } else {
            set_status_locked("Server found! Enter Username+Password or API Key to sign in.");
        }
        xSemaphoreGive(s_mux);

        /* Automatically fetch Music Albums right after connecting */
        if (s_connected) {
            char iurl[360];
            snprintf(iurl, sizeof(iurl),
                     "%s/Users/%s/Items?IncludeItemTypes=MusicAlbum&Recursive=true&SortBy=SortName&Limit=%d&Fields=Artists,Overview,ProductionYear,RunTimeTicks",
                     cfg.url, cfg.user_id, JF_MAX_ITEMS);
            char *iresp = jf_http_request("GET", iurl, cfg.token, NULL, &code, 96 * 1024);
            if (iresp && code == 200) parse_items_json(iresp);
            free(iresp);
        }
    } else if (job->type == JF_JOB_LOAD_ITEMS) {
        if (!cfg.token[0] || !cfg.user_id[0]) {
            set_status("Sign in on SETUP tab first");
            goto done;
        }
        set_status("Loading Jellyfin library...");
        char url[420];
        if (job->filter == JF_FILTER_CHILDREN && job->arg1[0]) {
            snprintf(url, sizeof(url),
                     "%s/Users/%s/Items?ParentId=%s&SortBy=IndexNumber,SortName&Limit=%d&Fields=Artists,Album,AlbumId,Overview,ProductionYear,RunTimeTicks",
                     cfg.url, cfg.user_id, job->arg1, JF_MAX_ITEMS);
        } else {
            const char *itype = "MusicAlbum";
            if (job->filter == JF_FILTER_TRACKS)    itype = "Audio";
            else if (job->filter == JF_FILTER_PLAYLISTS) itype = "Playlist";
            else if (job->filter == JF_FILTER_MOVIES)    itype = "Movie";
            else if (job->filter == JF_FILTER_SHOWS)     itype = "Series";
            else if (job->filter == JF_FILTER_PHOTOS)    itype = "Photo";
            snprintf(url, sizeof(url),
                     "%s/Users/%s/Items?IncludeItemTypes=%s&Recursive=true&SortBy=SortName&Limit=%d&Fields=Artists,Album,AlbumId,Overview,ProductionYear,RunTimeTicks",
                     cfg.url, cfg.user_id, itype, JF_MAX_ITEMS);
        }
        int code = 0;
        char *resp = jf_http_request("GET", url, cfg.token, NULL, &code, 96 * 1024);
        if (resp && code == 200) {
            parse_items_json(resp);
            char mb[64];
            snprintf(mb, sizeof(mb), "Loaded %u item(s) from Jellyfin", (unsigned)s_item_count);
            set_status(mb);
        } else {
            char em[64];
            snprintf(em, sizeof(em), "Library fetch failed (HTTP %d)", code);
            set_status(em);
        }
        free(resp);
    } else if (job->type == JF_JOB_LOAD_SESSIONS) {
        if (!cfg.token[0]) { set_status("Sign in on SETUP tab first"); goto done; }
        char url[240];
        snprintf(url, sizeof(url), "%s/Sessions", cfg.url);
        int code = 0;
        char *resp = jf_http_request("GET", url, cfg.token, NULL, &code, 48 * 1024);
        if (resp && code == 200) {
            parse_sessions_json(resp);
            char mb[64];
            snprintf(mb, sizeof(mb), "Found %u active LAN Jellyfin player(s)", (unsigned)s_session_count);
            set_status(mb);
        } else {
            set_status("Could not query /Sessions");
        }
        free(resp);
    } else if (job->type == JF_JOB_REMOTE_CMD) {
        if (!cfg.token[0] || !job->arg1[0]) goto done;
        char url[320];
        if (strncmp(job->arg2, "CMD:", 4) == 0) {
            snprintf(url, sizeof(url), "%s/Sessions/%s/Command/%s", cfg.url, job->arg1, job->arg2 + 4);
        } else {
            snprintf(url, sizeof(url), "%s/Sessions/%s/Playing/%s", cfg.url, job->arg1, job->arg2);
        }
        int code = 0;
        char *resp = jf_http_request("POST", url, cfg.token, "", &code, 512);
        free(resp);
        char mb[80];
        if (code >= 200 && code < 300) snprintf(mb, sizeof(mb), "Sent %s to player!", job->arg2);
        else snprintf(mb, sizeof(mb), "Remote command HTTP %d", code);
        set_status(mb);
    } else if (job->type == JF_JOB_CAST_ITEM) {
        if (!cfg.token[0] || !job->arg1[0] || !job->arg2[0]) goto done;
        char url[340];
        snprintf(url, sizeof(url), "%s/Sessions/%s/Playing?ItemIds=%s&PlayCommand=PlayNow",
                 cfg.url, job->arg1, job->arg2);
        int code = 0;
        char *resp = jf_http_request("POST", url, cfg.token, "", &code, 512);
        free(resp);
        set_status((code >= 200 && code < 300) ? "Casting playback to LAN Jellyfin player!" : "Cast failed (open target player first)");
    } else if (job->type == JF_JOB_FETCH_ART) {
        if (!s_art_fb || !job->arg1[0]) goto done;
        char url[320];
        snprintf(url, sizeof(url), "%s/Items/%s/Images/Primary?maxWidth=260&maxHeight=260&quality=82&format=Jpg",
                 cfg.url, job->arg1);
        uint16_t *tmp = (uint16_t *)heap_caps_malloc(JF_ART_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (tmp) {
            if (jf_fetch_and_decode_jpeg(url, cfg.token, tmp, JF_ART_W, JF_ART_H)) {
                xSemaphoreTake(s_mux, portMAX_DELAY);
                if (s_art_fb) {
                    memcpy(s_art_fb, tmp, JF_ART_BYTES);
                    s_art_ready = true;
                    s_art_gen++;
                }
                xSemaphoreGive(s_mux);
            }
            free(tmp);
        }
    } else if (job->type == JF_JOB_FETCH_PHOTO) {
        if (!s_photo_fb || !job->arg1[0]) goto done;
        set_status("Loading full-res photo via HW JPEG...");
        char url[320];
        snprintf(url, sizeof(url), "%s/Items/%s/Images/Primary?maxWidth=960&maxHeight=500&quality=84&format=Jpg",
                 cfg.url, job->arg1);
        uint16_t *tmp = (uint16_t *)heap_caps_malloc(JF_PHOTO_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (tmp) {
            if (jf_fetch_and_decode_jpeg(url, cfg.token, tmp, JF_PHOTO_W, JF_PHOTO_H)) {
                xSemaphoreTake(s_mux, portMAX_DELAY);
                if (s_photo_fb) {
                    memcpy(s_photo_fb, tmp, JF_PHOTO_BYTES);
                    s_photo_ready = true;
                    s_photo_gen++;
                    set_status_locked("Photo ready — tap photo to close");
                }
                xSemaphoreGive(s_mux);
            } else {
                set_status("Failed decoding Jellyfin photo");
            }
            free(tmp);
        }
    }

done:
    free(job);
    s_api_busy = false;
    vTaskDelete(NULL);
}

static void start_api_job(const jf_job_t *job)
{
    if (!job || s_api_busy) return;
    jf_job_t *copy = calloc(1, sizeof(jf_job_t));
    if (!copy) return;
    *copy = *job;
    s_api_busy = true;
    if (xTaskCreate(jf_api_task, "jf_api", 8192, copy, 4, NULL) != pdTRUE) {
        free(copy);
        s_api_busy = false;
        set_status("Out of memory starting Jellyfin worker");
    }
}

/* -------------------- UI Refresh Helpers -------------------- */

static void refresh_items_list_ui(void)
{
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    size_t cnt = s_item_count;
    int pages = (cnt == 0) ? 1 : (int)((cnt + JF_PAGE_SIZE - 1) / JF_PAGE_SIZE);
    if (s_list_page < 0) s_list_page = 0;
    if (s_list_page >= pages) s_list_page = pages - 1;

    if (s_lbl_pg) {
        char pb[20];
        snprintf(pb, sizeof(pb), "%d / %d", s_list_page + 1, pages);
        lv_label_set_text(s_lbl_pg, pb);
    }
    if (s_lbl_crumb) {
        char cb[72];
        if (s_parent_id[0]) snprintf(cb, sizeof(cb), "Folder: %.32s (%u)", s_parent_title, (unsigned)cnt);
        else snprintf(cb, sizeof(cb), "Library (%u items)", (unsigned)cnt);
        lv_label_set_text(s_lbl_crumb, cb);
    }

    size_t start = (size_t)s_list_page * JF_PAGE_SIZE;
    for (int i = 0; i < JF_PAGE_SIZE; i++) {
        if (!s_list_btns[i] || !s_list_lbls[i]) continue;
        size_t idx = start + (size_t)i;
        if (idx < cnt && s_items) {
            const jf_item_t *it = &s_items[idx];
            const char *sym = (strcmp(it->type, "Audio") == 0) ? LV_SYMBOL_AUDIO :
                              (strcmp(it->type, "Photo") == 0) ? LV_SYMBOL_IMAGE :
                              (strcmp(it->type, "Movie") == 0 || strcmp(it->type, "Episode") == 0) ? LV_SYMBOL_VIDEO :
                              LV_SYMBOL_DIRECTORY;
            char row[132];
            if (it->run_sec > 0) {
                snprintf(row, sizeof(row), "%s  %.28s   [%u:%02u]\n     %.34s",
                         sym, it->name, (unsigned)(it->run_sec / 60U), (unsigned)(it->run_sec % 60U), it->sub);
            } else {
                snprintf(row, sizeof(row), "%s  %.34s\n     %.34s", sym, it->name, it->sub);
            }
            lv_label_set_text(s_list_lbls[i], row);
            lv_obj_remove_flag(s_list_btns[i], LV_OBJ_FLAG_HIDDEN);
            bool sel = ((int)idx == s_selected_idx);
            lv_obj_set_style_border_color(s_list_btns[i], lv_color_hex(sel ? UI_ACCENT_JELLYFIN : UI_COL_BORDER), LV_PART_MAIN);
            lv_obj_set_style_bg_color(s_list_btns[i], lv_color_hex(sel ? 0x241B36 : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        } else {
            lv_obj_add_flag(s_list_btns[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* Update Media detail pane if active */
    if (s_tab == JF_TAB_MEDIA && s_items && s_selected_idx >= 0 && (size_t)s_selected_idx < cnt) {
        const jf_item_t *sel = &s_items[s_selected_idx];
        if (s_lbl_med_title) lv_label_set_text(s_lbl_med_title, sel->name);
        if (s_lbl_med_meta) {
            char mb[96];
            snprintf(mb, sizeof(mb), "%s  |  %d  |  %u min", sel->type, sel->year, (unsigned)(sel->run_sec / 60U));
            lv_label_set_text(s_lbl_med_meta, mb);
        }
        if (s_lbl_med_ov) {
            lv_label_set_text(s_lbl_med_ov, sel->overview[0] ? sel->overview : "Tap action button to view photo or cast to LAN Jellyfin player.");
        }
        if (s_btn_med_act) {
            bool is_photo = (strcmp(sel->type, "Photo") == 0);
            bool is_folder = (strcmp(sel->type, "Series") == 0 || strcmp(sel->type, "Season") == 0);
            lv_label_set_text(lv_obj_get_child(s_btn_med_act, 0),
                              is_photo ? LV_SYMBOL_IMAGE " VIEW PHOTO ON P4" :
                              is_folder ? LV_SYMBOL_DIRECTORY " OPEN EPISODES" :
                              LV_SYMBOL_PLAY " CAST TO LAN PLAYER");
        }
    }
    xSemaphoreGive(s_mux);
}

static void refresh_sessions_ui(void)
{
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    for (int i = 0; i < 6; i++) {
        if (!s_sess_btns[i] || !s_sess_lbls[i]) continue;
        if ((size_t)i < s_session_count && s_sessions) {
            const jf_session_t *s = &s_sessions[i];
            char b[112];
            snprintf(b, sizeof(b), "%s (%s)\n%s", s->device, s->client,
                     s->now_playing[0] ? s->now_playing : "Idle");
            lv_label_set_text(s_sess_lbls[i], b);
            lv_obj_remove_flag(s_sess_btns[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_border_color(s_sess_btns[i],
                                          lv_color_hex((i == s_sel_session) ? UI_ACCENT_JELLYFIN : UI_COL_BORDER),
                                          LV_PART_MAIN);
        } else {
            lv_obj_add_flag(s_sess_btns[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_lbl_rem_target && s_lbl_rem_np) {
        if (s_session_count > 0 && s_sel_session < (int)s_session_count) {
            const jf_session_t *s = &s_sessions[s_sel_session];
            char tb[80];
            snprintf(tb, sizeof(tb), "Target: %s (%s)", s->device, s->client);
            lv_label_set_text(s_lbl_rem_target, tb);
            lv_label_set_text(s_lbl_rem_np, s->now_playing[0] ? s->now_playing : "Nothing playing — cast from MEDIA tab!");
        } else {
            lv_label_set_text(s_lbl_rem_target, "No active LAN Jellyfin clients");
            lv_label_set_text(s_lbl_rem_np, "Open Jellyfin on your TV/PC/Phone and tap SCAN SESSIONS.");
        }
    }
    xSemaphoreGive(s_mux);
}

/* -------------------- Callbacks -------------------- */

static void on_tab_click(lv_event_t *e) { switch_tab((jf_tab_t)(intptr_t)lv_event_get_user_data(e)); }

static void on_filter_click(lv_event_t *e)
{
    jf_filter_t f = (jf_filter_t)(intptr_t)lv_event_get_user_data(e);
    if (s_tab == JF_TAB_MUSIC) s_music_filter = f;
    else s_media_filter = f;
    s_parent_id[0] = '\0';
    s_parent_title[0] = '\0';
    jf_job_t j = { .type = JF_JOB_LOAD_ITEMS, .filter = f };
    start_api_job(&j);
}

static void on_back_folder(lv_event_t *e)
{
    (void)e;
    s_parent_id[0] = '\0';
    s_parent_title[0] = '\0';
    jf_job_t j = { .type = JF_JOB_LOAD_ITEMS, .filter = (s_tab == JF_TAB_MUSIC) ? s_music_filter : s_media_filter };
    start_api_job(&j);
}

static void on_page_delta(lv_event_t *e)
{
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    int pages = (s_item_count == 0) ? 1 : (int)((s_item_count + JF_PAGE_SIZE - 1) / JF_PAGE_SIZE);
    s_list_page = (s_list_page + d + pages) % pages;
    refresh_items_list_ui();
}

static void on_item_row_click(lv_event_t *e)
{
    int slot = (int)(intptr_t)lv_event_get_user_data(e);
    int idx = s_list_page * JF_PAGE_SIZE + slot;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_items || idx < 0 || (size_t)idx >= s_item_count) { xSemaphoreGive(s_mux); return; }
    s_selected_idx = idx;
    jf_item_t it = s_items[idx];
    xSemaphoreGive(s_mux);

    if (s_tab == JF_TAB_MUSIC) {
        if (strcmp(it.type, "Audio") == 0) {
            start_audio_track(idx);
        } else {
            /* Drill down into Album / Playlist tracks */
            snprintf(s_parent_id, sizeof(s_parent_id), "%s", it.id);
            snprintf(s_parent_title, sizeof(s_parent_title), "%s", it.name);
            jf_job_t j = { .type = JF_JOB_LOAD_ITEMS, .filter = JF_FILTER_CHILDREN };
            snprintf(j.arg1, sizeof(j.arg1), "%s", it.id);
            start_api_job(&j);
        }
    } else if (s_tab == JF_TAB_MEDIA) {
        refresh_items_list_ui();
        jf_job_t aj = { .type = JF_JOB_FETCH_ART };
        snprintf(aj.arg1, sizeof(aj.arg1), "%s", it.id);
        start_api_job(&aj);
    }
}

static void on_np_play_pause(lv_event_t *e)
{
    (void)e;
    if (s_audio_running) {
        s_audio_paused = !s_audio_paused;
    } else if (s_now_track_idx >= 0) {
        start_audio_track(s_now_track_idx);
    }
}
static void on_np_stop(lv_event_t *e) { (void)e; stop_audio_playback(false); set_status("Stopped"); }
static void on_np_step(lv_event_t *e)
{
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_item_count == 0) return;
    int next = (s_now_track_idx < 0) ? 0 : ((s_now_track_idx + d + (int)s_item_count) % (int)s_item_count);
    start_audio_track(next);
}
static void on_vol_delta(lv_event_t *e)
{
    int v = s_audio_vol + (int)(intptr_t)lv_event_get_user_data(e);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_audio_vol = v;
}

static void on_media_action(lv_event_t *e)
{
    (void)e;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_items || s_selected_idx < 0 || (size_t)s_selected_idx >= s_item_count) { xSemaphoreGive(s_mux); return; }
    jf_item_t sel = s_items[s_selected_idx];
    char target_sid[64] = { 0 };
    if (s_sessions && s_session_count > 0 && s_sel_session < (int)s_session_count) {
        snprintf(target_sid, sizeof(target_sid), "%s", s_sessions[s_sel_session].id);
    }
    xSemaphoreGive(s_mux);

    if (strcmp(sel.type, "Photo") == 0) {
        jf_job_t j = { .type = JF_JOB_FETCH_PHOTO };
        snprintf(j.arg1, sizeof(j.arg1), "%s", sel.id);
        start_api_job(&j);
    } else if (strcmp(sel.type, "Series") == 0 || strcmp(sel.type, "Season") == 0) {
        snprintf(s_parent_id, sizeof(s_parent_id), "%s", sel.id);
        snprintf(s_parent_title, sizeof(s_parent_title), "%s", sel.name);
        jf_job_t j = { .type = JF_JOB_LOAD_ITEMS, .filter = JF_FILTER_CHILDREN };
        snprintf(j.arg1, sizeof(j.arg1), "%s", sel.id);
        start_api_job(&j);
    } else {
        if (!target_sid[0]) {
            set_status("Select a LAN player in REMOTE tab first!");
            return;
        }
        jf_job_t j = { .type = JF_JOB_CAST_ITEM };
        snprintf(j.arg1, sizeof(j.arg1), "%s", target_sid);
        snprintf(j.arg2, sizeof(j.arg2), "%s", sel.id);
        start_api_job(&j);
    }
}

static void on_close_photo_modal(lv_event_t *e)
{
    (void)e;
    if (s_photo_modal) lv_obj_add_flag(s_photo_modal, LV_OBJ_FLAG_HIDDEN);
}

static void on_scan_sessions(lv_event_t *e)
{
    (void)e;
    jf_job_t j = { .type = JF_JOB_LOAD_SESSIONS };
    start_api_job(&j);
}

static void on_select_session(lv_event_t *e)
{
    s_sel_session = (int)(intptr_t)lv_event_get_user_data(e);
    refresh_sessions_ui();
}

static void on_remote_cmd(lv_event_t *e)
{
    const char *cmd = (const char *)lv_event_get_user_data(e);
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    char sid[64] = { 0 };
    if (s_sessions && s_session_count > 0 && s_sel_session < (int)s_session_count) {
        snprintf(sid, sizeof(sid), "%s", s_sessions[s_sel_session].id);
    }
    xSemaphoreGive(s_mux);
    if (!sid[0]) { set_status("Tap SCAN SESSIONS to pick a player first"); return; }

    jf_job_t j = { .type = JF_JOB_REMOTE_CMD };
    snprintf(j.arg1, sizeof(j.arg1), "%s", sid);
    snprintf(j.arg2, sizeof(j.arg2), "%s", cmd);
    start_api_job(&j);
}

static void on_ta_focus(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    if (s_kb) {
        lv_keyboard_set_textarea(s_kb, ta);
        lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_kb_done(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY || c == LV_EVENT_CANCEL) {
        if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_setup_connect(lv_event_t *e)
{
    bool use_pass = ((intptr_t)lv_event_get_user_data(e) == 1);
    if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);

    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_ta_url)  snprintf(s_cfg.url, sizeof(s_cfg.url), "%s", lv_textarea_get_text(s_ta_url));
    if (s_ta_user) snprintf(s_cfg.user, sizeof(s_cfg.user), "%s", lv_textarea_get_text(s_ta_user));
    const char *secret = s_ta_pass ? lv_textarea_get_text(s_ta_pass) : "";
    if (!use_pass && secret[0]) {
        snprintf(s_cfg.token, sizeof(s_cfg.token), "%s", secret);
        s_cfg.user_id[0] = '\0';
    }
    trim_trailing_slash(s_cfg.url);
    wifi_manager_set_jellyfin_cfg(&s_cfg);
    xSemaphoreGive(s_mux);

    jf_job_t j = { .type = use_pass ? JF_JOB_LOGIN_PASS : JF_JOB_CONNECT_TOKEN };
    if (use_pass) snprintf(j.arg1, sizeof(j.arg1), "%s", secret);
    start_api_job(&j);
}

static void on_refresh_btn(lv_event_t *e)
{
    (void)e;
    if (s_tab == JF_TAB_REMOTE) {
        jf_job_t j = { .type = JF_JOB_LOAD_SESSIONS };
        start_api_job(&j);
    } else if (s_tab == JF_TAB_SETUP) {
        wifi_manager_get_jellyfin_cfg(&s_cfg);
        jf_job_t j = { .type = JF_JOB_CONNECT_TOKEN };
        start_api_job(&j);
    } else {
        jf_job_t j = { .type = JF_JOB_LOAD_ITEMS, .filter = (s_tab == JF_TAB_MUSIC) ? s_music_filter : s_media_filter };
        start_api_job(&j);
    }
}

/* -------------------- Lazy Single-Pane Builders -------------------- */

static void build_list_panel(lv_obj_t *parent, int x, int y, int w, int h,
                             const char *f0, jf_filter_t e0,
                             const char *f1, jf_filter_t e1,
                             const char *f2, jf_filter_t e2)
{
    lv_obj_t *left = make_card(parent, x, y, w, h);
    lv_obj_set_style_pad_all(left, 10, LV_PART_MAIN);

    lv_obj_t *b;
    b = make_btn(left, f0, 108, 32, UI_COL_SURFACE_ALT, UI_ACCENT_JELLYFIN, UI_COL_TEXT, on_filter_click, (void *)(intptr_t)e0);
    lv_obj_set_pos(b, 0, 0);
    b = make_btn(left, f1, 108, 32, UI_COL_SURFACE_ALT, UI_ACCENT_JELLYFIN, UI_COL_TEXT, on_filter_click, (void *)(intptr_t)e1);
    lv_obj_set_pos(b, 114, 0);
    b = make_btn(left, f2, 108, 32, UI_COL_SURFACE_ALT, UI_ACCENT_JELLYFIN, UI_COL_TEXT, on_filter_click, (void *)(intptr_t)e2);
    lv_obj_set_pos(b, 228, 0);
    b = make_btn(left, LV_SYMBOL_LEFT " BACK", 96, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_back_folder, NULL);
    lv_obj_set_pos(b, 342, 0);

    s_lbl_crumb = lv_label_create(left);
    lv_obj_set_pos(s_lbl_crumb, 2, 38);
    lv_obj_set_style_text_color(s_lbl_crumb, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_crumb, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_crumb, "Library");

    for (int i = 0; i < JF_PAGE_SIZE; i++) {
        lv_obj_t *row = make_btn(left, NULL, w - 22, 42, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                 on_item_row_click, (void *)(intptr_t)i);
        lv_obj_set_pos(row, 0, 58 + i * 46);
        lv_obj_set_style_pad_hor(row, 10, LV_PART_MAIN);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lbl, w - 42);
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
        s_list_btns[i] = row;
        s_list_lbls[i] = lbl;
    }

    b = make_btn(left, LV_SYMBOL_PREV " PREV", 110, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_page_delta, (void *)(intptr_t)-1);
    lv_obj_set_pos(b, 0, h - 54);
    s_lbl_pg = lv_label_create(left);
    lv_obj_set_pos(s_lbl_pg, (w - 80) / 2, h - 46);
    lv_obj_set_style_text_color(s_lbl_pg, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_pg, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_pg, "1 / 1");
    b = make_btn(left, "NEXT " LV_SYMBOL_NEXT, 110, 32, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_page_delta, (void *)(intptr_t)1);
    lv_obj_set_pos(b, w - 132, h - 54);
}

static void build_music_pane(lv_obj_t *pane)
{
    build_list_panel(pane, 8, 4, 514, 474,
                     "ALBUMS", JF_FILTER_ALBUMS, "TRACKS", JF_FILTER_TRACKS, "PLAYLISTS", JF_FILTER_PLAYLISTS);

    /* Right: ES8311 Now Playing Cockpit */
    lv_obj_t *right = make_card(pane, 530, 4, 486, 474);
    lv_obj_set_style_pad_all(right, 14, LV_PART_MAIN);

    lv_obj_t *art_box = lv_obj_create(right);
    lv_obj_remove_flag(art_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(art_box, 0, 0);
    lv_obj_set_size(art_box, JF_ART_W + 4, JF_ART_H + 4);
    lv_obj_set_style_bg_color(art_box, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(art_box, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_border_width(art_box, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(art_box, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(art_box, 1, LV_PART_MAIN);

    s_img_art = lv_image_create(art_box);
    lv_obj_center(s_img_art);
    if (s_art_fb) lv_image_set_src(s_img_art, &s_art_dsc);

    /* Track info next to Cover Art */
    lv_obj_t *nh = lv_label_create(right);
    lv_label_set_text(nh, "NOW PLAYING // ES8311");
    lv_obj_set_pos(nh, 236, 4);
    lv_obj_set_style_text_color(nh, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_text_font(nh, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_np_title = lv_label_create(right);
    lv_obj_set_pos(s_lbl_np_title, 236, 26);
    lv_obj_set_width(s_lbl_np_title, 220);
    lv_label_set_long_mode(s_lbl_np_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_lbl_np_title, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_np_title, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_label_set_text(s_lbl_np_title, "Select a track");

    s_lbl_np_sub = lv_label_create(right);
    lv_obj_set_pos(s_lbl_np_sub, 236, 84);
    lv_obj_set_width(s_lbl_np_sub, 220);
    lv_label_set_long_mode(s_lbl_np_sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_lbl_np_sub, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_np_sub, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_np_sub, "Tap an Album or Track on the left");

    /* 12-Bar Live Spectrum */
    lv_obj_t *vubox = lv_obj_create(right);
    lv_obj_remove_flag(vubox, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(vubox, 236, 134);
    lv_obj_set_size(vubox, 220, 88);
    lv_obj_set_style_bg_color(vubox, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(vubox, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(vubox, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(vubox, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(vubox, 6, LV_PART_MAIN);

    for (int i = 0; i < JF_VU_BARS; i++) {
        lv_obj_t *bar = lv_obj_create(vubox);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(bar, 12, 6);
        lv_obj_set_pos(bar, 4 + i * 17, 68);
        lv_obj_set_style_bg_color(bar, lv_color_hex((i < 4) ? UI_ACCENT_VJ : (i < 8 ? UI_ACCENT_JELLYFIN : UI_ACCENT_FUZZY)), LV_PART_MAIN);
        lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(bar, 2, LV_PART_MAIN);
        s_vu_objs[i] = bar;
    }

    /* Progress Bar + Time */
    s_bar_np = lv_bar_create(right);
    lv_obj_set_pos(s_bar_np, 0, 240);
    lv_obj_set_size(s_bar_np, 456, 12);
    lv_bar_set_range(s_bar_np, 0, 100);
    lv_obj_set_style_bg_color(s_bar_np, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_np, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_INDICATOR);

    s_lbl_np_time = lv_label_create(right);
    lv_obj_set_pos(s_lbl_np_time, 0, 258);
    lv_obj_set_style_text_color(s_lbl_np_time, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_np_time, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_np_time, "0:00 / 0:00");

    /* Big Touch Transport */
    lv_obj_t *b;
    b = make_btn(right, LV_SYMBOL_PREV " PREV", 96, 52, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_np_step, (void *)(intptr_t)-1);
    lv_obj_set_pos(b, 0, 290);
    s_btn_play = make_btn(right, LV_SYMBOL_PLAY " PLAY", 136, 52, UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, UI_COL_TEXT, on_np_play_pause, NULL);
    lv_obj_set_pos(s_btn_play, 104, 290);
    b = make_btn(right, LV_SYMBOL_STOP " STOP", 96, 52, 0x3A1818, 0xD32F2F, 0xFF8A80, on_np_stop, NULL);
    lv_obj_set_pos(b, 248, 290);
    b = make_btn(right, "NEXT " LV_SYMBOL_NEXT, 104, 52, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_np_step, (void *)(intptr_t)1);
    lv_obj_set_pos(b, 352, 290);

    /* Volume Bar */
    lv_obj_t *vh = lv_label_create(right);
    lv_label_set_text(vh, "SPEAKER VOLUME (ES8311 DAC)");
    lv_obj_set_pos(vh, 0, 360);
    lv_obj_set_style_text_color(vh, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(vh, &lv_font_montserrat_12, LV_PART_MAIN);

    b = make_btn(right, LV_SYMBOL_VOLUME_MID "  -10%", 116, 46, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_vol_delta, (void *)(intptr_t)-10);
    lv_obj_set_pos(b, 0, 384);
    s_lbl_vol = lv_label_create(right);
    lv_obj_set_pos(s_lbl_vol, 194, 396);
    lv_obj_set_style_text_color(s_lbl_vol, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_vol, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_label_set_text(s_lbl_vol, "75%");
    b = make_btn(right, LV_SYMBOL_VOLUME_MAX "  +10%", 116, 46, UI_COL_SURFACE_ALT, UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, on_vol_delta, (void *)(intptr_t)10);
    lv_obj_set_pos(b, 340, 384);

    refresh_items_list_ui();
}

static void build_media_pane(lv_obj_t *pane)
{
    build_list_panel(pane, 8, 4, 514, 474,
                     "MOVIES", JF_FILTER_MOVIES, "SHOWS", JF_FILTER_SHOWS, "PHOTOS", JF_FILTER_PHOTOS);

    lv_obj_t *right = make_card(pane, 530, 4, 486, 474);
    lv_obj_set_style_pad_all(right, 14, LV_PART_MAIN);

    lv_obj_t *art_box = lv_obj_create(right);
    lv_obj_remove_flag(art_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(art_box, 0, 0);
    lv_obj_set_size(art_box, JF_ART_W + 4, JF_ART_H + 4);
    lv_obj_set_style_bg_color(art_box, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_border_color(art_box, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_border_width(art_box, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(art_box, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(art_box, 1, LV_PART_MAIN);

    s_img_art = lv_image_create(art_box);
    lv_obj_center(s_img_art);
    if (s_art_fb) lv_image_set_src(s_img_art, &s_art_dsc);

    s_lbl_med_title = lv_label_create(right);
    lv_obj_set_pos(s_lbl_med_title, 236, 4);
    lv_obj_set_width(s_lbl_med_title, 220);
    lv_label_set_long_mode(s_lbl_med_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_lbl_med_title, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_med_title, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_label_set_text(s_lbl_med_title, "Select a Movie, Show or Photo");

    s_lbl_med_meta = lv_label_create(right);
    lv_obj_set_pos(s_lbl_med_meta, 236, 74);
    lv_obj_set_width(s_lbl_med_meta, 220);
    lv_obj_set_style_text_color(s_lbl_med_meta, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_med_meta, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_med_meta, "");

    s_lbl_med_ov = lv_label_create(right);
    lv_obj_set_pos(s_lbl_med_ov, 0, 236);
    lv_obj_set_width(s_lbl_med_ov, 456);
    lv_obj_set_height(s_lbl_med_ov, 146);
    lv_label_set_long_mode(s_lbl_med_ov, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_lbl_med_ov, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_med_ov, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_med_ov, "Tap Movies, Shows or Photos to browse your Jellyfin server.");

    s_btn_med_act = make_btn(right, LV_SYMBOL_PLAY " CAST TO LAN PLAYER", 456, 52,
                             UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, UI_COL_TEXT, on_media_action, NULL);
    lv_obj_set_pos(s_btn_med_act, 0, 392);

    /* Fullscreen Photo Modal Overlay */
    s_photo_modal = lv_obj_create(pane);
    lv_obj_remove_flag(s_photo_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_photo_modal, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(s_photo_modal, 0, 0);
    lv_obj_set_size(s_photo_modal, UI_SCREEN_WIDTH, UI_CONTENT_HEIGHT - 56);
    lv_obj_set_style_bg_color(s_photo_modal, lv_color_hex(0x06070B), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_photo_modal, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_photo_modal, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_photo_modal, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(s_photo_modal, on_close_photo_modal, LV_EVENT_CLICKED, NULL);

    s_photo_img = lv_image_create(s_photo_modal);
    lv_obj_center(s_photo_img);
    if (s_photo_fb) lv_image_set_src(s_photo_img, &s_photo_dsc);

    refresh_items_list_ui();
}

static void build_remote_pane(lv_obj_t *pane)
{
    lv_obj_t *left = make_card(pane, 8, 4, 430, 474);
    lv_obj_set_style_pad_all(left, 14, LV_PART_MAIN);

    lv_obj_t *h1 = lv_label_create(left);
    lv_label_set_text(h1, "ACTIVE LAN JELLYFIN PLAYERS");
    lv_obj_set_pos(h1, 0, 0);
    lv_obj_set_style_text_color(h1, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_text_font(h1, &lv_font_montserrat_14, LV_PART_MAIN);

    lv_obj_t *bs = make_btn(left, LV_SYMBOL_REFRESH " SCAN SESSIONS", 160, 34,
                            UI_COL_SURFACE_ALT, UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, on_scan_sessions, NULL);
    lv_obj_set_pos(bs, 0, 26);

    for (int i = 0; i < 6; i++) {
        lv_obj_t *row = make_btn(left, NULL, 400, 56, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT,
                                 on_select_session, (void *)(intptr_t)i);
        lv_obj_set_pos(row, 0, 72 + i * 62);
        lv_obj_set_style_pad_hor(row, 10, LV_PART_MAIN);
        lv_obj_t *l = lv_label_create(row);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(l, 378);
        lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
        s_sess_btns[i] = row;
        s_sess_lbls[i] = l;
    }

    lv_obj_t *right = make_card(pane, 446, 4, 570, 474);
    lv_obj_set_style_pad_all(right, 18, LV_PART_MAIN);

    s_lbl_rem_target = lv_label_create(right);
    lv_obj_set_pos(s_lbl_rem_target, 0, 0);
    lv_obj_set_style_text_color(s_lbl_rem_target, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_rem_target, &lv_font_montserrat_18, LV_PART_MAIN);

    s_lbl_rem_np = lv_label_create(right);
    lv_obj_set_pos(s_lbl_rem_np, 0, 34);
    lv_obj_set_width(s_lbl_rem_np, 530);
    lv_label_set_long_mode(s_lbl_rem_np, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_lbl_rem_np, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_rem_np, &lv_font_montserrat_14, LV_PART_MAIN);

    lv_obj_t *b;
    b = make_btn(right, LV_SYMBOL_PREV " PREV", 168, 72, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_remote_cmd, (void *)"PreviousTrack");
    lv_obj_set_pos(b, 0, 118);
    b = make_btn(right, LV_SYMBOL_PLAY " / " LV_SYMBOL_PAUSE, 178, 72, UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, UI_COL_TEXT, on_remote_cmd, (void *)"PlayPause");
    lv_obj_set_pos(b, 178, 118);
    b = make_btn(right, "NEXT " LV_SYMBOL_NEXT, 168, 72, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_remote_cmd, (void *)"NextTrack");
    lv_obj_set_pos(b, 366, 118);

    b = make_btn(right, LV_SYMBOL_STOP " STOP", 168, 66, 0x3A1818, 0xD32F2F, 0xFF8A80, on_remote_cmd, (void *)"Stop");
    lv_obj_set_pos(b, 0, 204);
    b = make_btn(right, "REWIND", 178, 66, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_remote_cmd, (void *)"Rewind");
    lv_obj_set_pos(b, 178, 204);
    b = make_btn(right, "FAST FWD", 168, 66, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_remote_cmd, (void *)"FastForward");
    lv_obj_set_pos(b, 366, 204);

    b = make_btn(right, LV_SYMBOL_VOLUME_MID " VOL -", 168, 66, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, on_remote_cmd, (void *)"CMD:VolumeDown");
    lv_obj_set_pos(b, 0, 286);
    b = make_btn(right, LV_SYMBOL_MUTE " MUTE", 178, 66, UI_COL_SURFACE_ALT, UI_ACCENT_PHOTO, UI_ACCENT_PHOTO, on_remote_cmd, (void *)"CMD:ToggleMute");
    lv_obj_set_pos(b, 178, 286);
    b = make_btn(right, LV_SYMBOL_VOLUME_MAX " VOL +", 168, 66, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, on_remote_cmd, (void *)"CMD:VolumeUp");
    lv_obj_set_pos(b, 366, 286);

    refresh_sessions_ui();
    if (s_connected && s_session_count == 0) {
        jf_job_t j = { .type = JF_JOB_LOAD_SESSIONS };
        start_api_job(&j);
    }
}

static void build_setup_pane(lv_obj_t *pane)
{
    lv_obj_t *card = make_card(pane, 8, 4, 1008, 474);
    lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);

    lv_obj_t *h = lv_label_create(card);
    lv_label_set_text(h, "JELLYFIN SERVER CONFIGURATION (SAVED TO NVS)");
    lv_obj_set_pos(h, 0, 0);
    lv_obj_set_style_text_color(h, lv_color_hex(UI_ACCENT_JELLYFIN), LV_PART_MAIN);
    lv_obj_set_style_text_font(h, &lv_font_montserrat_16, LV_PART_MAIN);

    wifi_mgr_status_t ws = { 0 };
    wifi_manager_get_status(&ws);
    lv_obj_t *tip = lv_label_create(card);
    char tipb[160];
    snprintf(tipb, sizeof(tipb),
             "Tip: Tap a field below to type on-screen, OR paste your Jellyfin URL + API Key from PC at http://%s/",
             ws.ip_str[0] ? ws.ip_str : "<ESP-IP>");
    lv_label_set_text(tip, tipb);
    lv_obj_set_pos(tip, 0, 26);
    lv_obj_set_style_text_color(tip, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(tip, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Field 1: Server URL */
    lv_obj_t *l1 = lv_label_create(card);
    lv_label_set_text(l1, "Server URL (e.g. http://192.168.178.193:8096)");
    lv_obj_set_pos(l1, 0, 54);
    lv_obj_set_style_text_color(l1, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(l1, &lv_font_montserrat_12, LV_PART_MAIN);

    s_ta_url = lv_textarea_create(card);
    lv_textarea_set_one_line(s_ta_url, true);
    lv_obj_set_pos(s_ta_url, 0, 72);
    lv_obj_set_size(s_ta_url, 520, 40);
    lv_textarea_set_text(s_ta_url, s_cfg.url);
    lv_obj_add_event_cb(s_ta_url, on_ta_focus, LV_EVENT_FOCUSED, NULL);

    /* Field 2: Username */
    lv_obj_t *l2 = lv_label_create(card);
    lv_label_set_text(l2, "Username");
    lv_obj_set_pos(l2, 540, 54);
    lv_obj_set_style_text_color(l2, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(l2, &lv_font_montserrat_12, LV_PART_MAIN);

    s_ta_user = lv_textarea_create(card);
    lv_textarea_set_one_line(s_ta_user, true);
    lv_obj_set_pos(s_ta_user, 540, 72);
    lv_obj_set_size(s_ta_user, 434, 40);
    lv_textarea_set_text(s_ta_user, s_cfg.user);
    lv_obj_add_event_cb(s_ta_user, on_ta_focus, LV_EVENT_FOCUSED, NULL);

    /* Field 3: Password or API Key */
    lv_obj_t *l3 = lv_label_create(card);
    lv_label_set_text(l3, "Password (for Login) OR Jellyfin API Key (leave blank to reuse saved token)");
    lv_obj_set_pos(l3, 0, 122);
    lv_obj_set_style_text_color(l3, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(l3, &lv_font_montserrat_12, LV_PART_MAIN);

    s_ta_pass = lv_textarea_create(card);
    lv_textarea_set_one_line(s_ta_pass, true);
    lv_textarea_set_password_mode(s_ta_pass, true);
    lv_obj_set_pos(s_ta_pass, 0, 140);
    lv_obj_set_size(s_ta_pass, 520, 40);
    lv_textarea_set_placeholder_text(s_ta_pass, s_cfg.token[0] ? "(Saved token active)" : "Enter password or API key");
    lv_obj_add_event_cb(s_ta_pass, on_ta_focus, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *b1 = make_btn(card, "LOGIN (USER + PASS)", 210, 42, UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, UI_COL_TEXT,
                            on_setup_connect, (void *)(intptr_t)1);
    lv_obj_set_pos(b1, 540, 139);
    lv_obj_t *b2 = make_btn(card, "CONNECT (API KEY)", 210, 42, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_ACCENT_SETUP,
                            on_setup_connect, (void *)(intptr_t)0);
    lv_obj_set_pos(b2, 762, 139);

    s_lbl_setup_st = lv_label_create(card);
    lv_obj_set_pos(s_lbl_setup_st, 0, 196);
    lv_obj_set_width(s_lbl_setup_st, 960);
    lv_obj_set_style_text_color(s_lbl_setup_st, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_setup_st, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_label_set_text(s_lbl_setup_st, s_server_info);

    s_kb = lv_keyboard_create(card);
    lv_obj_set_size(s_kb, 974, 215);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb, on_kb_done, LV_EVENT_ALL, NULL);
}

static void switch_tab(jf_tab_t t)
{
    jf_tab_t prev = s_tab;
    s_tab = t;
    for (int i = 0; i < 4; i++) {
        if (s_btn_tabs[i]) {
            bool act = (i == (int)t);
            lv_obj_set_style_bg_color(s_btn_tabs[i], lv_color_hex(act ? UI_ACCENT_JELLYFIN : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_tabs[i], 0), lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
        }
    }
    if (!s_pane_host) return;
    lv_obj_clean(s_pane_host);
    clear_pane_ptrs();
    s_prev_state_gen = 0xFFFFFFFFU;
    s_prev_art_gen = 0xFFFFFFFFU;

    switch (t) {
    case JF_TAB_MUSIC:  build_music_pane(s_pane_host); break;
    case JF_TAB_MEDIA:  build_media_pane(s_pane_host); break;
    case JF_TAB_REMOTE: build_remote_pane(s_pane_host); break;
    case JF_TAB_SETUP:  build_setup_pane(s_pane_host); break;
    }

    if (s_connected && prev != t && (t == JF_TAB_MUSIC || t == JF_TAB_MEDIA)) {
        s_parent_id[0] = '\0';
        s_parent_title[0] = '\0';
        jf_job_t j = { .type = JF_JOB_LOAD_ITEMS, .filter = (t == JF_TAB_MUSIC) ? s_music_filter : s_media_filter };
        start_api_job(&j);
    }
}

/* -------------------- Periodic UI Sync Timer -------------------- */

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    ensure_mux();

    /* Auto-advance to next audio track when current finishes cleanly */
    if (s_audio_auto_next) {
        s_audio_auto_next = false;
        int next_idx = -1;
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (s_items && s_item_count > 0 && s_now_track_idx >= 0) {
            int nxt = (s_now_track_idx + 1) % (int)s_item_count;
            if (strcmp(s_items[nxt].type, "Audio") == 0) next_idx = nxt;
        }
        xSemaphoreGive(s_mux);
        if (next_idx >= 0) start_audio_track(next_idx);
    }

    xSemaphoreTake(s_mux, portMAX_DELAY);
    uint32_t sgen = s_state_gen;
    uint32_t agen = s_art_gen;
    uint32_t pgen = s_photo_gen;
    bool conn = s_connected;
    char sinfo[80], smsg[112];
    snprintf(sinfo, sizeof(sinfo), "%s", s_server_info);
    snprintf(smsg, sizeof(smsg), "%s", s_status_msg);
    bool has_np = s_has_now_track;
    jf_item_t np = s_now_track;
    xSemaphoreGive(s_mux);

    if (sgen != s_prev_state_gen) {
        s_prev_state_gen = sgen;
        if (s_lbl_conn) {
            lv_label_set_text(s_lbl_conn, conn ? sinfo : "OFFLINE / SETUP");
            lv_obj_set_style_text_color(s_lbl_conn, lv_color_hex(conn ? UI_ACCENT_SETUP : UI_ACCENT_PHOTO), LV_PART_MAIN);
        }
        if (s_lbl_bar_status) lv_label_set_text(s_lbl_bar_status, smsg);
        if (s_lbl_setup_st) {
            char sb[200];
            snprintf(sb, sizeof(sb), "Server: %s\nStatus: %s", sinfo, smsg);
            lv_label_set_text(s_lbl_setup_st, sb);
        }
        if (s_tab == JF_TAB_MUSIC || s_tab == JF_TAB_MEDIA) refresh_items_list_ui();
        else if (s_tab == JF_TAB_REMOTE) refresh_sessions_ui();
    }

    if (agen != s_prev_art_gen) {
        s_prev_art_gen = agen;
        if (s_img_art && s_art_ready) lv_obj_invalidate(s_img_art);
    }

    if (pgen != s_prev_photo_gen) {
        s_prev_photo_gen = pgen;
        if (s_photo_modal && s_photo_img && s_photo_ready) {
            lv_obj_remove_flag(s_photo_modal, LV_OBJ_FLAG_HIDDEN);
            lv_obj_invalidate(s_photo_img);
        }
    }

    if (s_tab == JF_TAB_MUSIC) {
        if (s_lbl_np_title && has_np) lv_label_set_text(s_lbl_np_title, np.name);
        if (s_lbl_np_sub && has_np) {
            char sub[120];
            snprintf(sub, sizeof(sub), "%s\n%s", np.sub, np.album);
            lv_label_set_text(s_lbl_np_sub, sub);
        }
        if (s_btn_play) {
            bool active = (s_audio_running && !s_audio_paused);
            lv_label_set_text(lv_obj_get_child(s_btn_play, 0), active ? LV_SYMBOL_PAUSE " PAUSE" : LV_SYMBOL_PLAY " PLAY");
        }
        if (s_lbl_vol) {
            char vb[12];
            snprintf(vb, sizeof(vb), "%d%%", (int)s_audio_vol);
            lv_label_set_text(s_lbl_vol, vb);
        }
        if (s_lbl_np_time && s_bar_np) {
            uint32_t el = s_audio_elapsed_s;
            uint32_t tot = np.run_sec;
            char tb[32];
            snprintf(tb, sizeof(tb), "%u:%02u / %u:%02u",
                     (unsigned)(el / 60U), (unsigned)(el % 60U),
                     (unsigned)(tot / 60U), (unsigned)(tot % 60U));
            lv_label_set_text(s_lbl_np_time, tb);
            int pct = (tot > 0) ? (int)((el * 100U) / tot) : 0;
            if (pct > 100) pct = 100;
            lv_bar_set_value(s_bar_np, pct, LV_ANIM_OFF);
        }
        for (int i = 0; i < JF_VU_BARS; i++) {
            if (!s_vu_objs[i]) continue;
            int h = 6 + ((int)s_vu_bars[i] * 68) / 100;
            lv_obj_set_size(s_vu_objs[i], 12, h);
            lv_obj_set_y(s_vu_objs[i], 74 - h);
        }
    }
}

/* -------------------- App Lifecycle -------------------- */

static void jellyfin_open(lv_obj_t *parent)
{
    ensure_mux();
    init_styles();
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    wifi_manager_get_jellyfin_cfg(&s_cfg);

    if (!s_items)    s_items    = (jf_item_t *)heap_caps_calloc(JF_MAX_ITEMS, sizeof(jf_item_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_sessions) s_sessions = (jf_session_t *)heap_caps_calloc(JF_MAX_SESSIONS, sizeof(jf_session_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_art_fb)   s_art_fb   = (uint16_t *)heap_caps_calloc(JF_ART_W * JF_ART_H, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_photo_fb) s_photo_fb = (uint16_t *)heap_caps_calloc(JF_PHOTO_W * JF_PHOTO_H, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    memset(&s_art_dsc, 0, sizeof(s_art_dsc));
    s_art_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_art_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_art_dsc.header.w = JF_ART_W;
    s_art_dsc.header.h = JF_ART_H;
    s_art_dsc.header.stride = JF_ART_W * 2;
    s_art_dsc.data_size = JF_ART_BYTES;
    s_art_dsc.data = (const uint8_t *)s_art_fb;

    memset(&s_photo_dsc, 0, sizeof(s_photo_dsc));
    s_photo_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_photo_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_photo_dsc.header.w = JF_PHOTO_W;
    s_photo_dsc.header.h = JF_PHOTO_H;
    s_photo_dsc.header.stride = JF_PHOTO_W * 2;
    s_photo_dsc.data_size = JF_PHOTO_BYTES;
    s_photo_dsc.data = (const uint8_t *)s_photo_fb;

    /* Top Bar */
    lv_obj_t *bar = make_card(parent, 8, 4, 1008, 46);
    lv_obj_set_style_pad_hor(bar, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(bar, 4, LV_PART_MAIN);

    static const char *TABS[4] = { LV_SYMBOL_AUDIO " MUSIC", LV_SYMBOL_VIDEO " MEDIA", LV_SYMBOL_WIFI " REMOTE", LV_SYMBOL_SETTINGS " SETUP" };
    for (int i = 0; i < 4; i++) {
        s_btn_tabs[i] = make_btn(bar, TABS[i], 106, 34, UI_COL_SURFACE_ALT, UI_ACCENT_JELLYFIN, UI_COL_TEXT,
                                 on_tab_click, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_tabs[i], i * 112, 0);
    }

    s_lbl_conn = lv_label_create(bar);
    lv_obj_set_pos(s_lbl_conn, 460, 2);
    lv_obj_set_width(s_lbl_conn, 430);
    lv_label_set_long_mode(s_lbl_conn, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_conn, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_conn, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_conn, "Jellyfin LAN");

    s_lbl_bar_status = lv_label_create(bar);
    lv_obj_set_pos(s_lbl_bar_status, 460, 18);
    lv_obj_set_width(s_lbl_bar_status, 430);
    lv_label_set_long_mode(s_lbl_bar_status, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_bar_status, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_bar_status, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_bar_status, s_status_msg);

    lv_obj_t *brf = make_btn(bar, LV_SYMBOL_REFRESH, 40, 34, UI_COL_SURFACE_ALT, UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, on_refresh_btn, NULL);
    lv_obj_set_pos(brf, 946, 0);

    s_pane_host = lv_obj_create(parent);
    lv_obj_remove_flag(s_pane_host, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_pane_host, 0, 54);
    lv_obj_set_size(s_pane_host, UI_SCREEN_WIDTH, UI_CONTENT_HEIGHT - 54);
    lv_obj_set_style_bg_opa(s_pane_host, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_pane_host, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_pane_host, 0, LV_PART_MAIN);

    /* Open directly on MUSIC if already configured, else SETUP */
    switch_tab(s_cfg.token[0] ? JF_TAB_MUSIC : JF_TAB_SETUP);

    if (wifi_manager_is_connected() && s_cfg.token[0] && !s_connected) {
        jf_job_t j = { .type = JF_JOB_CONNECT_TOKEN };
        start_api_job(&j);
    }

    s_ui_timer = lv_timer_create(ui_timer_cb, 80, NULL);
}

static void jellyfin_close(void)
{
    if (s_ui_timer) { lv_timer_delete(s_ui_timer); s_ui_timer = NULL; }
    stop_audio_playback(true);

    /* Wait briefly for any in-flight REST worker before freeing PSRAM buffers */
    for (int i = 0; i < 40 && s_api_busy; i++) vTaskDelay(pdMS_TO_TICKS(25));

    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_api_busy) {
        free(s_items);    s_items = NULL;    s_item_count = 0;
        free(s_sessions); s_sessions = NULL; s_session_count = 0;
        free(s_art_fb);   s_art_fb = NULL;   s_art_ready = false;
        free(s_photo_fb); s_photo_fb = NULL; s_photo_ready = false;
    }
    xSemaphoreGive(s_mux);

    s_pane_host = s_lbl_conn = s_lbl_bar_status = NULL;
    memset(s_btn_tabs, 0, sizeof(s_btn_tabs));
    clear_pane_ptrs();
}

static const app_desc_t s_desc = {
    .id = APP_ID_JELLYFIN,
    .title = "Jellyfin",
    .subtitle = "LAN music streaming (ES8311), media & TV remote",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_PLAY,
    .accent_hex = UI_ACCENT_JELLYFIN,
    .on_open = jellyfin_open,
    .on_close = jellyfin_close,
};

const app_desc_t *app_jellyfin_desc(void)
{
    return &s_desc;
}
