#include "app_registry.h"
#include "ui_theme.h"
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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "app_cf";

/* Battlefield RGB565 PSRAM canvas dimensions (fits between 44px top HUD and 88px bottom build bar) */
#define CF_CANVAS_W  1024
#define CF_CANVAS_H  404

#define CF_COL_BG       0x0B0E14
#define CF_COL_CARD     0x151B26
#define CF_COL_CARD_ALT 0x1E2636
#define CF_COL_BORDER   0x2D384F
#define CF_COL_GOLD     0xF4B942
#define CF_COL_BLUE     0x3B9EFF
#define CF_COL_RED      0xFF4757
#define CF_COL_GREEN    0x2ECC71
#define CF_COL_CYAN     0x00E5FF
#define CF_COL_PURPLE   0xB56BFF
#define CF_COL_TEXT     0xF2F5FA
#define CF_COL_MUTED    0x8C99B2

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

static inline uint16_t hex565(uint32_t hex)
{
    return rgb565((uint8_t)((hex >> 16) & 0xFF), (uint8_t)((hex >> 8) & 0xFF), (uint8_t)(hex & 0xFF));
}

/* -------------------- Game & Network State -------------------- */

static SemaphoreHandle_t s_mux = NULL;
static cf_game_t s_game;
static cf_net_mode_t s_mode = CF_MODE_VS_AI;
static uint8_t s_my_side = 0;         /* 0=Left (AI/Host), 1=Right (Join LAN) */
static int8_t s_sel_bld = 0;          /* 0..4 build, -1 = SELL mode */
static uint8_t s_pick_race = CF_RACE_HUMAN;
static uint8_t s_pick_diff = 1;       /* 0=Easy, 1=Normal, 2=Brutal */

/* LAN networking */
static volatile bool s_net_run = false;
static TaskHandle_t s_net_task = NULL;
static bool s_peer_connected = false;
static char s_net_status[80] = "Solo Mode";
static char s_disc_ip[32] = "";
static char s_disc_name[32] = "";
static uint8_t s_disc_race = 0;
static uint32_t s_disc_seen_ms = 0;
static char s_join_target_ip[32] = "";

/* Pending client outbound command queue (for JOIN LAN mode) */
static char s_out_cmd[128] = "";
static bool s_has_out_cmd = false;

/* Canvas & LVGL handles */
static uint16_t *s_fb = NULL;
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

static void ensure_mux(void)
{
    if (!s_mux) s_mux = xSemaphoreCreateMutex();
}

static void queue_client_cmd(const char *cmd_line)
{
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    snprintf(s_out_cmd, sizeof(s_out_cmd), "%s\n", cmd_line);
    s_has_out_cmd = true;
    xSemaphoreGive(s_mux);
}

/* -------------------- LAN Network Task (TCP :8155 + UDP :8156) -------------------- */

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
    int srv_fd = -1;
    int udp_fd = -1;
    int cli_fd = -1;
    char *tx_buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tx_buf) tx_buf = malloc(4096);
    char *rx_buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rx_buf) rx_buf = malloc(4096);
    size_t rx_len = 0;

    /* Create UDP socket bound to CF_LAN_UDP_PORT for beacon TX (Host) + RX (Discovery) */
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

    uint32_t last_beacon_ms = 0;
    uint32_t last_snap_ms = 0;
    cf_net_mode_t prev_mode = CF_MODE_VS_AI;

    while (s_net_run) {
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        cf_net_mode_t mode = s_mode;
        char target_ip[32];
        snprintf(target_ip, sizeof(target_ip), "%s", s_join_target_ip);
        xSemaphoreGive(s_mux);

        /* Handle mode transitions */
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

        /* Always listen for UDP discovery beacons from Android hosts */
        if (udp_fd >= 0) {
            char bbuf[160];
            struct sockaddr_in from = { 0 };
            socklen_t flen = sizeof(from);
            int rn = recvfrom(udp_fd, bbuf, sizeof(bbuf) - 1, 0, (struct sockaddr *)&from, &flen);
            if (rn > 10) {
                bbuf[rn] = '\0';
                /* CF2|HOST|<ip>|8155|<name>|<race>|<phase> */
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

        /* HOST LAN mode: broadcast UDP beacon + accept Android client + 10Hz state sync */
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
                /* Read client commands */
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

                /* Broadcast 10Hz game snapshot to Android */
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
        }
        /* JOIN LAN mode: connect TCP to Android host, send commands, decode 10Hz snapshots */
        else if (mode == CF_MODE_JOIN_LAN && target_ip[0]) {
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
                /* Send queued command */
                char cmd_copy[128] = "";
                xSemaphoreTake(s_mux, portMAX_DELAY);
                if (s_has_out_cmd) {
                    snprintf(cmd_copy, sizeof(cmd_copy), "%s", s_out_cmd);
                    s_has_out_cmd = false;
                }
                xSemaphoreGive(s_mux);
                if (cmd_copy[0]) {
                    send(cli_fd, cmd_copy, strlen(cmd_copy), 0);
                }

                /* Receive 10Hz state snapshots from Host */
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

/* -------------------- Fast Direct RGB565 Software Renderer -------------------- */

static inline void fb_fill_rect(int x, int y, int w, int h, uint16_t col)
{
    if (!s_fb || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w) > CF_CANVAS_W ? CF_CANVAS_W : (x + w);
    int y1 = (y + h) > CF_CANVAS_H ? CF_CANVAS_H : (y + h);
    for (int py = y0; py < y1; py++) {
        uint16_t *row = &s_fb[py * CF_CANVAS_W];
        for (int px = x0; px < x1; px++) row[px] = col;
    }
}

static void fb_draw_rect_outline(int x, int y, int w, int h, uint16_t col)
{
    fb_fill_rect(x, y, w, 1, col);
    fb_fill_rect(x, y + h - 1, w, 1, col);
    fb_fill_rect(x, y, 1, h, col);
    fb_fill_rect(x + w - 1, y, 1, h, col);
}

static void fb_fill_circle(int cx, int cy, int r, uint16_t col)
{
    if (!s_fb || r <= 0) return;
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= CF_CANVAS_H) continue;
        uint16_t *row = &s_fb[py * CF_CANVAS_W];
        int dx_lim = (int)sqrtf((float)(r2 - dy * dy));
        int x0 = cx - dx_lim; if (x0 < 0) x0 = 0;
        int x1 = cx + dx_lim; if (x1 >= CF_CANVAS_W) x1 = CF_CANVAS_W - 1;
        for (int px = x0; px <= x1; px++) row[px] = col;
    }
}

static void fb_draw_line(int x0, int y0, int x1, int y1, uint16_t col, int thick)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        fb_fill_rect(x0 - thick / 2, y0 - thick / 2, thick, thick, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static inline int wx_to_px(float wx) { return (int)(wx * (float)CF_CANVAS_W / CF_WORLD_W); }
static inline int wy_to_py(float wy) { return (int)(wy * (float)CF_CANVAS_H / CF_WORLD_H); }

static uint16_t race_accent_565(uint8_t race, uint8_t side)
{
    if (side == 0) {
        if (race == CF_RACE_HUMAN)  return hex565(0x3B9EFF);
        if (race == CF_RACE_ORC)    return hex565(0x4CD137);
        return hex565(0x9C6BFF);
    } else {
        if (race == CF_RACE_HUMAN)  return hex565(0xFF6B4A);
        if (race == CF_RACE_ORC)    return hex565(0xFF4757);
        return hex565(0xE056FD);
    }
}

static void draw_castle(int side, int hp, uint8_t race)
{
    int x = (side == 0) ? 8 : (CF_CANVAS_W - 76);
    int y = 92, w = 68, h = 220;
    uint16_t stone = hex565(0x3D4657);
    uint16_t stone_dk = hex565(0x272E3B);
    uint16_t stone_lt = hex565(0x5B677D);
    uint16_t team = race_accent_565(race, (uint8_t)side);
    uint16_t gold = hex565(CF_COL_GOLD);

    /* Main keep */
    fb_fill_rect(x, y, w, h, stone);
    fb_draw_rect_outline(x, y, w, h, stone_lt);
    /* Top & bottom watchtowers */
    fb_fill_rect(x - 4, y - 18, w + 8, 28, stone_lt);
    fb_fill_rect(x - 4, y + h - 10, w + 8, 28, stone_lt);
    /* Battlements */
    for (int i = 0; i < 4; i++) {
        fb_fill_rect(x + i * 18, y - 26, 10, 10, stone_lt);
        fb_fill_rect(x + i * 18, y + h + 16, 10, 10, stone_lt);
    }
    /* Gatehouse & glowing team banner */
    int gx = (side == 0) ? (x + w - 18) : (x + 2);
    fb_fill_rect(gx, y + 84, 16, 52, stone_dk);
    fb_fill_rect(x + 20, y + 40, 28, 14, team);
    fb_fill_rect(x + 20, y + 164, 28, 14, team);
    fb_fill_rect(x + 26, y + 96, 16, 28, gold);

    /* Damage cracks when below 50% HP */
    if (hp < CF_CASTLE_MAX_HP / 2) {
        fb_draw_line(x + 12, y + 30, x + 46, y + 80, hex565(0x12151C), 2);
        fb_draw_line(x + 50, y + 120, x + 18, y + 190, hex565(0x12151C), 2);
    }

    /* On-castle vertical HP bar */
    int hp_h = (hp * 180) / CF_CASTLE_MAX_HP;
    if (hp_h < 0) hp_h = 0;
    int bx = (side == 0) ? 2 : (CF_CANVAS_W - 7);
    fb_fill_rect(bx, y + 20, 5, 180, hex565(0x1A1E28));
    uint16_t hp_col = (hp > 750) ? hex565(CF_COL_GREEN) : (hp > 350 ? gold : hex565(CF_COL_RED));
    fb_fill_rect(bx, y + 20 + (180 - hp_h), 5, hp_h, hp_col);
}

static void render_battlefield(const cf_game_t *g)
{
    if (!s_fb) return;

    /* 1. Lush dark-emerald courtyard & stone road lanes */
    uint16_t grass1 = hex565(0x16241D);
    uint16_t grass2 = hex565(0x1A2B22);
    uint16_t road   = hex565(0x272A2E);
    uint16_t road_e = hex565(0x34383F);

    for (int y = 0; y < CF_CANVAS_H; y += 26) {
        fb_fill_rect(0, y, CF_CANVAS_W, 26, ((y / 26) & 1) ? grass1 : grass2);
    }

    /* 3 stone battle roads spanning from left castle to right castle */
    fb_fill_rect(72,  70, CF_CANVAS_W - 144, 34, road);
    fb_fill_rect(72, 185, CF_CANVAS_W - 144, 36, road);
    fb_fill_rect(72, 300, CF_CANVAS_W - 144, 34, road);
    fb_fill_rect(72, 184, CF_CANVAS_W - 144,  2, road_e);
    fb_fill_rect(72, 221, CF_CANVAS_W - 144,  2, road_e);

    /* Center battle divider & arcane rune ring */
    fb_fill_rect(CF_CANVAS_W / 2 - 1, 8, 2, CF_CANVAS_H - 16, hex565(0x2C3B34));
    fb_fill_circle(CF_CANVAS_W / 2, CF_CANVAS_H / 2, 36, hex565(0x222933));
    fb_fill_circle(CF_CANVAS_W / 2, CF_CANVAS_H / 2, 26, hex565(0x19232E));
    fb_fill_circle(CF_CANVAS_W / 2, CF_CANVAS_H / 2,  8, hex565(CF_COL_GOLD));

    /* 2. Build Grids (highlight my playable side brightly!) */
    for (int side = 0; side < 2; side++) {
        bool mine = ((uint8_t)side == s_my_side);
        uint16_t cell_bg = mine ? hex565(0x1D2D27) : hex565(0x1B2226);
        uint16_t cell_bd = mine ? (s_sel_bld < 0 ? hex565(CF_COL_RED) : hex565(0x3B6652)) : hex565(0x2B333D);
        for (int gx = 0; gx < CF_GRID_COLS; gx++) {
            for (int gy = 0; gy < CF_GRID_ROWS; gy++) {
                float cx, cy;
                cf_grid_cell_center((uint8_t)side, (uint8_t)gx, (uint8_t)gy, &cx, &cy);
                int px = wx_to_px(cx - 21.0f);
                int py = wy_to_py(cy - 40.0f);
                int pw = wx_to_px(42.0f);
                int ph = wy_to_py(80.0f);
                fb_fill_rect(px, py, pw, ph, cell_bg);
                fb_draw_rect_outline(px, py, pw, ph, cell_bd);
            }
        }
    }

    /* 3. Castles */
    draw_castle(0, g->castle_hp[0], g->race[0]);
    draw_castle(1, g->castle_hp[1], g->race[1]);

    /* 4. Placed Buildings (distinct silhouettes per btype + live spawn progress bar) */
    for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
        const cf_building_t *b = &g->buildings[i];
        if (!b->active) continue;
        float cx, cy;
        cf_grid_cell_center(b->side, b->gx, b->gy, &cx, &cy);
        int px = wx_to_px(cx - 18.0f);
        int py = wy_to_py(cy - 32.0f);
        int pw = wx_to_px(36.0f);
        int ph = wy_to_py(64.0f);

        uint16_t team = race_accent_565(g->race[b->side], b->side);
        uint16_t base = hex565(0x2C3442);
        uint16_t roof = team;
        if (b->btype == CF_BLD_RANGED) roof = hex565(0x2ECC71);
        else if (b->btype == CF_BLD_HEAVY) roof = hex565(0xF39C12);
        else if (b->btype == CF_BLD_TOWER) roof = hex565(0x00E5FF);
        else if (b->btype == CF_BLD_INCOME) roof = hex565(CF_COL_GOLD);

        fb_fill_rect(px, py + 10, pw, ph - 16, base);
        fb_draw_rect_outline(px, py + 10, pw, ph - 16, team);

        if (b->btype == CF_BLD_TOWER) {
            /* Tall turret spire */
            fb_fill_rect(px + 9, py - 4, pw - 18, ph - 12, hex565(0x4E5B70));
            fb_fill_circle(px + pw / 2, py + 4, 8, roof);
        } else if (b->btype == CF_BLD_INCOME) {
            /* Glowing gold vault / altar */
            fb_fill_rect(px + 5, py + 6, pw - 10, 14, hex565(CF_COL_GOLD));
            fb_fill_circle(px + pw / 2, py + 32, 9, hex565(CF_COL_GOLD));
        } else {
            /* Barracks pitched roof + emblem */
            fb_fill_rect(px - 2, py + 4, pw + 4, 14, roof);
            fb_fill_rect(px + 4, py - 2, pw - 8, 8, roof);
            fb_fill_rect(px + pw / 2 - 5, py + 28, 10, 16, hex565(0x11151E));
            if (b->btype == CF_BLD_HEAVY) {
                fb_fill_rect(px + 4, py + 20, pw - 8, 4, hex565(CF_COL_GOLD));
            }
        }

        /* Spawn / cooldown progress bar along bottom of building */
        fb_fill_rect(px + 2, py + ph - 4, pw - 4, 5, hex565(0x11141B));
        int fill_w = ((pw - 4) * (int)b->prog_pct) / 100;
        if (fill_w > 0) fb_fill_rect(px + 2, py + ph - 4, fill_w, 5, roof);
    }

    /* 5. Units (animated bob, race/class silhouettes, attack flash, slow tint, floating HP bar) */
    uint32_t t = now_ms();
    for (int i = 0; i < CF_MAX_UNITS; i++) {
        const cf_unit_t *u = &g->units[i];
        if (!u->active) continue;
        int ux = wx_to_px(u->x);
        int uy = wy_to_py(u->y) + (((t / 130 + (uint32_t)i) & 1) ? -1 : 1);
        int rad = (u->utype == 2) ? 10 : (u->utype == 0 ? 7 : 6);

        uint16_t col = race_accent_565(g->race[u->side], u->side);
        if (u->flags & 2) col = hex565(CF_COL_CYAN); /* frost slowed */
        if (u->flags & 1) col = hex565(0xFFFFFF);    /* attack flash */

        /* Ground shadow */
        fb_fill_rect(ux - rad, uy + rad - 2, rad * 2, 4, hex565(0x0D1411));
        /* Body */
        fb_fill_circle(ux, uy, rad, col);
        /* Class insignia: shield/bow/crown */
        int dir = (u->side == 0) ? 1 : -1;
        if (u->utype == 0) {
            /* Melee shield + sword */
            fb_fill_rect(ux + dir * (rad - 1), uy - 5, 4, 10, hex565(0xDCE4F0));
        } else if (u->utype == 1) {
            /* Ranged bow/staff */
            fb_fill_rect(ux + dir * (rad), uy - 7, 2, 14, hex565(CF_COL_GOLD));
        } else {
            /* Heavy mount + golden crest */
            fb_fill_rect(ux - 7, uy - rad - 3, 14, 4, hex565(CF_COL_GOLD));
            fb_fill_rect(ux + dir * (rad), uy - 4, 6, 4, hex565(0xFFFFFF));
        }

        /* Floating HP bar */
        int bw = rad * 2 + 4;
        int hp_w = (u->max_hp > 0) ? (bw * u->hp) / u->max_hp : bw;
        if (hp_w < 1) hp_w = 1;
        fb_fill_rect(ux - bw / 2, uy - rad - 8, bw, 3, hex565(0x141820));
        fb_fill_rect(ux - bw / 2, uy - rad - 8, hp_w, 3,
                     (u->side == 0) ? hex565(CF_COL_BLUE) : hex565(CF_COL_RED));
    }

    /* 6. Projectiles */
    for (int i = 0; i < CF_MAX_PROJECTILES; i++) {
        const cf_projectile_t *p = &g->projs[i];
        if (!p->active) continue;
        uint16_t pcol = hex565(0xFFF3B0);
        if (p->kind == 1) pcol = hex565(0xFF7B00);
        else if (p->kind == 2) pcol = hex565(0x00E5FF);
        else if (p->kind == 3) pcol = hex565(0xD980FA);
        fb_draw_line(wx_to_px(p->x), wy_to_py(p->y), wx_to_px(p->tx), wy_to_py(p->ty), pcol, (p->kind == 0) ? 2 : 3);
        fb_fill_circle(wx_to_px(p->tx), wy_to_py(p->ty), (p->kind == 1) ? 7 : 4, pcol);
    }

    /* 7. Rescue Strike Dramatic Lightning VFX */
    for (int s = 0; s < 2; s++) {
        if (g->rescue_flash[s] <= 0.0f) continue;
        int x0 = (s == 0) ? 80 : (CF_CANVAS_W / 2);
        int x1 = (s == 0) ? (CF_CANVAS_W / 2) : (CF_CANVAS_W - 80);
        uint16_t bolt = hex565(CF_COL_GOLD);
        for (int b = 0; b < 5; b++) {
            int bx = x0 + ((x1 - x0) * (b + 1)) / 6;
            fb_draw_line(bx, 0, bx + ((b & 1) ? 24 : -24), 140, bolt, 4);
            fb_draw_line(bx + ((b & 1) ? 24 : -24), 140, bx, 280, hex565(0xFFFFFF), 3);
            fb_draw_line(bx, 280, bx + ((b & 1) ? -18 : 18), CF_CANVAS_H - 1, bolt, 4);
        }
    }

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
        char btxt[44];
        snprintf(btxt, sizeof(btxt), "%s\n%s  %dg", cf_building_name(my_race, (uint8_t)i),
                 cf_building_short(my_race, (uint8_t)i), cost);
        lv_label_set_text(s_lbl_bld[i], btxt);
        lv_obj_set_style_bg_color(s_btn_bld[i], lv_color_hex(sel ? 0x2D3B55 : (afford ? CF_COL_CARD_ALT : 0x12151E)), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_btn_bld[i], lv_color_hex(sel ? CF_COL_GOLD : (afford ? CF_COL_BORDER : 0x202634)), LV_PART_MAIN);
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
    bool show = (g->phase != CF_PHASE_PLAYING);
    if (!show) {
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);

    if (g->phase == CF_PHASE_GAMEOVER) {
        bool i_won = (g->winner == (int8_t)s_my_side);
        lv_label_set_text(s_ov_title, i_won ? "VICTORY! CASTLE DESTROYED!" : "DEFEAT! YOUR CASTLE FELL");
        lv_obj_set_style_text_color(s_ov_title, lv_color_hex(i_won ? CF_COL_GOLD : CF_COL_RED), LV_PART_MAIN);
        char sb[96];
        snprintf(sb, sizeof(sb), "Time %02d:%02d  |  %s vs %s  —  Pick mode or rematch below",
                 (int)g->elapsed_s / 60, (int)g->elapsed_s % 60,
                 cf_race_name(g->race[0]), cf_race_name(g->race[1]));
        lv_label_set_text(s_ov_sub, sb);
    } else {
        lv_label_set_text(s_ov_title, "CASTLE FIGHT  //  WARCRAFT ARENA");
        lv_obj_set_style_text_color(s_ov_title, lv_color_hex(CF_COL_GOLD), LV_PART_MAIN);
        lv_label_set_text(s_ov_sub, "Build barracks & towers on your grid — crush the enemy castle solo or live vs Android!");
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

    if (s_lbl_lan_info) {
        lv_label_set_text(s_lbl_lan_info, s_net_status);
    }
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

    /* Map tap to grid cell on my playable side */
    float x_start = (s_my_side == 0) ? 92.0f : 716.0f;
    if (lx < x_start || lx >= x_start + 4.0f * 48.0f) return;
    if (ly < 32.0f || ly >= 32.0f + 4.0f * 96.0f) return;

    uint8_t gx = (uint8_t)((lx - x_start) / 48.0f);
    uint8_t gy = (uint8_t)((ly - 32.0f) / 96.0f);
    if (gx >= CF_GRID_COLS || gy >= CF_GRID_ROWS) return;

    if (s_mode == CF_MODE_JOIN_LAN) {
        char cmd[64];
        if (s_sel_bld < 0) snprintf(cmd, sizeof(cmd), "{\"t\":\"s\",\"x\":%u,\"y\":%u}", gx, gy);
        else snprintf(cmd, sizeof(cmd), "{\"t\":\"b\",\"x\":%u,\"y\":%u,\"k\":%d}", gx, gy, (int)s_sel_bld);
        queue_client_cmd(cmd);
    } else {
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (s_sel_bld < 0) cf_game_sell(&s_game, s_my_side, gx, gy);
        else cf_game_build(&s_game, s_my_side, gx, gy, (uint8_t)s_sel_bld);
        xSemaphoreGive(s_mux);
    }
}

static void on_pick_bld(lv_event_t *e) { s_sel_bld = (int8_t)(intptr_t)lv_event_get_user_data(e); }
static void on_pick_sell(lv_event_t *e) { (void)e; s_sel_bld = (s_sel_bld < 0) ? 0 : -1; }

static void on_rescue_click(lv_event_t *e)
{
    (void)e;
    if (s_mode == CF_MODE_JOIN_LAN) {
        queue_client_cmd("{\"t\":\"rs\"}");
    } else {
        ensure_mux();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        cf_game_rescue_strike(&s_game, s_my_side);
        xSemaphoreGive(s_mux);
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
    s_last_tick_ms = tnow;

    cf_game_t snap;
    ensure_mux();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_mode == CF_MODE_VS_AI) {
        cf_game_step(&s_game, dt, true);
    } else if (s_mode == CF_MODE_HOST_LAN) {
        cf_game_step(&s_game, dt, false);
    }
    snap = s_game;
    xSemaphoreGive(s_mux);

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
    render_battlefield(&snap);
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
    cf_game_init(&s_game, s_pick_race, CF_RACE_ORC, s_pick_diff);
    snprintf(s_net_status, sizeof(s_net_status), "Ready — Play VS AI or Host/Join Wi-Fi LAN vs Android!");

    lv_obj_set_layout(parent, LV_LAYOUT_NONE);
    lv_obj_set_style_bg_color(parent, lv_color_hex(CF_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, LV_PART_MAIN);

    /* Allocate PSRAM RGB565 battlefield framebuffer */
    s_fb = heap_caps_calloc(CF_CANVAS_W * CF_CANVAS_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    /* 1. Top Battle HUD (44px) */
    lv_obj_t *top = lv_obj_create(parent);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(top, 0, 0);
    lv_obj_set_size(top, UI_SCREEN_WIDTH, 44);
    lv_obj_set_style_bg_color(top, lv_color_hex(CF_COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_border_width(top, 1, LV_PART_MAIN);
    lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_border_color(top, lv_color_hex(CF_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_radius(top, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(top, 0, LV_PART_MAIN);

    s_bar_hp_l = lv_bar_create(top);
    lv_obj_set_pos(s_bar_hp_l, 10, 8);
    lv_obj_set_size(s_bar_hp_l, 180, 12);
    lv_bar_set_range(s_bar_hp_l, 0, CF_CASTLE_MAX_HP);
    lv_obj_set_style_bg_color(s_bar_hp_l, lv_color_hex(0x1E2534), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_hp_l, lv_color_hex(CF_COL_BLUE), LV_PART_INDICATOR);

    s_lbl_hp_l = lv_label_create(top);
    lv_obj_set_pos(s_lbl_hp_l, 10, 23);
    lv_obj_set_style_text_color(s_lbl_hp_l, lv_color_hex(CF_COL_BLUE), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hp_l, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_mid = lv_label_create(top);
    lv_obj_align(s_lbl_mid, LV_ALIGN_TOP_MID, -60, 6);
    lv_obj_set_style_text_color(s_lbl_mid, lv_color_hex(CF_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_mid, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_gold = lv_label_create(top);
    lv_obj_align(s_lbl_gold, LV_ALIGN_TOP_MID, -60, 23);
    lv_obj_set_style_text_color(s_lbl_gold, lv_color_hex(CF_COL_GOLD), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_gold, &lv_font_montserrat_14, LV_PART_MAIN);

    s_bar_hp_r = lv_bar_create(top);
    lv_obj_set_pos(s_bar_hp_r, 742, 8);
    lv_obj_set_size(s_bar_hp_r, 180, 12);
    lv_bar_set_range(s_bar_hp_r, 0, CF_CASTLE_MAX_HP);
    lv_obj_set_style_bg_color(s_bar_hp_r, lv_color_hex(0x1E2534), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_hp_r, lv_color_hex(CF_COL_RED), LV_PART_INDICATOR);

    s_lbl_hp_r = lv_label_create(top);
    lv_obj_set_pos(s_lbl_hp_r, 742, 23);
    lv_obj_set_style_text_color(s_lbl_hp_r, lv_color_hex(CF_COL_RED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_hp_r, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *bmenu = make_cf_btn(top, "MENU", 80, 32, CF_COL_CARD_ALT, CF_COL_BORDER, CF_COL_TEXT,
                                  &lv_font_montserrat_12, on_menu_click, NULL);
    lv_obj_set_pos(bmenu, 934, 5);

    /* 2. Center Interactive RGB565 Battlefield Canvas (1024 x 404) */
    s_canvas = lv_canvas_create(parent);
    lv_obj_set_pos(s_canvas, 0, 44);
    lv_obj_set_size(s_canvas, CF_CANVAS_W, CF_CANVAS_H);
    if (s_fb) {
        lv_canvas_set_buffer(s_canvas, s_fb, CF_CANVAS_W, CF_CANVAS_H, LV_COLOR_FORMAT_RGB565);
    }
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, on_canvas_click, LV_EVENT_CLICKED, NULL);

    /* 3. Bottom Build HUD (92px: y=448..540) */
    lv_obj_t *bot = lv_obj_create(parent);
    lv_obj_remove_flag(bot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(bot, 0, 448);
    lv_obj_set_size(bot, UI_SCREEN_WIDTH, 92);
    lv_obj_set_style_bg_color(bot, lv_color_hex(CF_COL_CARD), LV_PART_MAIN);
    lv_obj_set_style_border_width(bot, 1, LV_PART_MAIN);
    lv_obj_set_style_border_side(bot, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
    lv_obj_set_style_border_color(bot, lv_color_hex(CF_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_radius(bot, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bot, 0, LV_PART_MAIN);

    for (int i = 0; i < CF_BLD_COUNT; i++) {
        s_btn_bld[i] = make_cf_btn(bot, "BLD", 148, 76, CF_COL_CARD_ALT, CF_COL_BORDER, CF_COL_TEXT,
                                   &lv_font_montserrat_12, on_pick_bld, (void *)(intptr_t)i);
        lv_obj_set_pos(s_btn_bld[i], 8 + i * 154, 8);
        s_lbl_bld[i] = lv_obj_get_child(s_btn_bld[i], 0);
    }

    s_btn_sell = make_cf_btn(bot, "SELL\n70%", 88, 76, CF_COL_CARD_ALT, CF_COL_BORDER, CF_COL_TEXT,
                             &lv_font_montserrat_12, on_pick_sell, NULL);
    lv_obj_set_pos(s_btn_sell, 780, 8);

    s_btn_rescue = make_cf_btn(bot, LV_SYMBOL_CHARGE " RESCUE\nREADY!", 142, 76, CF_COL_GOLD, CF_COL_GOLD, CF_COL_BG,
                               &lv_font_montserrat_12, on_rescue_click, NULL);
    lv_obj_set_pos(s_btn_rescue, 874, 8);

    /* 4. Lobby / Victory Overlay Card */
    s_overlay = lv_obj_create(parent);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_overlay, 760, 344);
    lv_obj_set_pos(s_overlay, (UI_SCREEN_WIDTH - 760) / 2, 74);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x121722), LV_PART_MAIN);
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

    /* Race picker */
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

    /* AI Difficulty */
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

    /* Main Mode Buttons */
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

    /* Start LAN discovery / multiplayer background task */
    s_net_run = true;
    xTaskCreate(cf_net_task_fn, "cf_net", 6144, NULL, 4, &s_net_task);

    s_last_tick_ms = now_ms();
    s_timer = lv_timer_create(cf_timer_cb, 33, NULL); /* 30 FPS */
    ESP_LOGI(TAG, "Castle Fight ready (PSRAM canvas %dx%d, LAN TCP:%d UDP:%d)",
             CF_CANVAS_W, CF_CANVAS_H, CF_LAN_TCP_PORT, CF_LAN_UDP_PORT);
}

static void castle_fight_close(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_net_run = false;
    for (int i = 0; i < 30 && s_net_task != NULL; i++) vTaskDelay(pdMS_TO_TICKS(20));

    s_canvas = s_overlay = s_ov_title = s_ov_sub = NULL;
    s_bar_hp_l = s_bar_hp_r = s_lbl_hp_l = s_lbl_hp_r = s_lbl_mid = s_lbl_gold = NULL;
    s_btn_sell = s_btn_rescue = s_btn_join_host = s_lbl_lan_info = NULL;
    memset(s_btn_bld, 0, sizeof(s_btn_bld));
    memset(s_lbl_bld, 0, sizeof(s_lbl_bld));
    memset(s_btn_races, 0, sizeof(s_btn_races));
    memset(s_btn_diffs, 0, sizeof(s_btn_diffs));

    if (s_fb) {
        free(s_fb);
        s_fb = NULL;
    }
}

static const app_desc_t s_desc = {
    .id = APP_ID_CASTLE_FIGHT,
    .title = "Castle Fight",
    .subtitle = "WC3 tug-of-war arena + live LAN vs Android",
    .badge_text = "LAN 2P",
    .icon_symbol = LV_SYMBOL_PLAY,
    .accent_hex = UI_ACCENT_CASTLE,
    .on_open = castle_fight_open,
    .on_close = castle_fight_close,
};

const app_desc_t *app_castle_fight_desc(void)
{
    return &s_desc;
}
