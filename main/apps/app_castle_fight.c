#include "app_registry.h"
#include "ui_theme.h"
#include "lcd7b.h"
#include "core/cf_engine.h"
#include "core/wifi_manager.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "cJSON.h"
#include "driver/jpeg_decode.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "app_cf";

/* Embedded hand-painted 1024x400 Warcraft battlefield JPEG (shared with Android!) */
extern const uint8_t cf_map_bg_jpg_start[] asm("_binary_cf_map_bg_jpg_start");
extern const uint8_t cf_map_bg_jpg_end[]   asm("_binary_cf_map_bg_jpg_end");

/* Exact multiple-of-16 dimensions for zero-copy ESP32-P4 Hardware JPEG decode */
#define CF_CANVAS_W  1024
#define CF_CANVAS_H  400

#define CF_COL_BG       0x0A0D14
#define CF_COL_CARD     0x131926
#define CF_COL_CARD_ALT 0x1D2638
#define CF_COL_BORDER   0x36435E
#define CF_COL_GOLD     0xF4C452
#define CF_COL_BLUE     0x4B9EFF
#define CF_COL_RED      0xEF5350
#define CF_COL_GREEN    0x4ADE80
#define CF_COL_CYAN     0x4DD0E1
#define CF_COL_TEXT     0xF2F5FA
#define CF_COL_MUTED    0x94A3B8

#define CF_MAX_PARTICLES 64

typedef struct {
    bool active;
    float x, y;
    float vx, vy;
    float life, max_life;
    uint16_t col;
    uint8_t size;
} cf_particle_t;

typedef enum {
    SFX_NONE = 0,
    SFX_BUILD,
    SFX_SELL,
    SFX_GOLD,
    SFX_CASTLE_HIT,
    SFX_RESCUE,
    SFX_VICTORY,
    SFX_DEFEAT,
} cf_sfx_t;

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

static inline uint16_t hex565(uint32_t hex)
{
    return rgb565((uint8_t)((hex >> 16) & 0xFF), (uint8_t)((hex >> 8) & 0xFF), (uint8_t)(hex & 0xFF));
}

/* Fast 5-bit alpha blend (a5 = 0..32) on RGB565 pixels */
static inline uint16_t blend565(uint16_t bg, uint16_t fg, uint8_t a5)
{
    if (a5 == 0) return bg;
    if (a5 >= 32) return fg;
    uint32_t ia = 32U - a5;
    uint32_t r = (((fg >> 11) & 0x1FU) * a5 + ((bg >> 11) & 0x1FU) * ia) >> 5;
    uint32_t g = (((fg >>  5) & 0x3FU) * a5 + ((bg >>  5) & 0x3FU) * ia) >> 5;
    uint32_t b = (( fg        & 0x1FU) * a5 + ( bg        & 0x1FU) * ia) >> 5;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* Exact Android race colors (matching GameConfig.java) */
static const uint32_t RACE_PRIMARY_HEX[3] = { 0x3B82F6, 0xD9483B, 0x8E44AD };
static const uint32_t RACE_ACCENT_HEX[3]  = { 0xF4C452, 0xFF9800, 0x39E6A2 };

/* -------------------- Game, Visual FX, Audio & Network State -------------------- */

static SemaphoreHandle_t s_mux = NULL;
static cf_game_t s_game;
static cf_net_mode_t s_mode = CF_MODE_VS_AI;
static uint8_t s_my_side = 0;
static int8_t s_sel_bld = 0;
static uint8_t s_pick_race = CF_RACE_HUMAN;
static uint8_t s_pick_diff = 1;

/* Visual FX state (matching Android BattlefieldView) */
static float s_anim_clock = 0.0f;
static float s_screen_shake = 0.0f;
static float s_castle_hurt[2] = { 0.0f, 0.0f };
static int8_t s_flash_gx = -1, s_flash_gy = -1;
static float s_flash_timer = 0.0f;
static cf_particle_t s_parts[CF_MAX_PARTICLES];
static int16_t s_prev_chp[2] = { CF_CASTLE_MAX_HP, CF_CASTLE_MAX_HP };
static int32_t s_prev_gold[2] = { 200, 200 };
static cf_phase_t s_prev_phase = CF_PHASE_LOBBY;
static float s_prev_rflash[2] = { 0.0f, 0.0f };
static uint32_t s_fx_rng = 0x51A7F00DU;

/* Onboard ES8311 Battle SFX */
static volatile bool s_sfx_enabled = true;
static volatile bool s_sfx_run = false;
static QueueHandle_t s_sfx_q = NULL;
static TaskHandle_t s_sfx_task = NULL;
static esp_codec_dev_handle_t s_dac = NULL;

/* LAN networking */
static volatile bool s_net_run = false;
static TaskHandle_t s_net_task = NULL;
static bool s_peer_connected = false;
static char s_net_status[88] = "Solo Mode";
static char s_disc_ip[32] = "";
static char s_disc_name[32] = "";
static uint8_t s_disc_race = 0;
static uint32_t s_disc_seen_ms = 0;
static char s_join_target_ip[32] = "";
static char s_out_cmd[128] = "";
static bool s_has_out_cmd = false;

/* PSRAM Buffers & LVGL handles */
static uint16_t *s_fb = NULL;
static uint16_t *s_bg_fb = NULL;
static lv_obj_t *s_canvas = NULL;
static lv_timer_t *s_timer = NULL;
static uint32_t s_last_tick_ms = 0;

/* Top HUD */
static lv_obj_t *s_bar_hp_l = NULL;
static lv_obj_t *s_bar_hp_r = NULL;
static lv_obj_t *s_lbl_hp_l = NULL;
static lv_obj_t *s_lbl_hp_r = NULL;
static lv_obj_t *s_lbl_mid = NULL;
static lv_obj_t *s_lbl_gold = NULL;
static lv_obj_t *s_btn_sfx = NULL;

/* Bottom Build HUD */
static lv_obj_t *s_btn_bld[CF_BLD_COUNT];
static lv_obj_t *s_lbl_bld[CF_BLD_COUNT];
static lv_obj_t *s_btn_sell = NULL;
static lv_obj_t *s_btn_rescue = NULL;

/* Lobby / GameOver overlay */
static lv_obj_t *s_overlay = NULL;
static lv_obj_t *s_ov_title = NULL;
static lv_obj_t *s_ov_sub = NULL;
static lv_obj_t *s_btn_races[CF_RACE_COUNT];
static lv_obj_t *s_btn_diffs[3];
static lv_obj_t *s_btn_join_host = NULL;
static lv_obj_t *s_lbl_lan_info = NULL;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

static uint32_t fx_rand(void)
{
    uint32_t x = s_fx_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    s_fx_rng = x ? x : 0xBEEFCAFEU;
    return s_fx_rng;
}

static void ensure_mux(void)
{
    if (!s_mux) s_mux = xSemaphoreCreateMutex();
}

/* -------------------- Synthesized ES8311 Battle SFX -------------------- */

static void play_sfx(cf_sfx_t sfx)
{
    if (!s_sfx_enabled || !s_sfx_q || sfx == SFX_NONE) return;
    uint8_t v = (uint8_t)sfx;
    xQueueSend(s_sfx_q, &v, 0);
}

static void cf_sfx_task_fn(void *arg)
{
    (void)arg;
    const int sr = 16000;
    const int max_samples = 4800; /* 300ms max burst */
    int16_t *pcm = heap_caps_malloc((size_t)max_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) pcm = malloc((size_t)max_samples * sizeof(int16_t));

    uint8_t id = 0;
    while (s_sfx_run) {
        if (!s_sfx_q || xQueueReceive(s_sfx_q, &id, pdMS_TO_TICKS(80)) != pdTRUE) continue;
        if (!s_sfx_enabled || !pcm) continue;

        if (!s_dac) s_dac = lcd7b_codec(false);
        if (!s_dac) continue;

        int n = 1600;
        uint32_t ns = 0x91827364U;
        if (id == SFX_BUILD) {
            n = 1400;
            for (int i = 0; i < n; i++) {
                float t = (float)i / (float)sr;
                float env = expf(-t * 28.0f);
                float f = 145.0f - 65.0f * (t / 0.09f);
                pcm[i] = (int16_t)(sinf(6.28318f * f * t) * env * 14000.0f);
            }
        } else if (id == SFX_SELL || id == SFX_GOLD) {
            n = 2200;
            for (int i = 0; i < n; i++) {
                float t = (float)i / (float)sr;
                float f = (i < 900) ? 988.0f : 1318.5f;
                float env = expf(-((i < 900) ? t : (t - 0.056f)) * 22.0f);
                pcm[i] = (int16_t)(sinf(6.28318f * f * t) * env * 9500.0f);
            }
        } else if (id == SFX_CASTLE_HIT) {
            n = 2000;
            for (int i = 0; i < n; i++) {
                float t = (float)i / (float)sr;
                float env = expf(-t * 18.0f);
                ns = ns * 1664525U + 1013904223U;
                float noise = ((float)(int32_t)(ns >> 16) / 32768.0f) - 1.0f;
                float boom = sinf(6.28318f * 72.0f * t);
                pcm[i] = (int16_t)((boom * 0.65f + noise * 0.35f) * env * 14500.0f);
            }
        } else if (id == SFX_RESCUE) {
            n = 4600;
            for (int i = 0; i < n; i++) {
                float t = (float)i / (float)sr;
                float env = expf(-t * 7.5f);
                ns = ns * 1664525U + 1013904223U;
                float noise = ((float)(int32_t)(ns >> 16) / 32768.0f) - 1.0f;
                float zap = sinf(6.28318f * (620.0f - 480.0f * t) * t);
                pcm[i] = (int16_t)((zap * 0.45f + noise * 0.55f) * env * 17000.0f);
            }
        } else if (id == SFX_VICTORY || id == SFX_DEFEAT) {
            n = 4800;
            static const float VNOTES[3] = { 523.25f, 659.25f, 783.99f };
            static const float DNOTES[3] = { 311.13f, 277.18f, 220.00f };
            const float *nt = (id == SFX_VICTORY) ? VNOTES : DNOTES;
            for (int i = 0; i < n; i++) {
                int seg = (i * 3) / n;
                if (seg > 2) seg = 2;
                float lt = (float)(i - seg * (n / 3)) / (float)sr;
                float env = expf(-lt * 8.0f);
                pcm[i] = (int16_t)(sinf(6.28318f * nt[seg] * lt) * env * 13000.0f);
            }
        }

        esp_codec_dev_sample_info_t fs = { .bits_per_sample = 16, .channel = 1, .sample_rate = (uint32_t)sr };
        if (esp_codec_dev_open(s_dac, &fs) == ESP_OK) {
            esp_codec_dev_set_out_vol(s_dac, 78);
            esp_codec_dev_write(s_dac, pcm, n * (int)sizeof(int16_t));
            esp_codec_dev_close(s_dac);
        }
    }

    free(pcm);
    s_sfx_task = NULL;
    vTaskDelete(NULL);
}

/* -------------------- Hardware JPEG Decode for Embedded Painted Map -------------------- */

static bool decode_embedded_map_bg(uint16_t *dst_fb)
{
    const size_t jpg_sz = (size_t)(cf_map_bg_jpg_end - cf_map_bg_jpg_start);
    if (!dst_fb || jpg_sz < 64) return false;

    jpeg_decoder_handle_t dec = NULL;
    jpeg_decode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 250 };
    if (jpeg_new_decoder_engine(&ecfg, &dec) != ESP_OK) return false;

    size_t in_cap = 0, out_cap = 0;
    jpeg_decode_memory_alloc_cfg_t tx = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t rx = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };

    uint8_t *jin = (uint8_t *)jpeg_alloc_decoder_mem(jpg_sz + 64, &tx, &in_cap);
    if (!jin) { jpeg_del_decoder_engine(dec); return false; }
    memcpy(jin, cf_map_bg_jpg_start, jpg_sz);

    jpeg_decode_picture_info_t info = { 0 };
    if (jpeg_decoder_get_info(jin, (uint32_t)jpg_sz, &info) != ESP_OK || info.width == 0 || info.height == 0) {
        free(jin);
        jpeg_del_decoder_engine(dec);
        return false;
    }

    uint32_t aw = (info.width + 15U) & ~15U;
    uint32_t ah = (info.height + 15U) & ~15U;
    size_t need = (size_t)aw * (size_t)ah * 2U;
    uint8_t *jout = (uint8_t *)jpeg_alloc_decoder_mem(need, &rx, &out_cap);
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
    bool ok = (jpeg_decoder_process(dec, &dcfg, jin, (uint32_t)jpg_sz, jout, (uint32_t)out_cap, &out_sz) == ESP_OK);
    free(jin);
    jpeg_del_decoder_engine(dec);

    if (ok) {
        const uint16_t *src = (const uint16_t *)jout;
        if (aw == CF_CANVAS_W && ah == CF_CANVAS_H) {
            memcpy(dst_fb, src, CF_CANVAS_W * CF_CANVAS_H * sizeof(uint16_t));
        } else {
            for (int y = 0; y < CF_CANVAS_H; y++) {
                uint32_t sy = ((uint32_t)y * info.height) / CF_CANVAS_H;
                const uint16_t *srow = &src[sy * aw];
                uint16_t *drow = &dst_fb[y * CF_CANVAS_W];
                for (int x = 0; x < CF_CANVAS_W; x++) {
                    uint32_t sx = ((uint32_t)x * info.width) / CF_CANVAS_W;
                    drow[x] = srow[sx];
                }
            }
        }
        ESP_LOGI(TAG, "Hardware-decoded painted battlefield map (%ux%u)", (unsigned)info.width, (unsigned)info.height);
    }
    free(jout);
    return ok;
}

static void build_fallback_bg(uint16_t *bg)
{
    for (int y = 0; y < CF_CANVAS_H; y++) {
        uint16_t *row = &bg[y * CF_CANVAS_W];
        for (int x = 0; x < CF_CANVAS_W; x++) {
            float t = (float)x / (float)CF_CANVAS_W;
            uint8_t r = (uint8_t)(16 + (int)(22.0f * t));
            uint8_t g = (uint8_t)(25 + (int)(10.0f * (1.0f - fabsf(t - 0.5f) * 2.0f)));
            uint8_t b = (uint8_t)(41 - (int)(16.0f * t));
            row[x] = rgb565(r, g, b);
        }
    }
}

/* -------------------- Particle Engine -------------------- */

static void spawn_burst(float wx, float wy, uint32_t hex_col, int count, float speed, uint8_t sz)
{
    uint16_t c = hex565(hex_col);
    for (int k = 0; k < count; k++) {
        int slot = -1;
        for (int i = 0; i < CF_MAX_PARTICLES; i++) {
            if (!s_parts[i].active) { slot = i; break; }
        }
        if (slot < 0) slot = (int)(fx_rand() % CF_MAX_PARTICLES);
        float a = ((float)(fx_rand() % 360)) * 0.017453f;
        float sp = speed * (0.4f + 0.6f * ((float)(fx_rand() % 100) / 100.0f));
        s_parts[slot].active = true;
        s_parts[slot].x = wx;
        s_parts[slot].y = wy;
        s_parts[slot].vx = cosf(a) * sp;
        s_parts[slot].vy = sinf(a) * sp;
        s_parts[slot].max_life = 0.35f + 0.30f * ((float)(fx_rand() % 100) / 100.0f);
        s_parts[slot].life = s_parts[slot].max_life;
        s_parts[slot].col = c;
        s_parts[slot].size = sz;
    }
}

static void step_particles(float dt)
{
    for (int i = 0; i < CF_MAX_PARTICLES; i++) {
        if (!s_parts[i].active) continue;
        s_parts[i].x += s_parts[i].vx * dt;
        s_parts[i].y += s_parts[i].vy * dt;
        s_parts[i].vx *= 0.94f;
        s_parts[i].vy *= 0.94f;
        s_parts[i].life -= dt;
        if (s_parts[i].life <= 0.0f) s_parts[i].active = false;
    }
}

/* -------------------- LAN Network Task (TCP :8155 + UDP :8156) -------------------- */

static void queue_client_cmd(const char *cmd_line)
{
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    snprintf(s_out_cmd, sizeof(s_out_cmd), "%s\n", cmd_line);
    s_has_out_cmd = true;
    xSemaphoreGive(s_mux);
}

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void handle_client_json_locked(const char *line)
{
    cJSON *j = cJSON_Parse(line);
    if (!j) return;
    cJSON *t = cJSON_GetObjectItem(j, "t");
    if (cJSON_IsString(t)) {
        if (strcmp(t->valuestring, "join") == 0) {
            cJSON *r = cJSON_GetObjectItem(j, "r");
            uint8_t r1 = (cJSON_IsNumber(r) && r->valueint >= 0 && r->valueint < CF_RACE_COUNT)
                             ? (uint8_t)r->valueint : CF_RACE_ORC;
            s_game.race[0] = s_pick_race;
            s_game.race[1] = r1;
            cf_game_start(&s_game);
            snprintf(s_net_status, sizeof(s_net_status), "LIVE vs Android (%s)", cf_race_name(r1));
        } else if (strcmp(t->valuestring, "b") == 0) {
            cJSON *gx = cJSON_GetObjectItem(j, "x");
            cJSON *gy = cJSON_GetObjectItem(j, "y");
            cJSON *k  = cJSON_GetObjectItem(j, "k");
            if (cJSON_IsNumber(gx) && cJSON_IsNumber(gy) && cJSON_IsNumber(k)) {
                cf_game_build(&s_game, 1, (uint8_t)gx->valueint, (uint8_t)gy->valueint, (uint8_t)k->valueint);
            }
        } else if (strcmp(t->valuestring, "s") == 0) {
            cJSON *gx = cJSON_GetObjectItem(j, "x");
            cJSON *gy = cJSON_GetObjectItem(j, "y");
            if (cJSON_IsNumber(gx) && cJSON_IsNumber(gy)) {
                cf_game_sell(&s_game, 1, (uint8_t)gx->valueint, (uint8_t)gy->valueint);
            }
        } else if (strcmp(t->valuestring, "rs") == 0) {
            cf_game_rescue_strike(&s_game, 1);
        } else if (strcmp(t->valuestring, "rm") == 0) {
            cf_game_start(&s_game);
        }
    }
    cJSON_Delete(j);
}

static void cf_net_task_fn(void *arg)
{
    (void)arg;
    int srv_fd = -1, udp_fd = -1, cli_fd = -1;
    char *tx_buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tx_buf) tx_buf = malloc(4096);
    char *rx_buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rx_buf) rx_buf = malloc(4096);
    size_t rx_len = 0;

    udp_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp_fd >= 0) {
        int yes = 1;
        setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        setsockopt(udp_fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
        struct sockaddr_in uaddr = { 0 };
        uaddr.sin_family = AF_INET;
        uaddr.sin_port = htons(CF_LAN_UDP_PORT);
        uaddr.sin_addr.s_addr = htonl(INADDR_ANY);
        bind(udp_fd, (struct sockaddr *)&uaddr, sizeof(uaddr));
        set_nonblock(udp_fd);
    }

    uint32_t last_beacon_ms = 0, last_snap_ms = 0;
    cf_net_mode_t prev_mode = CF_MODE_VS_AI;

    while (s_net_run) {
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        cf_net_mode_t mode = s_mode;
        char target_ip[32];
        snprintf(target_ip, sizeof(target_ip), "%s", s_join_target_ip);
        xSemaphoreGive(s_mux);

        if (mode != prev_mode) {
            if (cli_fd >= 0) { close(cli_fd); cli_fd = -1; }
            if (srv_fd >= 0) { close(srv_fd); srv_fd = -1; }
            rx_len = 0;
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_peer_connected = false;
            xSemaphoreGive(s_mux);

            if (mode == CF_MODE_HOST_LAN && wifi_manager_is_connected()) {
                srv_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (srv_fd >= 0) {
                    int yes = 1;
                    setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
                    struct sockaddr_in saddr = { 0 };
                    saddr.sin_family = AF_INET;
                    saddr.sin_port = htons(CF_LAN_TCP_PORT);
                    saddr.sin_addr.s_addr = htonl(INADDR_ANY);
                    if (bind(srv_fd, (struct sockaddr *)&saddr, sizeof(saddr)) == 0 && listen(srv_fd, 1) == 0) {
                        set_nonblock(srv_fd);
                        wifi_mgr_status_t ws = { 0 };
                        wifi_manager_get_status(&ws);
                        xSemaphoreTake(s_mux, portMAX_DELAY);
                        snprintf(s_net_status, sizeof(s_net_status), "HOSTING %s:%d — Waiting for Android...",
                                 ws.ip_str[0] ? ws.ip_str : "LAN", CF_LAN_TCP_PORT);
                        xSemaphoreGive(s_mux);
                    } else {
                        close(srv_fd);
                        srv_fd = -1;
                        xSemaphoreTake(s_mux, portMAX_DELAY);
                        snprintf(s_net_status, sizeof(s_net_status), "TCP bind failed on :%d", CF_LAN_TCP_PORT);
                        xSemaphoreGive(s_mux);
                    }
                }
            }
            prev_mode = mode;
        }

        uint32_t tnow = now_ms();

        if (udp_fd >= 0) {
            char bbuf[160];
            struct sockaddr_in from = { 0 };
            socklen_t flen = sizeof(from);
            int rn = recvfrom(udp_fd, bbuf, sizeof(bbuf) - 1, 0, (struct sockaddr *)&from, &flen);
            if (rn > 10) {
                bbuf[rn] = '\0';
                if (strncmp(bbuf, "CF2|HOST|", 9) == 0) {
                    wifi_mgr_status_t ws = { 0 };
                    wifi_manager_get_status(&ws);
                    char *p = bbuf + 9;
                    char *ip = strtok(p, "|");
                    char *port = strtok(NULL, "|");
                    char *name = strtok(NULL, "|");
                    char *race = strtok(NULL, "|");
                    (void)port;
                    if (ip && name && strcmp(ip, ws.ip_str) != 0) {
                        xSemaphoreTake(s_mux, portMAX_DELAY);
                        snprintf(s_disc_ip, sizeof(s_disc_ip), "%s", ip);
                        snprintf(s_disc_name, sizeof(s_disc_name), "%s", name);
                        s_disc_race = race ? (uint8_t)atoi(race) : 0;
                        s_disc_seen_ms = tnow;
                        xSemaphoreGive(s_mux);
                    }
                }
            }
        }

        if (mode == CF_MODE_HOST_LAN && srv_fd >= 0) {
            if (udp_fd >= 0 && (tnow - last_beacon_ms) >= 1000U) {
                last_beacon_ms = tnow;
                wifi_mgr_status_t ws = { 0 };
                wifi_manager_get_status(&ws);
                if (ws.ip_str[0]) {
                    char bmsg[128];
                    xSemaphoreTake(s_mux, portMAX_DELAY);
                    const char *ph = (s_game.phase == CF_PHASE_PLAYING) ? "PLAYING" : "LOBBY";
                    uint8_t rc = s_pick_race;
                    xSemaphoreGive(s_mux);
                    int blen = snprintf(bmsg, sizeof(bmsg), "CF2|HOST|%s|%d|Waveshare-P4|%u|%s",
                                        ws.ip_str, CF_LAN_TCP_PORT, (unsigned)rc, ph);
                    struct sockaddr_in dst = { 0 };
                    dst.sin_family = AF_INET;
                    dst.sin_port = htons(CF_LAN_UDP_PORT);
                    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                    sendto(udp_fd, bmsg, blen, 0, (struct sockaddr *)&dst, sizeof(dst));
                }
            }

            if (cli_fd < 0) {
                struct sockaddr_in caddr = { 0 };
                socklen_t clen = sizeof(caddr);
                int nfd = accept(srv_fd, (struct sockaddr *)&caddr, &clen);
                if (nfd >= 0) {
                    int one = 1;
                    setsockopt(nfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                    set_nonblock(nfd);
                    cli_fd = nfd;
                    rx_len = 0;
                    xSemaphoreTake(s_mux, portMAX_DELAY);
                    s_peer_connected = true;
                    snprintf(s_net_status, sizeof(s_net_status), "Android connected (%s)!", inet_ntoa(caddr.sin_addr));
                    xSemaphoreGive(s_mux);
                    ESP_LOGI(TAG, "LAN client connected: %s", inet_ntoa(caddr.sin_addr));
                }
            } else {
                int r = recv(cli_fd, rx_buf + rx_len, 4095 - rx_len, 0);
                if (r > 0) {
                    rx_len += (size_t)r;
                    rx_buf[rx_len] = '\0';
                    char *nl;
                    while ((nl = strchr(rx_buf, '\n')) != NULL) {
                        *nl = '\0';
                        xSemaphoreTake(s_mux, portMAX_DELAY);
                        handle_client_json_locked(rx_buf);
                        xSemaphoreGive(s_mux);
                        size_t rem = rx_len - (size_t)(nl - rx_buf + 1);
                        memmove(rx_buf, nl + 1, rem);
                        rx_len = rem;
                        rx_buf[rx_len] = '\0';
                    }
                } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(cli_fd);
                    cli_fd = -1;
                    rx_len = 0;
                    xSemaphoreTake(s_mux, portMAX_DELAY);
                    s_peer_connected = false;
                    snprintf(s_net_status, sizeof(s_net_status), "Opponent disconnected — waiting...");
                    xSemaphoreGive(s_mux);
                }

                if (cli_fd >= 0 && tx_buf && (tnow - last_snap_ms) >= 100U) {
                    last_snap_ms = tnow;
                    xSemaphoreTake(s_mux, portMAX_DELAY);
                    size_t slen = cf_encode_snapshot(&s_game, tx_buf, 4096);
                    xSemaphoreGive(s_mux);
                    if (slen > 0) {
                        int w = send(cli_fd, tx_buf, slen, 0);
                        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                            close(cli_fd);
                            cli_fd = -1;
                            xSemaphoreTake(s_mux, portMAX_DELAY);
                            s_peer_connected = false;
                            xSemaphoreGive(s_mux);
                        }
                    }
                }
            }
        } else if (mode == CF_MODE_JOIN_LAN && target_ip[0]) {
            if (cli_fd < 0) {
                int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (fd >= 0) {
                    struct sockaddr_in dst = { 0 };
                    dst.sin_family = AF_INET;
                    dst.sin_port = htons(CF_LAN_TCP_PORT);
                    dst.sin_addr.s_addr = inet_addr(target_ip);
                    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
                    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                    if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
                        int one = 1;
                        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                        set_nonblock(fd);
                        cli_fd = fd;
                        rx_len = 0;
                        char jmsg[48];
                        snprintf(jmsg, sizeof(jmsg), "{\"t\":\"join\",\"r\":%u}\n", (unsigned)s_pick_race);
                        send(cli_fd, jmsg, strlen(jmsg), 0);
                        xSemaphoreTake(s_mux, portMAX_DELAY);
                        s_peer_connected = true;
                        snprintf(s_net_status, sizeof(s_net_status), "Joined %s!", target_ip);
                        xSemaphoreGive(s_mux);
                    } else {
                        close(fd);
                        xSemaphoreTake(s_mux, portMAX_DELAY);
                        snprintf(s_net_status, sizeof(s_net_status), "Connect failed (%s) — retrying...", target_ip);
                        xSemaphoreGive(s_mux);
                        vTaskDelay(pdMS_TO_TICKS(1000));
                    }
                }
            } else {
                char cmd_copy[128] = "";
                xSemaphoreTake(s_mux, portMAX_DELAY);
                if (s_has_out_cmd) {
                    snprintf(cmd_copy, sizeof(cmd_copy), "%s", s_out_cmd);
                    s_has_out_cmd = false;
                }
                xSemaphoreGive(s_mux);
                if (cmd_copy[0]) send(cli_fd, cmd_copy, strlen(cmd_copy), 0);

                int r = recv(cli_fd, rx_buf + rx_len, 4095 - rx_len, 0);
                if (r > 0) {
                    rx_len += (size_t)r;
                    rx_buf[rx_len] = '\0';
                    char *nl;
                    while ((nl = strchr(rx_buf, '\n')) != NULL) {
                        *nl = '\0';
                        xSemaphoreTake(s_mux, portMAX_DELAY);
                        cf_decode_snapshot(&s_game, rx_buf);
                        xSemaphoreGive(s_mux);
                        size_t rem = rx_len - (size_t)(nl - rx_buf + 1);
                        memmove(rx_buf, nl + 1, rem);
                        rx_len = rem;
                        rx_buf[rx_len] = '\0';
                    }
                } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(cli_fd);
                    cli_fd = -1;
                    rx_len = 0;
                    xSemaphoreTake(s_mux, portMAX_DELAY);
                    s_peer_connected = false;
                    s_mode = CF_MODE_VS_AI;
                    s_game.phase = CF_PHASE_LOBBY;
                    snprintf(s_net_status, sizeof(s_net_status), "Host disconnected");
                    xSemaphoreGive(s_mux);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (cli_fd >= 0) close(cli_fd);
    if (srv_fd >= 0) close(srv_fd);
    if (udp_fd >= 0) close(udp_fd);
    free(tx_buf);
    free(rx_buf);
    s_net_task = NULL;
    vTaskDelete(NULL);
}

/* -------------------- Rich Alpha-Blended RGB565 Drawing Primitives -------------------- */

static int s_shx = 0, s_shy = 0;

static inline void fb_blend_px(int x, int y, uint16_t col, uint8_t a5)
{
    x += s_shx; y += s_shy;
    if ((unsigned)x >= CF_CANVAS_W || (unsigned)y >= CF_CANVAS_H) return;
    uint16_t *p = &s_fb[y * CF_CANVAS_W + x];
    *p = (a5 >= 32) ? col : blend565(*p, col, a5);
}

static void fb_blend_rect(int x, int y, int w, int h, uint16_t col, uint8_t a5)
{
    if (!s_fb || w <= 0 || h <= 0 || a5 == 0) return;
    x += s_shx; y += s_shy;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w) > CF_CANVAS_W ? CF_CANVAS_W : (x + w);
    int y1 = (y + h) > CF_CANVAS_H ? CF_CANVAS_H : (y + h);
    if (a5 >= 32) {
        for (int py = y0; py < y1; py++) {
            uint16_t *row = &s_fb[py * CF_CANVAS_W];
            for (int px = x0; px < x1; px++) row[px] = col;
        }
    } else {
        for (int py = y0; py < y1; py++) {
            uint16_t *row = &s_fb[py * CF_CANVAS_W];
            for (int px = x0; px < x1; px++) row[px] = blend565(row[px], col, a5);
        }
    }
}

static void fb_draw_rect_outline(int x, int y, int w, int h, uint16_t col, uint8_t a5, int thick)
{
    fb_blend_rect(x, y, w, thick, col, a5);
    fb_blend_rect(x, y + h - thick, w, thick, col, a5);
    fb_blend_rect(x, y, thick, h, col, a5);
    fb_blend_rect(x + w - thick, y, thick, h, col, a5);
}

static void fb_blend_circle(int cx, int cy, int r, uint16_t col, uint8_t a5)
{
    if (!s_fb || r <= 0 || a5 == 0) return;
    cx += s_shx; cy += s_shy;
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= CF_CANVAS_H) continue;
        uint16_t *row = &s_fb[py * CF_CANVAS_W];
        int dx_lim = (int)sqrtf((float)(r2 - dy * dy));
        int x0 = cx - dx_lim; if (x0 < 0) x0 = 0;
        int x1 = cx + dx_lim; if (x1 >= CF_CANVAS_W) x1 = CF_CANVAS_W - 1;
        if (a5 >= 32) {
            for (int px = x0; px <= x1; px++) row[px] = col;
        } else {
            for (int px = x0; px <= x1; px++) row[px] = blend565(row[px], col, a5);
        }
    }
}

static void fb_blend_oval(int cx, int cy, int rx, int ry, uint16_t col, uint8_t a5)
{
    if (!s_fb || rx <= 0 || ry <= 0 || a5 == 0) return;
    cx += s_shx; cy += s_shy;
    float irx2 = 1.0f / (float)(rx * rx);
    float iry2 = 1.0f / (float)(ry * ry);
    for (int dy = -ry; dy <= ry; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= CF_CANVAS_H) continue;
        float rem = 1.0f - (float)(dy * dy) * iry2;
        if (rem < 0.0f) continue;
        int dx_lim = (int)sqrtf(rem / irx2);
        int x0 = cx - dx_lim; if (x0 < 0) x0 = 0;
        int x1 = cx + dx_lim; if (x1 >= CF_CANVAS_W) x1 = CF_CANVAS_W - 1;
        uint16_t *row = &s_fb[py * CF_CANVAS_W];
        if (a5 >= 32) {
            for (int px = x0; px <= x1; px++) row[px] = col;
        } else {
            for (int px = x0; px <= x1; px++) row[px] = blend565(row[px], col, a5);
        }
    }
}

static void fb_draw_circle_ring(int cx, int cy, int r, uint16_t col, uint8_t a5, int thick)
{
    int steps = r * 6;
    if (steps < 24) steps = 24;
    for (int i = 0; i < steps; i++) {
        float ang = (float)i * 6.283185f / (float)steps;
        int px = cx + (int)roundf(cosf(ang) * (float)r);
        int py = cy + (int)roundf(sinf(ang) * (float)r);
        fb_blend_rect(px - thick / 2, py - thick / 2, thick, thick, col, a5);
    }
}

static void fb_draw_oval_ring(int cx, int cy, int rx, int ry, uint16_t col, uint8_t a5)
{
    int steps = (rx + ry) * 3;
    if (steps < 20) steps = 20;
    for (int i = 0; i < steps; i++) {
        float ang = (float)i * 6.283185f / (float)steps;
        fb_blend_px(cx + (int)roundf(cosf(ang) * (float)rx), cy + (int)roundf(sinf(ang) * (float)ry), col, a5);
    }
}

static void fb_draw_progress_ring(int cx, int cy, int r, int pct, uint16_t col)
{
    int steps = 28;
    int lit = (steps * pct) / 100;
    for (int i = 0; i < steps; i++) {
        float ang = -1.570796f + (float)i * 6.283185f / (float)steps;
        int px = cx + (int)roundf(cosf(ang) * (float)r);
        int py = cy + (int)roundf(sinf(ang) * (float)r);
        fb_blend_rect(px, py, 2, 2, (i <= lit) ? col : hex565(0xFFFFFF), (i <= lit) ? 32 : 8);
    }
}

static void fb_draw_line(int x0, int y0, int x1, int y1, uint16_t col, uint8_t a5, int thick)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        fb_blend_rect(x0 - thick / 2, y0 - thick / 2, thick, thick, col, a5);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void fb_fill_tri(int x0, int y0, int x1, int y1, int x2, int y2, uint16_t col, uint8_t a5)
{
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; t = x0; x0 = x1; x1 = t; }
    if (y1 > y2) { int t = y1; y1 = y2; y2 = t; t = x1; x1 = x2; x2 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; t = x0; x0 = x1; x1 = t; }
    int total_h = y2 - y0;
    if (total_h <= 0) return;
    for (int y = y0; y <= y2; y++) {
        bool second = (y > y1) || (y1 == y0);
        int seg_h = second ? (y2 - y1) : (y1 - y0);
        if (seg_h <= 0) seg_h = 1;
        float alpha = (float)(y - y0) / (float)total_h;
        float beta  = (float)(y - (second ? y1 : y0)) / (float)seg_h;
        int ax = x0 + (int)((float)(x2 - x0) * alpha);
        int bx = second ? (x1 + (int)((float)(x2 - x1) * beta)) : (x0 + (int)((float)(x1 - x0) * beta));
        if (ax > bx) { int t = ax; ax = bx; bx = t; }
        fb_blend_rect(ax, y, bx - ax + 1, 1, col, a5);
    }
}

static inline int wx_to_px(float wx) { return (int)(wx * (float)CF_CANVAS_W / CF_WORLD_W); }
static inline int wy_to_py(float wy) { return (int)(wy * (float)CF_CANVAS_H / CF_WORLD_H); }

/* -------------------- High-Detail Battlefield Renderer (Matches Android 1:1) -------------------- */

static void draw_castle_hd(int side, int hp, float hurt_flash)
{
    int x0 = (side == 0) ? 2 : (CF_CANVAS_W - 76);
    int x1 = x0 + 74;
    int cx = (x0 + x1) / 2;
    int y0 = 36, y1 = CF_CANVAS_H - 36;
    float hp_pct = (float)hp / (float)CF_CASTLE_MAX_HP;
    if (hp_pct < 0.0f) hp_pct = 0.0f;

    uint16_t team_p   = hex565(side == 0 ? 0x3B82F6 : 0xEF4444);
    uint16_t team_acc = hex565(side == 0 ? 0xF4C452 : 0xFF9800);
    uint16_t st_dk    = hex565(side == 0 ? 0x243147 : 0x3D2429);
    uint16_t st_lt    = hex565(side == 0 ? 0x3E5270 : 0x603B42);
    uint16_t cren     = hex565(0x6C7C94);

    /* Curtain wall */
    fb_blend_rect(x0 + 4, y0, 66, y1 - y0, st_dk, 32);
    fb_draw_rect_outline(x0 + 4, y0, 66, y1 - y0, st_lt, 32, 2);

    /* Battle-facing battlement facade + crenellations */
    int fx = (side == 0) ? (x1 - 18) : (x0 + 4);
    fb_blend_rect(fx, y0 + 2, 14, y1 - y0 - 4, st_lt, 32);
    int crx = (side == 0) ? (x1 - 9) : x0;
    for (int cy = y0 + 6; cy <= y1 - 18; cy += 24) {
        fb_blend_rect(crx, cy, 9, 13, cren, 32);
    }

    /* Top & bottom circular bastion towers with golden trim & glint */
    int tys[2] = { 70, CF_CANVAS_H - 70 };
    for (int k = 0; k < 2; k++) {
        fb_blend_circle(cx, tys[k], 24, st_lt, 32);
        fb_draw_circle_ring(cx, tys[k], 24, team_acc, 32, 2);
        fb_blend_circle(cx, tys[k], 13, team_p, 32);
        fb_blend_circle(cx - 4, tys[k] - 4, 5, hex565(0xFFFFFF), 11);
    }

    /* Central Citadel Keep + arched gatehouse */
    fb_blend_rect(x0 + 9, 148, 56, 104, st_lt, 32);
    fb_draw_rect_outline(x0 + 9, 148, 56, 104, team_acc, 32, 2);
    int gx = (side == 0) ? (x1 - 24) : (x0 + 8);
    fb_blend_rect(gx, 180, 16, 40, hex565(0x0D121C), 32);
    fb_draw_rect_outline(gx, 180, 16, 40, team_acc, 32, 1);

    /* Fluttering Race Banner */
    int wave = (int)(sinf(s_anim_clock * 5.0f + (float)side * 2.0f) * 3.5f);
    int by = 160;
    fb_fill_tri(cx - 11, by, cx + 11, by, cx + wave, by + 25, team_p, 32);
    fb_draw_line(cx - 11, by, cx + 11, by, team_acc, 32, 2);

    /* Hurt red flash */
    if (hurt_flash > 0.02f) {
        uint8_t ha = (uint8_t)(18.0f * hurt_flash);
        fb_blend_rect(x0 + 2, y0, 70, y1 - y0, hex565(0xFF3B30), ha);
    }

    /* Damage cracks below 55% HP */
    if (hp_pct < 0.55f) {
        fb_draw_line(cx - 10, 108, cx + 6, 134, hex565(0x0F1520), 28, 2);
        fb_draw_line(cx + 8, 264, cx - 8, 294, hex565(0x0F1520), 28, 2);
    }

    /* Sleek bottom Castle HP bar */
    int bx0 = x0 + 6, bw = 62, bary = CF_CANVAS_H - 22;
    fb_blend_rect(bx0, bary, bw, 11, hex565(0x0A0D14), 26);
    uint16_t hcol = hp_pct > 0.5f ? team_p : (hp_pct > 0.25f ? hex565(0xFFB74D) : hex565(0xFF5252));
    int fw = (int)((float)(bw - 4) * hp_pct);
    if (fw > 0) fb_blend_rect(bx0 + 2, bary + 2, fw, 7, hcol, 32);
}

static void render_battlefield_hd(const cf_game_t *g)
{
    if (!s_fb || !s_bg_fb) return;

    /* Compute camera screen shake */
    if (s_screen_shake > 0.1f) {
        s_shx = (int)(sinf(s_anim_clock * 75.0f) * s_screen_shake);
        s_shy = (int)(cosf(s_anim_clock * 63.0f) * s_screen_shake * 0.7f);
    } else {
        s_shx = 0;
        s_shy = 0;
    }

    /* 1. Blit hand-painted Warcraft battlefield map from PSRAM (~1.5 ms!) */
    memcpy(s_fb, s_bg_fb, CF_CANVAS_W * CF_CANVAS_H * sizeof(uint16_t));

    /* 2. Pulsing Glowing Arcane Center Rune Overlay at (512, 200) */
    float pulse = 0.72f + 0.28f * sinf(s_anim_clock * 2.8f);
    fb_blend_circle(CF_CANVAS_W / 2, CF_CANVAS_H / 2, 48, hex565(CF_COL_GOLD), (uint8_t)(4.0f * pulse));
    fb_draw_circle_ring(CF_CANVAS_W / 2, CF_CANVAS_H / 2, 42, hex565(CF_COL_GOLD), (uint8_t)(16.0f * pulse), 2);
    fb_draw_circle_ring(CF_CANVAS_W / 2, CF_CANVAS_H / 2, 30, hex565(CF_COL_CYAN), (uint8_t)(11.0f * pulse), 1);
    for (int k = 0; k < 8; k++) {
        float a = s_anim_clock * 0.45f + (float)k * 0.785398f;
        fb_draw_line(CF_CANVAS_W / 2 + (int)(cosf(a) * 18.0f), CF_CANVAS_H / 2 + (int)(sinf(a) * 18.0f),
                     CF_CANVAS_W / 2 + (int)(cosf(a) * 32.0f), CF_CANVAS_H / 2 + (int)(sinf(a) * 32.0f),
                     hex565(CF_COL_GOLD), (uint8_t)(12.0f * pulse), 1);
    }

    /* 3. Pulsing Translucent Build Grids (matching Android BattlefieldView!) */
    bool sell_mode = (s_sel_bld < 0);
    bool afford_sel = (!sell_mode && s_sel_bld < CF_BLD_COUNT &&
                       g->gold[s_my_side] >= cf_building_cost((uint8_t)s_sel_bld));
    float gpulse = 0.5f + 0.5f * sinf(s_anim_clock * 5.2f);

    for (int side = 0; side < 2; side++) {
        bool is_mine = ((uint8_t)side == s_my_side);
        uint16_t team_c = hex565(side == 0 ? CF_COL_BLUE : CF_COL_RED);
        for (int gx = 0; gx < CF_GRID_COLS; gx++) {
            for (int gy = 0; gy < CF_GRID_ROWS; gy++) {
                float cx, cy;
                cf_grid_cell_center((uint8_t)side, (uint8_t)gx, (uint8_t)gy, &cx, &cy);
                int px = wx_to_px(cx - 21.0f);
                int py = wy_to_py(cy - 40.0f);
                int pw = wx_to_px(42.0f);
                int ph = wy_to_py(80.0f);

                bool occupied = false;
                for (int bi = 0; bi < CF_MAX_BUILDINGS; bi++) {
                    if (g->buildings[bi].active && g->buildings[bi].side == side &&
                        g->buildings[bi].gx == gx && g->buildings[bi].gy == gy) {
                        occupied = true;
                        break;
                    }
                }

                if (is_mine) {
                    if (!occupied) {
                        if (sell_mode) {
                            fb_blend_rect(px, py, pw, ph, hex565(0x0E1522), 7);
                            fb_draw_rect_outline(px, py, pw, ph, hex565(0xFFFFFF), 6, 1);
                        } else if (afford_sel) {
                            fb_blend_rect(px, py, pw, ph, hex565(CF_COL_GOLD), (uint8_t)(4 + (int)(4.0f * gpulse)));
                            fb_draw_rect_outline(px, py, pw, ph, hex565(CF_COL_GOLD), (uint8_t)(16 + (int)(12.0f * gpulse)), 2);
                            int mx = px + pw / 2, my = py + ph / 2;
                            fb_blend_rect(mx - 5, my, 11, 2, hex565(CF_COL_GOLD), (uint8_t)(14 + (int)(10.0f * gpulse)));
                            fb_blend_rect(mx, my - 5, 2, 11, hex565(CF_COL_GOLD), (uint8_t)(14 + (int)(10.0f * gpulse)));
                        } else {
                            fb_blend_rect(px, py, pw, ph, hex565(0x111927), 9);
                            fb_draw_rect_outline(px, py, pw, ph, hex565(0x94A3B8), 9, 1);
                        }
                    } else {
                        fb_blend_rect(px, py, pw, ph, sell_mode ? hex565(CF_COL_RED) : hex565(0x0D131F), sell_mode ? 10 : 8);
                        fb_draw_rect_outline(px, py, pw, ph, sell_mode ? hex565(0xFF5252) : team_c, sell_mode ? 28 : 13, sell_mode ? 2 : 1);
                    }
                    if (s_flash_timer > 0.0f && gx == s_flash_gx && gy == s_flash_gy) {
                        fb_blend_rect(px, py, pw, ph, hex565(0xFFFFFF), (uint8_t)(22.0f * (s_flash_timer / 0.25f)));
                    }
                } else {
                    fb_blend_rect(px, py, pw, ph, hex565(0x0A0E16), 5);
                    fb_draw_rect_outline(px, py, pw, ph, hex565(0xFFFFFF), 4, 1);
                }
            }
        }
    }

    /* 4. Castles */
    draw_castle_hd(0, g->castle_hp[0], s_castle_hurt[0]);
    draw_castle_hd(1, g->castle_hp[1], s_castle_hurt[1]);

    /* 5. Placed Buildings (Exact 5 silhouettes matching Android BattlefieldView!) */
    for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
        const cf_building_t *b = &g->buildings[i];
        if (!b->active) continue;
        float cx, cy;
        cf_grid_cell_center(b->side, b->gx, b->gy, &cx, &cy);
        int px = wx_to_px(cx - 21.0f);
        int py = wy_to_py(cy - 40.0f);
        int pw = wx_to_px(42.0f);
        int ph = wy_to_py(80.0f);
        int mx = px + pw / 2;

        uint8_t r = g->race[b->side];
        uint16_t prim = hex565(RACE_PRIMARY_HEX[r]);
        uint16_t acc  = hex565(RACE_ACCENT_HEX[r]);
        uint16_t team = hex565(b->side == 0 ? CF_COL_BLUE : CF_COL_RED);

        /* Soft ground oval shadow */
        fb_blend_oval(mx, py + ph - 16, pw / 2 - 4, 7, hex565(0x000000), 14);

        if (b->btype == CF_BLD_MELEE) {
            /* Pitched fortress roof + crossed swords */
            fb_blend_rect(px + 6, py + 26, pw - 12, 28, hex565(0x283244), 32);
            fb_fill_tri(px + 4, py + 29, mx, py + 12, px + pw - 4, py + 29, prim, 32);
            fb_draw_line(mx - 6, py + 34, mx + 6, py + 47, acc, 32, 2);
            fb_draw_line(mx + 6, py + 34, mx - 6, py + 47, acc, 32, 2);
        } else if (b->btype == CF_BLD_RANGED) {
            /* Archery / Temple: flat canopy + bow & arrow emblem */
            fb_blend_rect(px + 8, py + 24, pw - 16, 30, hex565(0x25303F), 32);
            fb_blend_rect(px + 5, py + 18, pw - 10, 8, prim, 32);
            fb_draw_line(mx - 5, py + 32, mx + 3, py + 40, acc, 32, 2);
            fb_draw_line(mx + 3, py + 40, mx - 5, py + 48, acc, 32, 2);
            fb_draw_line(mx - 7, py + 40, mx + 8, py + 40, acc, 32, 2);
        } else if (b->btype == CF_BLD_HEAVY) {
            /* Heavy Stables / Citadel: horned crown + shield emblem */
            fb_blend_rect(px + 5, py + 22, pw - 10, 34, hex565(0x2A2635), 32);
            fb_draw_rect_outline(px + 5, py + 22, pw - 10, 34, acc, 32, 2);
            fb_fill_tri(px + 7, py + 22, px + 13, py + 10, mx, py + 20, prim, 32);
            fb_fill_tri(mx, py + 20, px + pw - 13, py + 10, px + pw - 7, py + 22, prim, 32);
            fb_blend_circle(mx, py + 40, 7, acc, 32);
            fb_blend_circle(mx, py + 40, 3, hex565(0x151922), 32);
        } else if (b->btype == CF_BLD_TOWER) {
            /* Tall stone spire + pulsing glowing elemental orb */
            fb_blend_rect(mx - 9, py + 19, 18, 37, hex565(0x394354), 32);
            fb_blend_rect(mx - 13, py + 15, 26, 9, hex565(0x526075), 32);
            uint32_t ohex = (r == CF_RACE_HUMAN) ? 0xFFF59D : (r == CF_RACE_ORC ? 0xFF7043 : 0x4DD0E1);
            int orad = 5 + (int)(1.5f * sinf(s_anim_clock * 6.0f + (float)(b->gx + b->gy)));
            fb_blend_circle(mx, py + 13, orad + 5, hex565(ohex), 11);
            fb_blend_circle(mx, py + 13, orad, hex565(ohex), 32);
        } else {
            /* Golden domed Treasury / War Drum / Dark Altar */
            fb_blend_rect(px + 6, py + 29, pw - 12, 26, hex565(0x322A1E), 32);
            fb_blend_circle(mx, py + 29, 12, hex565(CF_COL_GOLD), 32);
            fb_blend_rect(mx - 2, py + 34, 4, 14, hex565(0xFFE066), 32);
            fb_blend_rect(mx - 5, py + 38, 10, 3, hex565(0xFFE066), 32);
            fb_blend_rect(mx - 5, py + 44, 10, 3, hex565(0xFFE066), 32);
        }

        /* Team dot + circular top-right spawn progress ring + bottom bar */
        fb_blend_circle(px + 7, py + 8, 3, team, 32);
        if (b->prog_pct > 0) {
            uint16_t pcol = (b->btype == CF_BLD_INCOME) ? hex565(0xFFD54F) : acc;
            fb_draw_progress_ring(px + pw - 9, py + 9, 5, b->prog_pct, pcol);
            fb_blend_rect(px + 4, py + ph - 8, pw - 8, 5, hex565(0x000000), 18);
            int fw = ((pw - 8) * (int)b->prog_pct) / 100;
            if (fw > 0) fb_blend_rect(px + 4, py + ph - 8, fw, 5, (b->btype == CF_BLD_INCOME) ? hex565(0xFFD54F) : prim, 32);
        }
    }

    /* 6. Units (All 9 Race-Specific Animated Silhouettes matching Android!) */
    for (int i = 0; i < CF_MAX_UNITS; i++) {
        const cf_unit_t *u = &g->units[i];
        if (!u->active) continue;
        uint8_t r = g->race[u->side];
        uint16_t team = hex565(u->side == 0 ? CF_COL_BLUE : CF_COL_RED);
        uint16_t rcol = hex565(RACE_PRIMARY_HEX[r]);
        uint16_t acc  = hex565(RACE_ACCENT_HEX[r]);
        bool atk = (u->flags & 1) != 0;
        bool slw = (u->flags & 2) != 0;

        int dir = (u->side == 0) ? 1 : -1;
        int bob = atk ? 0 : (int)(fabsf(sinf(s_anim_clock * 11.0f + (float)i * 1.7f)) * 2.8f);
        int swg = atk ? (int)(sinf(s_anim_clock * 24.0f + (float)i) * 6.0f) : 0;
        int ux = wx_to_px(u->x);
        int gy = wy_to_py(u->y);
        int uy = gy - bob;
        int rad = (u->utype == 2) ? 10 : (u->utype == 0 ? 8 : 7);

        /* Ground shadow & team ring */
        fb_blend_oval(ux, gy + 5, rad, 3, hex565(0x000000), 14);
        fb_draw_oval_ring(ux, gy + 5, rad, 3, slw ? hex565(CF_COL_CYAN) : team, 28);

        if (u->utype == 2) {
            /* HEAVY: Abomination / Knight on Horse / Wolf Rider */
            if (r == CF_RACE_UNDEAD) {
                fb_blend_circle(ux, uy - 4, 10, hex565(0x4E6E52), 32);
                fb_blend_circle(ux + dir * 2, uy - 12, 5, hex565(0x7B1FA2), 32);
                fb_draw_line(ux + dir * 6, uy - 5, ux + dir * (14 + swg), uy - 11, hex565(0xE2E8F0), 32, 3);
            } else {
                fb_blend_rect(ux - 11, uy - 5, 22, 9, hex565(r == CF_RACE_HUMAN ? 0x8D6E63 : 0x455A64), 32);
                fb_blend_circle(ux - dir, uy - 9, 5, rcol, 32);
                fb_blend_circle(ux, uy - 14, 4, acc, 32);
                fb_draw_line(ux - dir * 2, uy - 8, ux + dir * (16 + swg), uy - 10, hex565(0xE2E8F0), 32, 2);
            }
        } else if (u->utype == 1) {
            /* RANGED: Cloak triangle + hood + bow/staff */
            fb_fill_tri(ux, uy - 13, ux - 6, uy + 2, ux + 6, uy + 2, rcol, 32);
            fb_blend_circle(ux, uy - 12, 4, hex565(r == CF_RACE_UNDEAD ? 0xCE93D8 : 0xFFCCBC), 32);
            fb_draw_line(ux + dir * 5, uy - 12, ux + dir * (7 + swg / 2), uy - 1, acc, 32, 2);
        } else {
            /* MELEE: Rounded torso + helm + front shield + swinging blade */
            uint16_t bcol = (r == CF_RACE_UNDEAD) ? hex565(0xE2E8F0) : rcol;
            fb_blend_rect(ux - 5, uy - 9, 11, 11, bcol, 32);
            uint16_t hcol = hex565(r == CF_RACE_ORC ? 0x66BB6A : (r == CF_RACE_UNDEAD ? 0xF8FAFC : 0xCBD5E1));
            fb_blend_circle(ux, uy - 12, 4, hcol, 32);
            fb_blend_rect(ux + dir * 4 - 2, uy - 8, 4, 9, acc, 32);
            fb_draw_line(ux + dir * 4, uy - 5, ux + dir * (11 + swg), uy - 11, hex565(0xF1F5F9), 32, 2);
        }

        if (slw) fb_blend_circle(ux, uy - 6, rad, hex565(CF_COL_CYAN), 10);

        /* Mini HP bar when damaged */
        if (u->hp < u->max_hp && u->max_hp > 0) {
            int bw = (u->utype == 2) ? 22 : 16;
            int by = uy - (u->utype == 2 ? 22 : 19);
            int fw = (bw * u->hp) / u->max_hp;
            if (fw < 1) fw = 1;
            fb_blend_rect(ux - bw / 2, by, bw, 3, hex565(0x0A0D14), 24);
            fb_blend_rect(ux - bw / 2, by, fw, 3, (u->side == 0) ? hex565(0x60A5FA) : hex565(0xF87171), 32);
        }
    }

    /* 7. Projectiles with Glowing Halos & Trails */
    for (int i = 0; i < CF_MAX_PROJECTILES; i++) {
        const cf_projectile_t *p = &g->projs[i];
        if (!p->active) continue;
        int x0 = wx_to_px(p->x), y0 = wy_to_py(p->y);
        int x1 = wx_to_px(p->tx), y1 = wy_to_py(p->ty);
        if (p->kind == 1) {
            fb_draw_line(x0, y0, x1, y1, hex565(0xFF5722), 20, 3);
            fb_blend_circle(x1, y1, 8, hex565(0xFF6E40), 12);
            fb_blend_circle(x1, y1, 4, hex565(0xFFAB40), 32);
        } else if (p->kind == 2) {
            fb_draw_line(x0, y0, x1, y1, hex565(0x26C6DA), 22, 2);
            fb_blend_circle(x1, y1, 7, hex565(0x4DD0E1), 12);
            fb_blend_circle(x1, y1, 3, hex565(0xE0F7FA), 32);
        } else if (p->kind == 3) {
            fb_draw_line(x0, y0, x1, y1, hex565(0xAB47BC), 22, 2);
            fb_blend_circle(x1, y1, 7, hex565(0xBA68C8), 12);
            fb_blend_circle(x1, y1, 3, hex565(0x39E6A2), 32);
        } else {
            fb_draw_line(x0, y0, x1, y1, hex565(0xFFF59D), 32, 2);
        }
    }

    /* 8. Rescue Strike Golden Screen Wash + Multi-Segment Jagged Lightning */
    for (int s = 0; s < 2; s++) {
        if (g->rescue_flash[s] <= 0.0f) continue;
        float ratio = g->rescue_flash[s] / 1.1f;
        if (ratio > 1.0f) ratio = 1.0f;
        int x0 = (s == 0) ? 76 : (CF_CANVAS_W / 2 - 20);
        int x1 = (s == 0) ? (CF_CANVAS_W / 2 + 20) : (CF_CANVAS_W - 76);
        fb_blend_rect(x0, 0, x1 - x0, CF_CANVAS_H, hex565(0xFFD54F), (uint8_t)(11.0f * ratio));
        for (int b = 0; b < 5; b++) {
            int bx = x0 + ((x1 - x0) * (b + 1)) / 6;
            int j1 = ((b & 1) ? 26 : -26) + (int)(sinf(s_anim_clock * 40.0f + (float)b) * 10.0f);
            int j2 = ((b & 1) ? -22 : 22);
            fb_draw_line(bx, 0, bx + j1, 130, hex565(0xFFB300), (uint8_t)(22.0f * ratio), 6);
            fb_draw_line(bx + j1, 130, bx + j2, 265, hex565(0xFFB300), (uint8_t)(22.0f * ratio), 6);
            fb_draw_line(bx + j2, 265, bx, CF_CANVAS_H - 1, hex565(0xFFB300), (uint8_t)(22.0f * ratio), 6);
            fb_draw_line(bx, 0, bx + j1, 130, hex565(0xFFFDE7), (uint8_t)(32.0f * ratio), 2);
            fb_draw_line(bx + j1, 130, bx + j2, 265, hex565(0xFFFDE7), (uint8_t)(32.0f * ratio), 2);
            fb_draw_line(bx + j2, 265, bx, CF_CANVAS_H - 1, hex565(0xFFFDE7), (uint8_t)(32.0f * ratio), 2);
        }
    }

    /* 9. Live Glowing Particles */
    for (int i = 0; i < CF_MAX_PARTICLES; i++) {
        if (!s_parts[i].active) continue;
        float ratio = s_parts[i].life / s_parts[i].max_life;
        uint8_t a5 = (uint8_t)(32.0f * ratio);
        int r = (int)((float)s_parts[i].size * (0.4f + 0.6f * ratio));
        if (r < 1) r = 1;
        fb_blend_circle(wx_to_px(s_parts[i].x), wy_to_py(s_parts[i].y), r, s_parts[i].col, a5);
    }

    /* 10. Gold Arena Outer Trim Frame */
    s_shx = 0; s_shy = 0;
    fb_draw_rect_outline(0, 0, CF_CANVAS_W, CF_CANVAS_H, hex565(0xC8A24A), 14, 2);

    if (s_canvas) lv_obj_invalidate(s_canvas);
}

/* -------------------- UI Helpers & Event Callbacks -------------------- */

static void refresh_build_hud(const cf_game_t *g)
{
    uint8_t my_race = g->race[s_my_side];
    int32_t my_gold = g->gold[s_my_side];

    for (int i = 0; i < CF_BLD_COUNT; i++) {
        if (!s_btn_bld[i] || !s_lbl_bld[i]) continue;
        int cost = cf_building_cost((uint8_t)i);
        bool afford = (my_gold >= cost);
        bool sel = (s_sel_bld == i);
        char btxt[48];
        snprintf(btxt, sizeof(btxt), "%s\n%s  %dg", cf_building_name(my_race, (uint8_t)i),
                 cf_building_short(my_race, (uint8_t)i), cost);
        lv_label_set_text(s_lbl_bld[i], btxt);
        lv_obj_set_style_bg_color(s_btn_bld[i], lv_color_hex(sel ? 0x2B3956 : (afford ? CF_COL_CARD_ALT : 0x10141D)), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_btn_bld[i], lv_color_hex(sel ? CF_COL_GOLD : (afford ? RACE_ACCENT_HEX[my_race] : 0x20283A)), LV_PART_MAIN);
        lv_obj_set_style_border_width(s_btn_bld[i], sel ? 2 : 1, LV_PART_MAIN);
        lv_obj_set_style_text_color(s_lbl_bld[i], lv_color_hex(afford ? CF_COL_TEXT : CF_COL_MUTED), LV_PART_MAIN);
    }

    if (s_btn_sell) {
        bool sel = (s_sel_bld < 0);
        lv_obj_set_style_bg_color(s_btn_sell, lv_color_hex(sel ? CF_COL_RED : CF_COL_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_btn_sell, lv_color_hex(sel ? CF_COL_RED : CF_COL_BORDER), LV_PART_MAIN);
    }

    if (s_btn_rescue) {
        float cd = g->rescue_cd[s_my_side];
        char rtxt[32];
        if (cd <= 0.05f) {
            snprintf(rtxt, sizeof(rtxt), LV_SYMBOL_CHARGE " RESCUE\nREADY!");
            lv_obj_set_style_bg_color(s_btn_rescue, lv_color_hex(CF_COL_GOLD), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_rescue, 0), lv_color_hex(CF_COL_BG), LV_PART_MAIN);
        } else {
            snprintf(rtxt, sizeof(rtxt), LV_SYMBOL_CHARGE " RESCUE\n%d s", (int)ceilf(cd));
            lv_obj_set_style_bg_color(s_btn_rescue, lv_color_hex(CF_COL_CARD_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_rescue, 0), lv_color_hex(CF_COL_MUTED), LV_PART_MAIN);
        }
        lv_label_set_text(lv_obj_get_child(s_btn_rescue, 0), rtxt);
    }
}

static void refresh_overlay(const cf_game_t *g)
{
    if (!s_overlay) return;
    if (g->phase == CF_PHASE_PLAYING) {
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);

    if (g->phase == CF_PHASE_GAMEOVER) {
        bool i_won = (g->winner == (int8_t)s_my_side);
        lv_label_set_text(s_ov_title, i_won ? "VICTORY! ENEMY CASTLE DESTROYED!" : "DEFEAT! YOUR CASTLE FELL");
        lv_obj_set_style_text_color(s_ov_title, lv_color_hex(i_won ? CF_COL_GOLD : CF_COL_RED), LV_PART_MAIN);
        char sb[96];
        snprintf(sb, sizeof(sb), "Time %02d:%02d  |  %s vs %s  —  Choose race or start a rematch",
                 (int)g->elapsed_s / 60, (int)g->elapsed_s % 60,
                 cf_race_name(g->race[0]), cf_race_name(g->race[1]));
        lv_label_set_text(s_ov_sub, sb);
    } else {
        lv_label_set_text(s_ov_title, "CASTLE FIGHT  //  HD ARENA");
        lv_obj_set_style_text_color(s_ov_title, lv_color_hex(CF_COL_GOLD), LV_PART_MAIN);
        lv_label_set_text(s_ov_sub, "Build barracks & towers on your courtyard — crush the enemy castle solo or live vs Android!");
    }

    for (int i = 0; i < CF_RACE_COUNT; i++) {
        if (!s_btn_races[i]) continue;
        bool act = (s_pick_race == (uint8_t)i);
        lv_obj_set_style_bg_color(s_btn_races[i], lv_color_hex(act ? CF_COL_GOLD : CF_COL_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_races[i], 0), lv_color_hex(act ? CF_COL_BG : CF_COL_TEXT), LV_PART_MAIN);
    }
    for (int i = 0; i < 3; i++) {
        if (!s_btn_diffs[i]) continue;
        bool act = (s_pick_diff == (uint8_t)i);
        lv_obj_set_style_bg_color(s_btn_diffs[i], lv_color_hex(act ? CF_COL_CYAN : CF_COL_CARD_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_diffs[i], 0), lv_color_hex(act ? CF_COL_BG : CF_COL_TEXT), LV_PART_MAIN);
    }

    if (s_lbl_lan_info) lv_label_set_text(s_lbl_lan_info, s_net_status);
    if (s_btn_join_host) {
        bool fresh = (s_disc_ip[0] && (now_ms() - s_disc_seen_ms) < 5000U);
        char jb[64];
        if (fresh) {
            snprintf(jb, sizeof(jb), LV_SYMBOL_WIFI " JOIN %.14s [%s] (%s)",
                     s_disc_name, cf_race_name(s_disc_race), s_disc_ip);
            lv_obj_set_style_bg_color(s_btn_join_host, lv_color_hex(CF_COL_GREEN), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_join_host, 0), lv_color_hex(CF_COL_BG), LV_PART_MAIN);
        } else {
            snprintf(jb, sizeof(jb), LV_SYMBOL_WIFI " SCANNING LAN FOR ANDROID HOST...");
            lv_obj_set_style_bg_color(s_btn_join_host, lv_color_hex(CF_COL_CARD_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_join_host, 0), lv_color_hex(CF_COL_MUTED), LV_PART_MAIN);
        }
        lv_label_set_text(lv_obj_get_child(s_btn_join_host, 0), jb);
    }
}

static void on_canvas_click(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (!indev || !s_canvas) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    lv_area_t ca;
    lv_obj_get_coords(s_canvas, &ca);
    float lx = (float)(pt.x - ca.x1) * CF_WORLD_W / (float)CF_CANVAS_W;
    float ly = (float)(pt.y - ca.y1) * CF_WORLD_H / (float)CF_CANVAS_H;

    float x_start = (s_my_side == 0) ? 92.0f : 716.0f;
    if (lx < x_start || lx >= x_start + 4.0f * 48.0f) return;
    if (ly < 32.0f || ly >= 32.0f + 4.0f * 96.0f) return;

    uint8_t gx = (uint8_t)((lx - x_start) / 48.0f);
    uint8_t gy = (uint8_t)((ly - 32.0f) / 96.0f);
    if (gx >= CF_GRID_COLS || gy >= CF_GRID_ROWS) return;

    s_flash_gx = (int8_t)gx;
    s_flash_gy = (int8_t)gy;
    s_flash_timer = 0.25f;

    float cx, cy;
    cf_grid_cell_center(s_my_side, gx, gy, &cx, &cy);

    if (s_mode == CF_MODE_JOIN_LAN) {
        char cmd[64];
        if (s_sel_bld < 0) { snprintf(cmd, sizeof(cmd), "{\"t\":\"s\",\"x\":%u,\"y\":%u}", gx, gy); play_sfx(SFX_SELL); }
        else { snprintf(cmd, sizeof(cmd), "{\"t\":\"b\",\"x\":%u,\"y\":%u,\"k\":%d}", gx, gy, (int)s_sel_bld); play_sfx(SFX_BUILD); }
        queue_client_cmd(cmd);
        spawn_burst(cx, cy, CF_COL_GOLD, 10, 60.0f, 3);
    } else {
        bool ok = false;
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (s_sel_bld < 0) ok = cf_game_sell(&s_game, s_my_side, gx, gy);
        else ok = cf_game_build(&s_game, s_my_side, gx, gy, (uint8_t)s_sel_bld);
        xSemaphoreGive(s_mux);
        if (ok) {
            play_sfx(s_sel_bld < 0 ? SFX_SELL : SFX_BUILD);
            spawn_burst(cx, cy, s_sel_bld < 0 ? CF_COL_RED : CF_COL_GOLD, 12, 65.0f, 3);
        }
    }
}

static void on_pick_bld(lv_event_t *e) { s_sel_bld = (int8_t)(intptr_t)lv_event_get_user_data(e); }
static void on_pick_sell(lv_event_t *e) { (void)e; s_sel_bld = (s_sel_bld < 0) ? 0 : -1; }

static void on_sfx_toggle(lv_event_t *e)
{
    (void)e;
    s_sfx_enabled = !s_sfx_enabled;
    if (s_btn_sfx) {
        lv_label_set_text(lv_obj_get_child(s_btn_sfx, 0), s_sfx_enabled ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE);
        lv_obj_set_style_border_color(s_btn_sfx, lv_color_hex(s_sfx_enabled ? CF_COL_GOLD : CF_COL_BORDER), LV_PART_MAIN);
    }
}

static void on_rescue_click(lv_event_t *e)
{
    (void)e;
    if (s_mode == CF_MODE_JOIN_LAN) {
        queue_client_cmd("{\"t\":\"rs\"}");
    } else {
        bool ok = false;
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        ok = cf_game_rescue_strike(&s_game, s_my_side);
        xSemaphoreGive(s_mux);
        if (ok) {
            s_screen_shake = 10.0f;
            play_sfx(SFX_RESCUE);
            spawn_burst(s_my_side == 0 ? 310.0f : 690.0f, 220.0f, CF_COL_GOLD, 24, 150.0f, 4);
        }
    }
}

static void on_menu_click(lv_event_t *e)
{
    (void)e;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_game.phase = CF_PHASE_LOBBY;
    if (s_mode != CF_MODE_HOST_LAN) s_mode = CF_MODE_VS_AI;
    xSemaphoreGive(s_mux);
}

static void on_race_pick(lv_event_t *e)
{
    s_pick_race = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_game.race[s_my_side] = s_pick_race;
    xSemaphoreGive(s_mux);
}

static void on_diff_pick(lv_event_t *e) { s_pick_diff = (uint8_t)(intptr_t)lv_event_get_user_data(e); }

static void on_start_ai(lv_event_t *e)
{
    (void)e;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_mode = CF_MODE_VS_AI;
    s_my_side = 0;
    uint8_t ai_r = (uint8_t)((s_pick_race + 1) % CF_RACE_COUNT);
    cf_game_init(&s_game, s_pick_race, ai_r, s_pick_diff);
    cf_game_start(&s_game);
    snprintf(s_net_status, sizeof(s_net_status), "VS AI (%s)",
             s_pick_diff == 0 ? "Easy" : (s_pick_diff == 1 ? "Normal" : "Brutal"));
    xSemaphoreGive(s_mux);
    play_sfx(SFX_BUILD);
}

static void on_host_lan(lv_event_t *e)
{
    (void)e;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_my_side = 0;
    s_game.race[0] = s_pick_race;
    if (s_mode == CF_MODE_HOST_LAN && s_peer_connected) {
        cf_game_start(&s_game);
    } else {
        s_mode = CF_MODE_HOST_LAN;
        s_game.phase = CF_PHASE_LOBBY;
        wifi_mgr_status_t ws = { 0 };
        wifi_manager_get_status(&ws);
        snprintf(s_net_status, sizeof(s_net_status),
                 ws.ip_str[0] ? "HOSTING %s:%d — Open Castle Fight on Android & tap JOIN!"
                              : "Connect Wi-Fi in SETUP first to host LAN!",
                 ws.ip_str, CF_LAN_TCP_PORT);
    }
    xSemaphoreGive(s_mux);
}

static void on_join_lan(lv_event_t *e)
{
    (void)e;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_disc_ip[0] && (now_ms() - s_disc_seen_ms) < 5000U) {
        snprintf(s_join_target_ip, sizeof(s_join_target_ip), "%s", s_disc_ip);
        s_my_side = 1;
        s_mode = CF_MODE_JOIN_LAN;
        snprintf(s_net_status, sizeof(s_net_status), "Connecting to %s...", s_join_target_ip);
    }
    xSemaphoreGive(s_mux);
}

static lv_obj_t *make_cf_btn(lv_obj_t *parent, const char *txt, int w, int h,
                             uint32_t bg, uint32_t border, uint32_t fg,
                             const lv_font_t *font, lv_event_cb_t cb, void *udata)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    lv_obj_set_style_border_width(b, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(b, 10, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(b, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(b, 4, LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, udata);
    if (txt) {
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_color(l, lv_color_hex(fg), LV_PART_MAIN);
        lv_obj_set_style_text_font(l, font ? font : &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_center(l);
    }
    return b;
}

/* -------------------- Main 30 FPS Game Loop Timer -------------------- */

static void cf_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t tnow = now_ms();
    float dt = (s_last_tick_ms > 0) ? (float)(tnow - s_last_tick_ms) / 1000.0f : 0.033f;
    if (dt > 0.1f) dt = 0.1f;
    s_last_tick_ms = tnow;

    s_anim_clock += dt;
    if (s_screen_shake > 0.0f) { s_screen_shake -= dt * 24.0f; if (s_screen_shake < 0.0f) s_screen_shake = 0.0f; }
    if (s_flash_timer > 0.0f)  { s_flash_timer -= dt; if (s_flash_timer < 0.0f) s_flash_timer = 0.0f; }
    for (int s = 0; s < 2; s++) {
        if (s_castle_hurt[s] > 0.0f) { s_castle_hurt[s] -= dt * 3.0f; if (s_castle_hurt[s] < 0.0f) s_castle_hurt[s] = 0.0f; }
    }
    step_particles(dt);

    cf_game_t snap;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_mode == CF_MODE_VS_AI) cf_game_step(&s_game, dt, true);
    else if (s_mode == CF_MODE_HOST_LAN) cf_game_step(&s_game, dt, false);
    snap = s_game;
    xSemaphoreGive(s_mux);

    /* Detect state deltas for automatic SFX, particles & screen shake (works in both Solo & LAN!) */
    for (int s = 0; s < 2; s++) {
        if (snap.castle_hp[s] < s_prev_chp[s] && snap.phase == CF_PHASE_PLAYING) {
            s_castle_hurt[s] = 1.0f;
            s_screen_shake = 4.5f;
            spawn_burst(s == 0 ? 68.0f : 932.0f, 220.0f, 0xFF5252, 8, 95.0f, 3);
            play_sfx(SFX_CASTLE_HIT);
        }
        if (snap.rescue_flash[s] > 0.5f && s_prev_rflash[s] <= 0.1f) {
            s_screen_shake = 10.0f;
            spawn_burst(s == 0 ? 310.0f : 690.0f, 220.0f, CF_COL_GOLD, 22, 140.0f, 4);
            play_sfx(SFX_RESCUE);
        }
        s_prev_chp[s] = snap.castle_hp[s];
        s_prev_rflash[s] = snap.rescue_flash[s];
    }
    if (snap.gold[s_my_side] >= s_prev_gold[s_my_side] + 25 && snap.phase == CF_PHASE_PLAYING) {
        play_sfx(SFX_GOLD);
    }
    s_prev_gold[0] = snap.gold[0];
    s_prev_gold[1] = snap.gold[1];

    if (snap.phase == CF_PHASE_GAMEOVER && s_prev_phase == CF_PHASE_PLAYING) {
        play_sfx(snap.winner == (int8_t)s_my_side ? SFX_VICTORY : SFX_DEFEAT);
    }
    s_prev_phase = snap.phase;

    /* Update Top HUD */
    if (s_bar_hp_l) lv_bar_set_value(s_bar_hp_l, snap.castle_hp[0], LV_ANIM_OFF);
    if (s_bar_hp_r) lv_bar_set_value(s_bar_hp_r, snap.castle_hp[1], LV_ANIM_OFF);
    char buf[64];
    if (s_lbl_hp_l) {
        snprintf(buf, sizeof(buf), "%s  %d", cf_race_name(snap.race[0]), (int)snap.castle_hp[0]);
        lv_label_set_text(s_lbl_hp_l, buf);
    }
    if (s_lbl_hp_r) {
        snprintf(buf, sizeof(buf), "%d  %s", (int)snap.castle_hp[1], cf_race_name(snap.race[1]));
        lv_label_set_text(s_lbl_hp_r, buf);
    }
    if (s_lbl_mid) {
        snprintf(buf, sizeof(buf), "%02d:%02d  |  INC %ds  |  %s",
                 (int)snap.elapsed_s / 60, (int)snap.elapsed_s % 60,
                 (int)ceilf(snap.income_timer_s),
                 s_mode == CF_MODE_VS_AI ? "VS AI" : (s_peer_connected ? "LAN LIVE" : "LAN WAIT"));
        lv_label_set_text(s_lbl_mid, buf);
    }
    if (s_lbl_gold) {
        snprintf(buf, sizeof(buf), "GOLD: %ldg  (+%d)", (long)snap.gold[s_my_side], (int)snap.income[s_my_side]);
        lv_label_set_text(s_lbl_gold, buf);
    }

    refresh_build_hud(&snap);
    refresh_overlay(&snap);
    render_battlefield_hd(&snap);
}

/* -------------------- App Lifecycle -------------------- */

static void castle_fight_open(lv_obj_t *parent)
{
    ensure_mux();
    s_sel_bld = 0;
    s_mode = CF_MODE_VS_AI;
    s_my_side = 0;
    s_peer_connected = false;
    s_has_out_cmd = false;
    s_screen_shake = 0.0f;
    s_castle_hurt[0] = s_castle_hurt[1] = 0.0f;
    memset(s_parts, 0, sizeof(s_parts));
    cf_game_init(&s_game, s_pick_race, CF_RACE_ORC, s_pick_diff);
    s_prev_chp[0] = s_prev_chp[1] = CF_CASTLE_MAX_HP;
    s_prev_gold[0] = s_prev_gold[1] = 200;
    s_prev_phase = CF_PHASE_LOBBY;
    s_prev_rflash[0] = s_prev_rflash[1] = 0.0f;
    snprintf(s_net_status, sizeof(s_net_status), "Ready — Play VS AI or Host/Join Wi-Fi LAN vs Android!");

    lv_obj_set_layout(parent, LV_LAYOUT_NONE);
    lv_obj_set_style_bg_color(parent, lv_color_hex(CF_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, LV_PART_MAIN);

    /* Allocate double PSRAM RGB565 buffers (live canvas + decoded painted Warcraft map) */
    s_fb    = heap_caps_calloc(CF_CANVAS_W * CF_CANVAS_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_bg_fb = heap_caps_calloc(CF_CANVAS_W * CF_CANVAS_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_bg_fb && !decode_embedded_map_bg(s_bg_fb)) {
        build_fallback_bg(s_bg_fb);
    }

    /* 1. Top Battle HUD (46px) */
    lv_obj_t *top = lv_obj_create(parent);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(top, 0, 0);
    lv_obj_set_size(top, UI_SCREEN_WIDTH, 46);
    lv_obj_set_style_bg_color(top, lv_color_hex(CF_COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_border_width(top, 2, LV_PART_MAIN);
    lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_color(top, lv_color_hex(0x524224), LV_PART_MAIN);
    lv_obj_set_style_radius(top, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(top, 0, LV_PART_MAIN);

    s_bar_hp_l = lv_bar_create(top);
    lv_obj_set_pos(s_bar_hp_l, 10, 8);
    lv_obj_set_size(s_bar_hp_l, 180, 12);
    lv_bar_set_range(s_bar_hp_l, 0, CF_CASTLE_MAX_HP);
    lv_obj_set_style_bg_color(s_bar_hp_l, lv_color_hex(0x1E2534), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_hp_l, lv_color_hex(CF_COL_BLUE), LV_PART_INDICATOR);

    s_lbl_hp_l = lv_label_create(top);
    lv_obj_set_pos(s_lbl_hp_l, 10, 24);
    lv_obj_set_style_text_color(s_lbl_hp_l, lv_color_hex(CF_COL_BLUE), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hp_l, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_mid = lv_label_create(top);
    lv_obj_align(s_lbl_mid, LV_ALIGN_TOP_MID, -65, 6);
    lv_obj_set_style_text_color(s_lbl_mid, lv_color_hex(CF_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_mid, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_gold = lv_label_create(top);
    lv_obj_align(s_lbl_gold, LV_ALIGN_TOP_MID, -65, 24);
    lv_obj_set_style_text_color(s_lbl_gold, lv_color_hex(CF_COL_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_gold, &lv_font_montserrat_14, LV_PART_MAIN);

    s_bar_hp_r = lv_bar_create(top);
    lv_obj_set_pos(s_bar_hp_r, 696, 8);
    lv_obj_set_size(s_bar_hp_r, 180, 12);
    lv_bar_set_range(s_bar_hp_r, 0, CF_CASTLE_MAX_HP);
    lv_obj_set_style_bg_color(s_bar_hp_r, lv_color_hex(0x1E2534), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_hp_r, lv_color_hex(CF_COL_RED), LV_PART_INDICATOR);

    s_lbl_hp_r = lv_label_create(top);
    lv_obj_set_pos(s_lbl_hp_r, 696, 24);
    lv_obj_set_style_text_color(s_lbl_hp_r, lv_color_hex(CF_COL_RED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hp_r, &lv_font_montserrat_12, LV_PART_MAIN);

    s_btn_sfx = make_cf_btn(top, s_sfx_enabled ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE, 42, 34,
                            CF_COL_CARD_ALT, CF_COL_GOLD, CF_COL_GOLD, &lv_font_montserrat_14, on_sfx_toggle, NULL);
    lv_obj_set_pos(s_btn_sfx, 886, 5);

    lv_obj_t *bmenu = make_cf_btn(top, "MENU", 80, 34, CF_COL_CARD_ALT, CF_COL_BORDER, CF_COL_TEXT,
                                  &lv_font_montserrat_12, on_menu_click, NULL);
    lv_obj_set_pos(bmenu, 934, 5);

    /* 2. Center Interactive Painted RGB565 Battlefield Canvas (1024 x 400) */
    s_canvas = lv_canvas_create(parent);
    lv_obj_set_pos(s_canvas, 0, 46);
    lv_obj_set_size(s_canvas, CF_CANVAS_W, CF_CANVAS_H);
    if (s_fb) lv_canvas_set_buffer(s_canvas, s_fb, CF_CANVAS_W, CF_CANVAS_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, on_canvas_click, LV_EVENT_CLICKED, NULL);

    /* 3. Bottom RPG Build HUD (94px: y=446..540) */
    lv_obj_t *bot = lv_obj_create(parent);
    lv_obj_remove_flag(bot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(bot, 0, 446);
    lv_obj_set_size(bot, UI_SCREEN_WIDTH, 94);
    lv_obj_set_style_bg_color(bot, lv_color_hex(CF_COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_border_width(bot, 2, LV_PART_MAIN);
    lv_obj_set_style_border_side(bot, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
    lv_obj_set_style_border_color(bot, lv_color_hex(0x524224), LV_PART_MAIN);
    lv_obj_set_style_radius(bot, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bot, 0, LV_PART_MAIN);

    for (int i = 0; i < CF_BLD_COUNT; i++) {
        s_btn_bld[i] = make_cf_btn(bot, "BLD", 148, 78, CF_COL_CARD_ALT, CF_COL_BORDER, CF_COL_TEXT,
                                   &lv_font_montserrat_12, on_pick_bld, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_bld[i], 8 + i * 154, 8);
        s_lbl_bld[i] = lv_obj_get_child(s_btn_bld[i], 0);
    }

    s_btn_sell = make_cf_btn(bot, "SELL\n70%", 88, 78, CF_COL_CARD_ALT, CF_COL_BORDER, CF_COL_TEXT,
                             &lv_font_montserrat_12, on_pick_sell, NULL);
    lv_obj_set_pos(s_btn_sell, 780, 8);

    s_btn_rescue = make_cf_btn(bot, LV_SYMBOL_CHARGE " RESCUE\nREADY!", 142, 78, CF_COL_GOLD, CF_COL_GOLD, CF_COL_BG,
                               &lv_font_montserrat_12, on_rescue_click, NULL);
    lv_obj_set_pos(s_btn_rescue, 874, 8);

    /* 4. Lobby / Victory Overlay Card */
    s_overlay = lv_obj_create(parent);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_overlay, 760, 344);
    lv_obj_set_pos(s_overlay, (UI_SCREEN_WIDTH - 760) / 2, 72);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x0E131E), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_overlay, lv_color_hex(CF_COL_GOLD), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_overlay, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(s_overlay, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_overlay, 18, LV_PART_MAIN);

    s_ov_title = lv_label_create(s_overlay);
    lv_obj_set_pos(s_ov_title, 0, 0);
    lv_obj_set_style_text_font(s_ov_title, &lv_font_montserrat_24, LV_PART_MAIN);

    s_ov_sub = lv_label_create(s_overlay);
    lv_obj_set_pos(s_ov_sub, 0, 34);
    lv_obj_set_width(s_ov_sub, 720);
    lv_obj_set_style_text_color(s_ov_sub, lv_color_hex(CF_COL_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_ov_sub, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *rl = lv_label_create(s_overlay);
    lv_label_set_text(rl, "CHOOSE YOUR RACE:");
    lv_obj_set_pos(rl, 0, 62);
    lv_obj_set_style_text_color(rl, lv_color_hex(CF_COL_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(rl, &lv_font_montserrat_12, LV_PART_MAIN);

    static const char *RN[3] = { "IRONHOLD\n(Human • Balanced)", "BLOODTUSK\n(Orc • Splash/Heavy)", "DREADKEEP\n(Undead • Swarm/Frost)" };
    for (int i = 0; i < 3; i++) {
        s_btn_races[i] = make_cf_btn(s_overlay, RN[i], 232, 52, CF_COL_CARD_ALT, CF_COL_GOLD, CF_COL_TEXT,
                                     &lv_font_montserrat_12, on_race_pick, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_races[i], i * 244, 82);
    }

    lv_obj_t *dl = lv_label_create(s_overlay);
    lv_label_set_text(dl, "AI DIFFICULTY:");
    lv_obj_set_pos(dl, 0, 146);
    lv_obj_set_style_text_color(dl, lv_color_hex(CF_COL_CYAN), LV_PART_MAIN);
    lv_obj_set_style_text_font(dl, &lv_font_montserrat_12, LV_PART_MAIN);

    static const char *DN[3] = { "EASY", "NORMAL", "BRUTAL" };
    for (int i = 0; i < 3; i++) {
        s_btn_diffs[i] = make_cf_btn(s_overlay, DN[i], 106, 36, CF_COL_CARD_ALT, CF_COL_CYAN, CF_COL_TEXT,
                                     &lv_font_montserrat_12, on_diff_pick, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_diffs[i], 124 + i * 116, 138);
    }

    lv_obj_t *b;
    b = make_cf_btn(s_overlay, LV_SYMBOL_PLAY "  PLAY VS AI", 352, 54, CF_COL_GOLD, CF_COL_GOLD, CF_COL_BG,
                    &lv_font_montserrat_16, on_start_ai, NULL);
    lv_obj_set_pos(b, 0, 188);

    b = make_cf_btn(s_overlay, LV_SYMBOL_WIFI "  HOST LAN (VS ANDROID)", 352, 54, CF_COL_BLUE, CF_COL_BLUE, CF_COL_BG,
                    &lv_font_montserrat_16, on_host_lan, NULL);
    lv_obj_set_pos(b, 368, 188);

    s_btn_join_host = make_cf_btn(s_overlay, LV_SYMBOL_WIFI " SCANNING LAN FOR ANDROID HOST...", 720, 42,
                                  CF_COL_CARD_ALT, CF_COL_BORDER, CF_COL_MUTED, &lv_font_montserrat_12, on_join_lan, NULL);
    lv_obj_set_pos(s_btn_join_host, 0, 252);

    s_lbl_lan_info = lv_label_create(s_overlay);
    lv_obj_set_pos(s_lbl_lan_info, 0, 298);
    lv_obj_set_width(s_lbl_lan_info, 720);
    lv_obj_set_style_text_color(s_lbl_lan_info, lv_color_hex(CF_COL_CYAN), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_lan_info, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Start Battle SFX worker + LAN discovery/multiplayer task */
    if (!s_sfx_q) s_sfx_q = xQueueCreate(8, sizeof(uint8_t));
    s_sfx_run = true;
    xTaskCreate(cf_sfx_task_fn, "cf_sfx", 4096, NULL, 3, &s_sfx_task);

    s_net_run = true;
    xTaskCreate(cf_net_task_fn, "cf_net", 6144, NULL, 4, &s_net_task);

    s_last_tick_ms = now_ms();
    s_timer = lv_timer_create(cf_timer_cb, 33, NULL); /* 30 FPS */
    ESP_LOGI(TAG, "Castle Fight HD ready (1024x400 painted map + ES8311 SFX + LAN TCP:%d UDP:%d)",
             CF_LAN_TCP_PORT, CF_LAN_UDP_PORT);
}

static void castle_fight_close(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_net_run = false;
    s_sfx_run = false;
    for (int i = 0; i < 30 && (s_net_task != NULL || s_sfx_task != NULL); i++) vTaskDelay(pdMS_TO_TICKS(20));

    s_canvas = s_overlay = s_ov_title = s_ov_sub = NULL;
    s_bar_hp_l = s_bar_hp_r = s_lbl_hp_l = s_lbl_hp_r = s_lbl_mid = s_lbl_gold = s_btn_sfx = NULL;
    s_btn_sell = s_btn_rescue = s_btn_join_host = s_lbl_lan_info = NULL;
    memset(s_btn_bld, 0, sizeof(s_btn_bld));
    memset(s_lbl_bld, 0, sizeof(s_lbl_bld));
    memset(s_btn_races, 0, sizeof(s_btn_races));
    memset(s_btn_diffs, 0, sizeof(s_btn_diffs));

    if (s_fb)    { free(s_fb);    s_fb = NULL; }
    if (s_bg_fb) { free(s_bg_fb); s_bg_fb = NULL; }
}

static const app_desc_t s_desc = {
    .id = APP_ID_CASTLE_FIGHT,
    .title = "Castle Fight",
    .subtitle = "HD WC3 arena + painted map + LAN vs Android",
    .badge_text = "HD 2P",
    .icon_symbol = LV_SYMBOL_PLAY,
    .accent_hex = UI_ACCENT_CASTLE,
    .on_open = castle_fight_open,
    .on_close = castle_fight_close,
};

const app_desc_t *app_castle_fight_desc(void)
{
    return &s_desc;
}
