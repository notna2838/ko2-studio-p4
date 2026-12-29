#include "app_registry.h"
#include "ui_theme.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"
#include "core/wifi_manager.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "driver/jpeg_decode.h"
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "app_ai_art";

#define ART_LOW_W       256
#define ART_LOW_H       135
#define ART_LOW_BYTES   (ART_LOW_W * ART_LOW_H * 2)   /* 69,120 B (128B aligned) */
#define ART_OUT_W       1024
#define ART_OUT_H       540
#define ART_OUT_BYTES   (ART_OUT_W * ART_OUT_H * 2)   /* 1,105,920 B (128B aligned) */
#define ART_PARTICLES   180
#define ART_CLOUD_MAX   (512 * 1024)
#define ART_JPG_OUT_MAX (640 * 384 * 2)

typedef enum {
    ART_ENG_FLOW = 0,
    ART_ENG_KALEIDO,
    ART_ENG_FLUID,
    ART_ENG_JULIA,
    ART_ENG_GLITCH,
    ART_ENG_COUNT
} art_engine_t;

typedef enum {
    ART_PAL_VICE = 0,
    ART_PAL_BERLIN,
    ART_PAL_ACID,
    ART_PAL_ICE,
    ART_PAL_SOLAR,
    ART_PAL_COUNT
} art_palette_t;

typedef struct {
    float x, y, vx, vy;
    uint8_t col;
} flow_pt_t;

static const char *ENG_NAMES[ART_ENG_COUNT] = { "FLOW", "KALEIDO", "FLUID", "JULIA", "GLITCH" };
static const char *PAL_NAMES[ART_PAL_COUNT] = { "VICE", "BERLIN", "ACID", "ICE", "SOLAR" };

static const char *CHIPS_SUBJ[6]  = { "Vice City Supercar", "Cyberpunk Tokyo", "Neon Palm Beach", "Abstract Techno", "Cosmic Nebula", "Retro Synth Robot" };
static const char *CHIPS_STYLE[6] = { "GTA VI Artwork", "Synthwave", "Oil Painting", "Anime Keyart", "Glitch Vaporwave", "3D Octane Render" };
static const char *CHIPS_MOOD[5]  = { "Sunset Glow", "Neon Rain", "Dark Berlin Club", "Dreamy Surreal", "Electric Storm" };
static const char *CHIPS_COL[5]   = { "Pink and Cyan", "Gold and Violet", "Acid Lime", "Crimson Noir", "Holographic" };

static bool s_styles_ready = false;
static lv_style_t s_st_card;
static lv_style_t s_st_btn;

static ppa_client_handle_t s_ppa = NULL;
static uint16_t *s_fb_low = NULL;
static uint16_t *s_fb_out = NULL;
static uint16_t *s_cloud_rgb = NULL; /* Decoded cloud artwork (1024x540) */
static bool s_has_cloud_img = false;

static bool s_luts_ready = false;
static int8_t s_sin_lut[256];
static uint16_t s_pals[ART_PAL_COUNT][256];
static flow_pt_t s_pts[ART_PARTICLES];

/* State */
static int s_tab = 0; /* 0 = LIVE GEN, 1 = AI CLOUD */
static bool s_fullscreen = false;
static art_engine_t s_eng = ART_ENG_FLOW;
static art_palette_t s_pal = ART_PAL_VICE;
static float s_chaos = 0.45f;
static float s_sym = 0.55f;
static float s_speed = 0.50f;
static float s_hue = 0.0f;
static bool s_midi_react = true;
static bool s_remix_fx = true;
static int s_chip_idx[4] = { 0, 0, 0, 0 };
static int s_backend = 0; /* 0 = Pollinations (free), 1 = Gemini (API key) */
static int s_auto_sec = 0; /* 0, 15, 30, 60 */
static uint32_t s_last_auto_ms = 0;
static float s_time = 0.0f;

/* Touch & MIDI reactivity */
static volatile float s_touch_x = -1.0f;
static volatile float s_touch_y = -1.0f;
static volatile float s_midi_pulse = 0.0f;
static volatile float s_midi_hit_hue = 0.0f;
static int s_midi_slot = -1;

/* Cloud async worker state */
static SemaphoreHandle_t s_cloud_mux = NULL;
static volatile bool s_cloud_busy = false;
static volatile bool s_cloud_new_img = false;
static char s_cloud_status[96] = "Ready — pick chips & tap GENERATE!";
static uint8_t *s_pending_jpg = NULL;
static size_t s_pending_jpg_len = 0;

/* LVGL UI handles */
static lv_image_dsc_t s_img_dsc;
static lv_obj_t *s_img_view = NULL;
static lv_obj_t *s_sidebar = NULL;
static lv_obj_t *s_tab_host = NULL;
static lv_obj_t *s_btn_tabs[2];
static lv_obj_t *s_btn_engs[ART_ENG_COUNT];
static lv_obj_t *s_btn_pals[ART_PAL_COUNT];
static lv_obj_t *s_btn_midi = NULL;
static lv_obj_t *s_lbl_status = NULL;
static lv_obj_t *s_btn_chips[4];
static lv_obj_t *s_btn_backend = NULL;
static lv_obj_t *s_btn_auto = NULL;
static lv_obj_t *s_btn_remix = NULL;
static lv_timer_t *s_timer = NULL;

static void rebuild_sidebar_tab(void);

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

static uint16_t hsv565(float h, float s, float v)
{
    h = fmodf(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    float c = v * s;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    float r = 0, g = 0, b = 0;
    if (h < 60) { r = c; g = x; }
    else if (h < 120) { r = x; g = c; }
    else if (h < 180) { g = c; b = x; }
    else if (h < 240) { g = x; b = c; }
    else if (h < 300) { r = x; b = c; }
    else { r = c; b = x; }
    return rgb565((uint8_t)((r + m) * 255.0f), (uint8_t)((g + m) * 255.0f), (uint8_t)((b + m) * 255.0f));
}

static void init_luts(void)
{
    if (s_luts_ready) return;
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 255.0f;
        float rad = t * 6.2831853f;
        s_sin_lut[i] = (int8_t)(sinf(rad) * 127.0f);
        float w = 0.5f + 0.5f * sinf(rad);

        /* 0: VICE (deep violet -> hot pink -> cyan -> sunset gold) */
        s_pals[ART_PAL_VICE][i]   = hsv565(290.0f + t * 220.0f, 0.94f, 0.14f + 0.86f * w);
        /* 1: BERLIN (dark steel -> crimson -> KO2 orange -> white) */
        s_pals[ART_PAL_BERLIN][i] = hsv565(355.0f + t * 48.0f,  0.90f, 0.08f + 0.92f * powf(w, 1.4f));
        /* 2: ACID (emerald -> acid lime -> electric yellow) */
        s_pals[ART_PAL_ACID][i]   = hsv565(80.0f + t * 140.0f,  0.95f, 0.12f + 0.88f * w);
        /* 3: ICE (midnight blue -> cyan -> glacier white) */
        s_pals[ART_PAL_ICE][i]    = hsv565(180.0f + t * 65.0f,  0.82f, 0.14f + 0.86f * w);
        /* 4: SOLAR (indigo -> orange -> bright gold) */
        s_pals[ART_PAL_SOLAR][i]  = hsv565(15.0f + t * 80.0f,   0.96f, 0.10f + 0.90f * w);
    }
    for (int i = 0; i < ART_PARTICLES; i++) {
        s_pts[i].x = (float)(i % ART_LOW_W);
        s_pts[i].y = (float)((i * 37) % ART_LOW_H);
        s_pts[i].vx = 0.0f;
        s_pts[i].vy = 0.0f;
        s_pts[i].col = (uint8_t)((i * 5) & 0xFF);
    }
    s_luts_ready = true;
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
    lv_style_set_pad_all(&s_st_card, 8);

    lv_style_init(&s_st_btn);
    lv_style_set_bg_color(&s_st_btn, lv_color_hex(UI_COL_SURFACE_ALT));
    lv_style_set_bg_opa(&s_st_btn, LV_OPA_COVER);
    lv_style_set_border_color(&s_st_btn, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_st_btn, 1);
    lv_style_set_radius(&s_st_btn, 7);
    lv_style_set_pad_all(&s_st_btn, 2);
    lv_style_set_shadow_width(&s_st_btn, 0);
    s_styles_ready = true;
}

static lv_obj_t *make_abtn(lv_obj_t *p, const char *txt, int w, int h, uint32_t bg, uint32_t bdr, uint32_t tc,
                           lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_button_create(p);
    lv_obj_add_style(b, &s_st_btn, LV_PART_MAIN);
    lv_obj_set_size(b, w, h);
    if (bg != UI_COL_SURFACE_ALT) lv_obj_set_style_bg_color(b, lv_color_hex(bg), LV_PART_MAIN);
    if (bdr != UI_COL_BORDER) lv_obj_set_style_border_color(b, lv_color_hex(bdr), LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(tc), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(l);
    return b;
}

/* -------------------- Hardware PPA Upscale -------------------- */

static void ppa_scale_to_fb(const uint16_t *src, uint32_t pw, uint32_t ph, uint32_t bw, uint32_t bh,
                            uint16_t *dst, bool mx, bool my)
{
    if (!src || !dst || bw == 0 || bh == 0) return;
    if (s_ppa) {
        float sx = floorf(((float)ART_OUT_W * 16.0f) / (float)bw) / 16.0f;
        float sy = floorf(((float)ART_OUT_H * 16.0f) / (float)bh) / 16.0f;
        if (sx < 0.125f) sx = 0.125f;
        if (sy < 0.125f) sy = 0.125f;
        uint32_t ow = (uint32_t)((float)bw * sx);
        uint32_t oh = (uint32_t)((float)bh * sy);
        if (ow > ART_OUT_W) ow = ART_OUT_W;
        if (oh > ART_OUT_H) oh = ART_OUT_H;

        ppa_srm_oper_config_t srm = {
            .in = { .buffer = src, .pic_w = pw, .pic_h = ph, .block_w = bw, .block_h = bh, .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
            .out = { .buffer = dst, .buffer_size = ART_OUT_BYTES, .pic_w = ART_OUT_W, .pic_h = ART_OUT_H,
                     .block_offset_x = (ART_OUT_W - ow) / 2U, .block_offset_y = (ART_OUT_H - oh) / 2U,
                     .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
            .scale_x = sx, .scale_y = sy,
            .mirror_x = mx, .mirror_y = my,
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        if (ppa_do_scale_rotate_mirror(s_ppa, &srm) == ESP_OK) return;
    }
    if (bw == ART_LOW_W && bh == ART_LOW_H) {
        for (int y = 0; y < ART_LOW_H; y++) {
            const uint16_t *sr = &src[y * pw];
            uint32_t *d0 = (uint32_t *)&dst[(y * 4) * ART_OUT_W];
            for (int x = 0; x < ART_LOW_W; x++) {
                uint32_t p = sr[x];
                uint32_t pair = (p << 16) | p;
                d0[x * 2] = pair;
                d0[x * 2 + 1] = pair;
            }
            const uint8_t *r0 = (const uint8_t *)d0;
            memcpy(&dst[(y * 4 + 1) * ART_OUT_W], r0, ART_OUT_W * 2);
            memcpy(&dst[(y * 4 + 2) * ART_OUT_W], r0, ART_OUT_W * 2);
            memcpy(&dst[(y * 4 + 3) * ART_OUT_W], r0, ART_OUT_W * 2);
        }
    }
}

/* -------------------- 5 Real-Time Generative Art Engines (Internal SRAM) -------------------- */

static void render_flow(void)
{
    /* Fast bitshift decay fade on existing trails */
    const int n = ART_LOW_W * ART_LOW_H;
    for (int i = 0; i < n; i++) {
        uint16_t c = s_fb_low[i];
        /* Halve RGB565 channels softly (75% retention = ((c>>1)&0x7BEF) + ((c>>2)&0x39E7)) */
        s_fb_low[i] = (uint16_t)(((c >> 1) & 0x7BEFU) + ((c >> 2) & 0x39E7U));
    }

    const uint16_t *pal = s_pals[s_pal];
    uint8_t hoff = (uint8_t)((int)(s_hue * 255.0f + s_midi_hit_hue) & 0xFF);
    float spd = 0.8f + s_speed * 2.8f + (s_midi_react ? s_midi_pulse * 1.8f : 0.0f);
    float freq = 0.03f + s_chaos * 0.08f;
    float curl = 2.0f + s_sym * 4.5f;

    for (int i = 0; i < ART_PARTICLES; i++) {
        flow_pt_t *p = &s_pts[i];
        uint8_t ax = (uint8_t)((int)(p->x * freq * 40.0f + s_time * 18.0f) & 0xFF);
        uint8_t ay = (uint8_t)((int)(p->y * freq * 40.0f - s_time * 14.0f) & 0xFF);
        float ang = ((float)(s_sin_lut[ax] + s_sin_lut[ay]) / 127.0f) * curl;
        p->vx = p->vx * 0.65f + cosf(ang) * spd;
        p->vy = p->vy * 0.65f + sinf(ang) * spd;

        /* Touch vortex attraction */
        if (s_touch_x >= 0.0f) {
            float dx = s_touch_x - p->x;
            float dy = s_touch_y - p->y;
            float d2 = dx * dx + dy * dy + 25.0f;
            p->vx += (dx * 35.0f - dy * 28.0f) / d2;
            p->vy += (dy * 35.0f + dx * 28.0f) / d2;
        }

        p->x += p->vx;
        p->y += p->vy;
        if (p->x < 1) p->x += ART_LOW_W - 2;
        if (p->x >= ART_LOW_W - 1) p->x -= ART_LOW_W - 2;
        if (p->y < 1) p->y += ART_LOW_H - 2;
        if (p->y >= ART_LOW_H - 1) p->y -= ART_LOW_H - 2;

        int ix = (int)p->x, iy = (int)p->y;
        uint16_t col = pal[(uint8_t)(p->col + hoff + (uint8_t)(s_time * 24.0f))];
        s_fb_low[iy * ART_LOW_W + ix] = col;
        s_fb_low[iy * ART_LOW_W + ix + 1] = col;
        s_fb_low[(iy + 1) * ART_LOW_W + ix] = col;
    }
}

static void render_kaleido(void)
{
    const uint16_t *pal = s_pals[s_pal];
    uint8_t t1 = (uint8_t)((int)(s_time * (28.0f + s_speed * 68.0f)) & 0xFF);
    uint8_t hoff = (uint8_t)((int)(s_hue * 255.0f + s_midi_hit_hue) & 0xFF);
    int folds = 2 + (int)(s_sym * 6.0f);
    int chaos_k = 1 + (int)(s_chaos * 5.0f);
    int pulse_k = s_midi_react ? (int)(s_midi_pulse * 32.0f) : 0;

    /* Compute top-left quadrant & 4-way mirror for instant crisp mandala symmetry! */
    const int hw = ART_LOW_W / 2;
    const int hh = ART_LOW_H / 2;
    for (int y = 0; y <= hh; y++) {
        int dy = hh - y;
        uint16_t *r_top = &s_fb_low[y * ART_LOW_W];
        uint16_t *r_bot = &s_fb_low[(ART_LOW_H - 1 - y) * ART_LOW_W];
        for (int x = 0; x <= hw; x++) {
            int dx = hw - x;
            int r = (dx * dx + dy * dy) >> 4;
            int v = s_sin_lut[(uint8_t)(r + t1 + pulse_k)] +
                    s_sin_lut[(uint8_t)((dx * folds - dy * chaos_k) + t1)] +
                    s_sin_lut[(uint8_t)((dx + dy) * chaos_k - t1)];
            uint16_t c = pal[(uint8_t)((v >> 1) + hoff)];
            r_top[x] = c;
            r_top[ART_LOW_W - 1 - x] = c;
            r_bot[x] = c;
            r_bot[ART_LOW_W - 1 - x] = c;
        }
    }
}

static void render_fluid(void)
{
    const uint16_t *pal = s_pals[s_pal];
    uint8_t t1 = (uint8_t)((int)(s_time * (26.0f + s_speed * 70.0f)) & 0xFF);
    uint8_t t2 = (uint8_t)((int)(s_time * (19.0f + s_chaos * 60.0f)) & 0xFF);
    uint8_t hoff = (uint8_t)((int)(s_hue * 255.0f + s_midi_hit_hue) & 0xFF);
    int scale = 2 + (int)(s_sym * 4.0f);
    int tx = (s_touch_x >= 0.0f) ? (int)s_touch_x : (ART_LOW_W / 2);
    int ty = (s_touch_y >= 0.0f) ? (int)s_touch_y : (ART_LOW_H / 2);
    int mp = s_midi_react ? (int)(s_midi_pulse * 40.0f) : 0;

    for (int y = 0; y < ART_LOW_H; y++) {
        int dy = y - ty;
        uint16_t *row = &s_fb_low[y * ART_LOW_W];
        int wy = s_sin_lut[(uint8_t)(y * scale + t1)];
        for (int x = 0; x < ART_LOW_W; x++) {
            int dx = x - tx;
            int dist = (dx * dx + dy * dy) >> 5;
            int v = wy + s_sin_lut[(uint8_t)(x * scale - t2)] +
                    s_sin_lut[(uint8_t)(dist - (t1 << 1) + mp)];
            row[x] = pal[(uint8_t)((v >> 1) + hoff)];
        }
    }
}

static void render_julia(void)
{
    /* Ultra-fast fixed-point (Q12 = 4096) Julia fractal at 2x2 macroblocks -> ~1.5 ms! */
    const uint16_t *pal = s_pals[s_pal];
    uint8_t hoff = (uint8_t)((int)(s_hue * 255.0f + s_midi_hit_hue) & 0xFF);
    float ang = s_time * (0.4f + s_speed * 1.1f);
    float rad = 0.62f + s_chaos * 0.24f + (s_midi_react ? s_midi_pulse * 0.12f : 0.0f);
    int cr = (int)(cosf(ang) * rad * 4096.0f);
    int ci = (int)(sinf(ang * 1.3f) * rad * 4096.0f);
    int zoom = (int)((1.6f - s_sym * 0.9f) * 4096.0f);
    int step_x = (zoom * 2) / ART_LOW_W;
    int step_y = (zoom * 2) / ART_LOW_H;

    for (int y = 0; y < ART_LOW_H - 1; y += 2) {
        int zi0 = (y - ART_LOW_H / 2) * step_y;
        uint16_t *r0 = &s_fb_low[y * ART_LOW_W];
        uint16_t *r1 = &s_fb_low[(y + 1) * ART_LOW_W];
        for (int x = 0; x < ART_LOW_W - 1; x += 2) {
            int zr = (x - ART_LOW_W / 2) * step_x;
            int zi = zi0;
            int it = 0;
            for (; it < 16; it++) {
                int zr2 = (zr * zr) >> 12;
                int zi2 = (zi * zi) >> 12;
                if (zr2 + zi2 > 16384) break;
                zi = ((zr * zi) >> 11) + ci;
                zr = zr2 - zi2 + cr;
            }
            uint16_t col = (it == 16) ? rgb565(6, 6, 14) : pal[(uint8_t)(it * 15 + hoff)];
            r0[x] = col; r0[x + 1] = col;
            r1[x] = col; r1[x + 1] = col;
        }
    }
}

static void render_glitch(void)
{
    const uint16_t *pal = s_pals[s_pal];
    uint8_t hoff = (uint8_t)((int)(s_hue * 255.0f + s_midi_hit_hue) & 0xFF);
    int blk = 6 + (int)((1.0f - s_sym) * 18.0f);
    uint32_t frame_seed = (uint32_t)(s_time * (6.0f + s_speed * 20.0f));
    int tear = (int)((s_chaos + (s_midi_react ? s_midi_pulse : 0.0f)) * 28.0f);

    for (int y = 0; y < ART_LOW_H; y++) {
        int gy = y / blk;
        int shift = ((s_sin_lut[(uint8_t)(gy * 29 + frame_seed * 7)] * tear) >> 7);
        uint16_t *row = &s_fb_low[y * ART_LOW_W];
        bool scan = ((y % 4) == 0);
        for (int x = 0; x < ART_LOW_W; x++) {
            int gx = ((x + shift + ART_LOW_W) % ART_LOW_W) / blk;
            uint32_t h = (uint32_t)(gx * 374761393U ^ gy * 668265263U ^ frame_seed * 1274126177U);
            uint16_t c = ((h & 7) < 2) ? rgb565(12, 14, 22) : pal[(uint8_t)((h >> 8) + hoff)];
            row[x] = scan ? (uint16_t)((c >> 1) & 0x7BEFU) : c;
        }
    }
}

/* -------------------- Hardware JPEG Snapshot -> /Pictures/AI_Art/ -------------------- */

static void save_snapshot_jpg(void)
{
    if (!sd_storage_is_mounted() || !s_fb_out) {
        if (s_lbl_status) lv_label_set_text(s_lbl_status, "SD not mounted");
        return;
    }

    char dir[SD_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/AI_Art", sd_storage_pictures_dir());
    sd_storage_mkdir_p(dir);

    char path[SD_PATH_MAX] = { 0 };
    for (int i = 1; i < 1000; i++) {
        snprintf(path, sizeof(path), "%s/Art_%03d.jpg", dir, i);
        struct stat st;
        if (stat(path, &st) != 0) break;
    }

    jpeg_encode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 200 };
    jpeg_encoder_handle_t enc = NULL;
    if (jpeg_new_encoder_engine(&ecfg, &enc) != ESP_OK) {
        if (s_lbl_status) lv_label_set_text(s_lbl_status, "HW JPEG encoder busy");
        return;
    }

    jpeg_encode_memory_alloc_cfg_t mcfg = { .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER };
    size_t out_cap = 0;
    uint8_t *jbuf = (uint8_t *)jpeg_alloc_encoder_mem(256 * 1024, &mcfg, &out_cap);
    bool ok = false;
    uint32_t jlen = 0;
    if (jbuf) {
        jpeg_encode_cfg_t cfg = {
            .width = ART_OUT_W,
            .height = ART_OUT_H,
            .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
            .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
            .image_quality = 82,
        };
        if (jpeg_encoder_process(enc, &cfg, (uint8_t *)s_fb_out, ART_OUT_BYTES, jbuf, out_cap, &jlen) == ESP_OK && jlen > 64) {
            FILE *f = fopen(path, "wb");
            if (f) {
                ok = (fwrite(jbuf, 1, jlen, f) == jlen);
                fclose(f);
            }
        }
        free(jbuf);
    }
    jpeg_del_encoder_engine(enc);

    if (s_lbl_status) {
        char m[96];
        const char *fn = strrchr(path, '/');
        snprintf(m, sizeof(m), ok ? "Saved %s (%u KB)!" : "JPG save failed", fn ? fn + 1 : path, (unsigned)(jlen / 1024U));
        lv_label_set_text(s_lbl_status, m);
    }
}

/* -------------------- Wi-Fi Cloud AI Image Generator (Pollinations + Gemini) -------------------- */

static void set_cloud_msg(const char *msg)
{
    if (s_cloud_mux && xSemaphoreTake(s_cloud_mux, pdMS_TO_TICKS(40)) == pdTRUE) {
        snprintf(s_cloud_status, sizeof(s_cloud_status), "%s", msg);
        xSemaphoreGive(s_cloud_mux);
    }
}

static void url_encode_prompt(const char *in, char *out, size_t cap)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 4 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') out[j++] = (char)c;
        else { out[j++] = '%'; out[j++] = HEX[c >> 4]; out[j++] = HEX[c & 0x0F]; }
    }
    out[j] = '\0';
}

static size_t b64_decode(const char *src, size_t len, uint8_t *dst, size_t dst_cap)
{
    static const int8_t T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    uint32_t acc = 0;
    int bits = 0;
    size_t out = 0;
    for (size_t i = 0; i < len && out < dst_cap; i++) {
        int8_t v = T[(unsigned char)src[i]];
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            dst[out++] = (uint8_t)((acc >> bits) & 0xFFU);
        }
    }
    return out;
}

static bool load_gemini_key(char *out, size_t cap)
{
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open("ko2_ai", NVS_READONLY, &h) == ESP_OK) {
        size_t l = cap;
        esp_err_t e = nvs_get_str(h, "gemini_key", out, &l);
        nvs_close(h);
        return (e == ESP_OK && out[0] != '\0');
    }
    return false;
}

static void cloud_gen_task(void *arg)
{
    (void)arg;
    char prompt[220];
    snprintf(prompt, sizeof(prompt), "%s, %s style, %s mood, %s neon color palette, ultra detailed widescreen art",
             CHIPS_SUBJ[s_chip_idx[0] % 6], CHIPS_STYLE[s_chip_idx[1] % 6],
             CHIPS_MOOD[s_chip_idx[2] % 5], CHIPS_COL[s_chip_idx[3] % 5]);

    uint8_t *jpg_data = NULL;
    size_t jpg_len = 0;
    char api_key[96] = { 0 };
    bool use_gemini = (s_backend == 1 && load_gemini_key(api_key, sizeof(api_key)));

    if (use_gemini) {
        set_cloud_msg("Calling Gemini Image API...");
        char url[220];
        snprintf(url, sizeof(url),
                 "https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-flash-image:generateContent?key=%s",
                 api_key);
        char body[340];
        snprintf(body, sizeof(body),
                 "{\"contents\":[{\"parts\":[{\"text\":\"Generate a vivid 16:9 image: %s\"}]}],"
                 "\"generationConfig\":{\"responseModalities\":[\"IMAGE\"]}}",
                 prompt);

        esp_http_client_config_t hcfg = {
            .url = url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = 25000,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 4096,
        };
        esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
        if (cli) {
            esp_http_client_set_header(cli, "Content-Type", "application/json");
            if (esp_http_client_open(cli, (int)strlen(body)) == ESP_OK) {
                esp_http_client_write(cli, body, (int)strlen(body));
                esp_http_client_fetch_headers(cli);
                int code = esp_http_client_get_status_code(cli);
                if (code == 200) {
                    char *resp = (char *)heap_caps_malloc(768 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (resp) {
                        size_t tot = 0;
                        int r;
                        while (tot < 768 * 1024 - 1 && (r = esp_http_client_read(cli, resp + tot, 4096)) > 0) tot += (size_t)r;
                        resp[tot] = '\0';
                        /* Locate base64 "data":"..." */
                        const char *dp = strstr(resp, "\"data\"");
                        if (dp) {
                            dp = strchr(dp + 6, '"');
                            if (dp) {
                                dp++;
                                const char *end = strchr(dp, '"');
                                if (end && end > dp) {
                                    size_t b64len = (size_t)(end - dp);
                                    size_t dec_cap = (b64len * 3) / 4 + 16;
                                    jpg_data = (uint8_t *)heap_caps_malloc(dec_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                                    if (jpg_data) {
                                        jpg_len = b64_decode(dp, b64len, jpg_data, dec_cap);
                                        if (jpg_len < 64) {
                                            free(jpg_data); jpg_data = NULL; jpg_len = 0;
                                        }
                                    }
                                }
                            }
                        }
                        free(resp);
                    }
                }
                esp_http_client_close(cli);
            }
            esp_http_client_cleanup(cli);
        }
    } else {
        set_cloud_msg(s_backend == 1 ? "No Gemini key in Web UI -> using Pollinations..." : "Generating via Pollinations AI...");
        char enc[420];
        url_encode_prompt(prompt, enc, sizeof(enc));
        uint32_t seed = (uint32_t)(esp_timer_get_time() & 0xFFFFFU);
        char url[520];
        snprintf(url, sizeof(url),
                 "https://image.pollinations.ai/prompt/%s?width=512&height=272&nologo=true&seed=%u",
                 enc, (unsigned)seed);

        esp_http_client_config_t hcfg = {
            .url = url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = 25000,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 4096,
        };
        esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
        if (cli) {
            if (esp_http_client_open(cli, 0) == ESP_OK) {
                esp_http_client_fetch_headers(cli);
                int code = esp_http_client_get_status_code(cli);
                if (code == 200) {
                    jpg_data = (uint8_t *)heap_caps_malloc(ART_CLOUD_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (jpg_data) {
                        int r;
                        while (jpg_len < ART_CLOUD_MAX && (r = esp_http_client_read(cli, (char *)jpg_data + jpg_len, 4096)) > 0) {
                            jpg_len += (size_t)r;
                        }
                    }
                }
                esp_http_client_close(cli);
            }
            esp_http_client_cleanup(cli);
        }
    }

    if (jpg_data && jpg_len > 256 && jpg_data[0] == 0xFF && jpg_data[1] == 0xD8) {
        /* Save to /sdcard/Pictures/AI_Art/ */
        if (sd_storage_is_mounted()) {
            char dir[SD_PATH_MAX];
            snprintf(dir, sizeof(dir), "%s/AI_Art", sd_storage_pictures_dir());
            sd_storage_mkdir_p(dir);
            char spath[SD_PATH_MAX] = { 0 };
            for (int i = 1; i < 1000; i++) {
                snprintf(spath, sizeof(spath), "%s/AI_%03d.jpg", dir, i);
                struct stat st;
                if (stat(spath, &st) != 0) break;
            }
            FILE *f = fopen(spath, "wb");
            if (f) { fwrite(jpg_data, 1, jpg_len, f); fclose(f); }
        }

        if (s_cloud_mux && xSemaphoreTake(s_cloud_mux, portMAX_DELAY) == pdTRUE) {
            free(s_pending_jpg);
            s_pending_jpg = jpg_data;
            s_pending_jpg_len = jpg_len;
            s_cloud_new_img = true;
            snprintf(s_cloud_status, sizeof(s_cloud_status), "AI Image ready (%u KB) & saved!", (unsigned)(jpg_len / 1024U));
            xSemaphoreGive(s_cloud_mux);
        } else {
            free(jpg_data);
        }
    } else {
        free(jpg_data);
        set_cloud_msg("AI fetch failed (check Wi-Fi internet)");
    }

    s_cloud_busy = false;
    vTaskDelete(NULL);
}

static void decode_pending_cloud_jpg(void)
{
    uint8_t *jpg = NULL;
    size_t jlen = 0;
    if (s_cloud_mux && xSemaphoreTake(s_cloud_mux, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (s_cloud_new_img && s_pending_jpg && s_pending_jpg_len > 64) {
            jpg = s_pending_jpg;
            jlen = s_pending_jpg_len;
            s_pending_jpg = NULL;
            s_pending_jpg_len = 0;
            s_cloud_new_img = false;
        }
        xSemaphoreGive(s_cloud_mux);
    }
    if (!jpg) return;

    jpeg_decode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 120 };
    jpeg_decoder_handle_t dec = NULL;
    if (jpeg_new_decoder_engine(&ecfg, &dec) == ESP_OK) {
        jpeg_decode_memory_alloc_cfg_t tx_c = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
        jpeg_decode_memory_alloc_cfg_t rx_c = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
        size_t in_cap = 0, out_cap = 0;
        uint8_t *jin = (uint8_t *)jpeg_alloc_decoder_mem(jlen + 64, &tx_c, &in_cap);
        uint8_t *jout = (uint8_t *)jpeg_alloc_decoder_mem(ART_JPG_OUT_MAX, &rx_c, &out_cap);
        if (jin && jout) {
            memcpy(jin, jpg, jlen);
            jpeg_decode_picture_info_t info = { 0 };
            if (jpeg_decoder_get_info(jin, (uint32_t)jlen, &info) == ESP_OK) {
                uint32_t aw = (info.width + 15U) & ~15U;
                uint32_t ah = (info.height + 15U) & ~15U;
                if (aw > 0 && ah > 0 && aw * ah * 2U <= out_cap) {
                    jpeg_decode_cfg_t dcfg = {
                        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
                        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
                        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
                    };
                    uint32_t out_sz = 0;
                    if (jpeg_decoder_process(dec, &dcfg, jin, (uint32_t)jlen, jout, (uint32_t)out_cap, &out_sz) == ESP_OK) {
                        if (!s_cloud_rgb) {
                            s_cloud_rgb = (uint16_t *)heap_caps_aligned_alloc(128, ART_OUT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
                        }
                        if (s_cloud_rgb) {
                            ppa_scale_to_fb((const uint16_t *)jout, aw, ah, info.width, info.height, s_cloud_rgb, false, false);
                            memcpy(s_fb_out, s_cloud_rgb, ART_OUT_BYTES);
                            s_has_cloud_img = true;
                        }
                    }
                }
            }
        }
        free(jin);
        free(jout);
        jpeg_del_decoder_engine(dec);
    }
    free(jpg);
}

static void start_cloud_gen(void)
{
    if (s_cloud_busy) return;
    if (!wifi_manager_is_connected()) {
        set_cloud_msg("Connect Wi-Fi 6 first (Setup tile)");
        return;
    }
    s_cloud_busy = true;
    s_last_auto_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    if (xTaskCreate(cloud_gen_task, "ai_cloud", 8192, NULL, 3, NULL) != pdTRUE) {
        s_cloud_busy = false;
        set_cloud_msg("Out of memory starting task");
    }
}

/* -------------------- MIDI & Render Timer -------------------- */

static void art_midi_cb(const usb_midi_event_t *evt, void *ctx)
{
    (void)ctx;
    if (!evt || evt->type != MIDI_EVT_NOTE_ON || evt->data2 == 0) return;
    float v = (float)evt->data2 / 127.0f;
    s_midi_pulse = fminf(1.2f, s_midi_pulse + v * 0.75f);
    s_midi_hit_hue = fmodf(s_midi_hit_hue + 14.0f + (float)(evt->data1 % 12) * 3.0f, 256.0f);
}

static void art_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fb_low || !s_fb_out || !s_img_view) return;

    s_time += 0.025f;
    s_midi_pulse *= 0.86f;

    if (s_cloud_new_img) decode_pending_cloud_jpg();

    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
    if (s_tab == 1 && s_auto_sec > 0 && !s_cloud_busy && (now - s_last_auto_ms) >= (uint32_t)s_auto_sec * 1000U) {
        start_cloud_gen();
    }

    if (s_tab == 1 && s_has_cloud_img && s_cloud_rgb) {
        if (s_remix_fx && s_midi_react && s_midi_pulse > 0.35f) {
            /* Live PPA mirror/zoom pulse over the generated AI image! */
            bool mx = (s_midi_pulse > 0.55f);
            ppa_scale_to_fb(s_cloud_rgb, ART_OUT_W, ART_OUT_H, ART_OUT_W, ART_OUT_H, s_fb_out, mx, false);
        } else {
            memcpy(s_fb_out, s_cloud_rgb, ART_OUT_BYTES);
        }
    } else {
        switch (s_eng) {
        case ART_ENG_KALEIDO: render_kaleido(); break;
        case ART_ENG_FLUID:   render_fluid(); break;
        case ART_ENG_JULIA:   render_julia(); break;
        case ART_ENG_GLITCH:  render_glitch(); break;
        default:              render_flow(); break;
        }
        bool mx = (s_midi_react && s_midi_pulse > 0.72f);
        ppa_scale_to_fb(s_fb_low, ART_LOW_W, ART_LOW_H, ART_LOW_W, ART_LOW_H, s_fb_out, mx, false);
    }

    lv_obj_invalidate(s_img_view);

    if (s_tab == 1 && s_lbl_status && s_cloud_mux && xSemaphoreTake(s_cloud_mux, 0) == pdTRUE) {
        lv_label_set_text(s_lbl_status, s_cloud_status);
        xSemaphoreGive(s_cloud_mux);
    }
}

/* -------------------- UI Callbacks -------------------- */

static void on_canvas_ev(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED || c == LV_EVENT_PRESSING) {
        lv_indev_t *ind = lv_indev_active();
        if (ind) {
            lv_point_t pt;
            lv_indev_get_point(ind, &pt);
            s_touch_x = ((float)pt.x / (float)ART_OUT_W) * (float)ART_LOW_W;
            s_touch_y = ((float)(pt.y - UI_TOPBAR_HEIGHT) / (float)ART_OUT_H) * (float)ART_LOW_H;
        }
    } else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) {
        s_touch_x = -1.0f;
        s_touch_y = -1.0f;
    } else if (c == LV_EVENT_LONG_PRESSED) {
        s_fullscreen = !s_fullscreen;
        if (s_sidebar) {
            if (s_fullscreen) lv_obj_add_flag(s_sidebar, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_remove_flag(s_sidebar, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void on_tab_btn(lv_event_t *e)
{
    s_tab = (int)(intptr_t)lv_event_get_user_data(e);
    rebuild_sidebar_tab();
}
static void on_eng_btn(lv_event_t *e) { s_eng = (art_engine_t)(int)(intptr_t)lv_event_get_user_data(e); rebuild_sidebar_tab(); }
static void on_pal_btn(lv_event_t *e) { s_pal = (art_palette_t)(int)(intptr_t)lv_event_get_user_data(e); rebuild_sidebar_tab(); }
static void on_midi_tog(lv_event_t *e) { (void)e; s_midi_react = !s_midi_react; rebuild_sidebar_tab(); }
static void on_save_btn(lv_event_t *e) { (void)e; save_snapshot_jpg(); }
static void on_fs_btn(lv_event_t *e)
{
    (void)e;
    s_fullscreen = !s_fullscreen;
    if (s_sidebar) lv_obj_add_flag(s_sidebar, LV_OBJ_FLAG_HIDDEN);
}
static void on_sl_chaos(lv_event_t *e) { s_chaos = (float)lv_slider_get_value(lv_event_get_target(e)) / 100.0f; }
static void on_sl_sym(lv_event_t *e)   { s_sym   = (float)lv_slider_get_value(lv_event_get_target(e)) / 100.0f; }
static void on_sl_spd(lv_event_t *e)   { s_speed = (float)lv_slider_get_value(lv_event_get_target(e)) / 100.0f; }
static void on_sl_hue(lv_event_t *e)   { s_hue   = (float)lv_slider_get_value(lv_event_get_target(e)) / 100.0f; }

static void on_chip_btn(lv_event_t *e)
{
    int ci = (int)(intptr_t)lv_event_get_user_data(e);
    int mod = (ci < 2) ? 6 : 5;
    s_chip_idx[ci] = (s_chip_idx[ci] + 1) % mod;
    rebuild_sidebar_tab();
}
static void on_backend_btn(lv_event_t *e) { (void)e; s_backend = s_backend ? 0 : 1; rebuild_sidebar_tab(); }
static void on_auto_btn(lv_event_t *e)
{
    (void)e;
    s_auto_sec = (s_auto_sec == 0) ? 15 : (s_auto_sec == 15) ? 30 : (s_auto_sec == 30) ? 60 : 0;
    s_last_auto_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    rebuild_sidebar_tab();
}
static void on_remix_btn(lv_event_t *e) { (void)e; s_remix_fx = !s_remix_fx; rebuild_sidebar_tab(); }
static void on_gen_now(lv_event_t *e)   { (void)e; start_cloud_gen(); }

static lv_obj_t *add_slider(lv_obj_t *p, const char *name, int y, int val, lv_event_cb_t cb)
{
    lv_obj_t *l = lv_label_create(p);
    lv_label_set_text(l, name);
    lv_obj_set_pos(l, 0, y);
    lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);

    lv_obj_t *sl = lv_slider_create(p);
    lv_obj_set_pos(sl, 4, y + 18);
    lv_obj_set_size(sl, 240, 14);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, val, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(sl, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, lv_color_hex(UI_ACCENT_WAVE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_hex(UI_COL_TEXT), LV_PART_KNOB);
    lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return sl;
}

static void rebuild_sidebar_tab(void)
{
    for (int i = 0; i < 2; i++) {
        if (s_btn_tabs[i]) {
            bool act = (s_tab == i);
            lv_obj_set_style_bg_color(s_btn_tabs[i], lv_color_hex(act ? UI_ACCENT_WAVE : UI_COL_SURFACE_ALT), LV_PART_MAIN);
            lv_obj_set_style_text_color(lv_obj_get_child(s_btn_tabs[i], 0), lv_color_hex(act ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
        }
    }
    if (!s_tab_host) return;
    lv_obj_clean(s_tab_host);
    s_lbl_status = s_btn_midi = s_btn_backend = s_btn_auto = s_btn_remix = NULL;
    memset(s_btn_engs, 0, sizeof(s_btn_engs));
    memset(s_btn_pals, 0, sizeof(s_btn_pals));
    memset(s_btn_chips, 0, sizeof(s_btn_chips));

    if (s_tab == 0) {
        /* OFFLINE LIVE GEN STUDIO */
        lv_obj_t *h1 = lv_label_create(s_tab_host);
        lv_label_set_text(h1, "GENERATIVE ENGINE (HW PPA)");
        lv_obj_set_pos(h1, 0, 0);
        lv_obj_set_style_text_color(h1, lv_color_hex(UI_ACCENT_WAVE), LV_PART_MAIN);
        lv_obj_set_style_text_font(h1, &lv_font_montserrat_12, LV_PART_MAIN);

        for (int i = 0; i < ART_ENG_COUNT; i++) {
            bool act = ((int)s_eng == i);
            s_btn_engs[i] = make_abtn(s_tab_host, ENG_NAMES[i], 80, 30,
                                      act ? UI_ACCENT_WAVE : UI_COL_SURFACE_ALT, UI_ACCENT_WAVE,
                                      act ? UI_COL_BG : UI_COL_TEXT, on_eng_btn, (void *)(intptr_t)i);
            lv_obj_set_pos(s_btn_engs[i], (i % 3) * 84, 18 + (i / 3) * 34);
        }

        lv_obj_t *h2 = lv_label_create(s_tab_host);
        lv_label_set_text(h2, "COLOR PALETTE");
        lv_obj_set_pos(h2, 0, 92);
        lv_obj_set_style_text_color(h2, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
        lv_obj_set_style_text_font(h2, &lv_font_montserrat_12, LV_PART_MAIN);

        for (int i = 0; i < ART_PAL_COUNT; i++) {
            bool act = ((int)s_pal == i);
            s_btn_pals[i] = make_abtn(s_tab_host, PAL_NAMES[i], 80, 28,
                                      act ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY,
                                      act ? UI_COL_BG : UI_COL_TEXT, on_pal_btn, (void *)(intptr_t)i);
            lv_obj_set_pos(s_btn_pals[i], (i % 3) * 84, 110 + (i / 3) * 32);
        }

        add_slider(s_tab_host, "CHAOS / TURBULENCE", 180, (int)(s_chaos * 100.0f), on_sl_chaos);
        add_slider(s_tab_host, "SYMMETRY / ZOOM",    222, (int)(s_sym * 100.0f),   on_sl_sym);
        add_slider(s_tab_host, "FLOW SPEED",         264, (int)(s_speed * 100.0f), on_sl_spd);
        add_slider(s_tab_host, "HUE SHIFT",          306, (int)(s_hue * 100.0f),   on_sl_hue);

        s_btn_midi = make_abtn(s_tab_host, s_midi_react ? "MIDI: ON" : "MIDI: OFF", 122, 34,
                               s_midi_react ? UI_ACCENT_SETUP : UI_COL_SURFACE_ALT, UI_ACCENT_SETUP,
                               s_midi_react ? UI_COL_BG : UI_COL_TEXT, on_midi_tog, NULL);
        lv_obj_set_pos(s_btn_midi, 0, 352);

        lv_obj_t *bsv = make_abtn(s_tab_host, LV_SYMBOL_SAVE " SAVE JPG", 122, 34,
                                  UI_ACCENT_VJ, UI_ACCENT_VJ, UI_COL_TEXT, on_save_btn, NULL);
        lv_obj_set_pos(bsv, 128, 352);

        lv_obj_t *bfs = make_abtn(s_tab_host, "FULLSCREEN (LONG-PRESS EXIT)", 250, 30,
                                  UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT_MUTED, on_fs_btn, NULL);
        lv_obj_set_pos(bfs, 0, 392);

        s_lbl_status = lv_label_create(s_tab_host);
        lv_label_set_text(s_lbl_status, "Drag finger on art to paint swirls!");
        lv_obj_set_pos(s_lbl_status, 0, 428);
        lv_obj_set_width(s_lbl_status, 250);
        lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
        lv_obj_set_style_text_font(s_lbl_status, &lv_font_montserrat_12, LV_PART_MAIN);
    } else {
        /* WI-FI CLOUD AI GENERATOR */
        lv_obj_t *h1 = lv_label_create(s_tab_host);
        lv_label_set_text(h1, "TAP CHIPS TO BUILD AI PROMPT");
        lv_obj_set_pos(h1, 0, 0);
        lv_obj_set_style_text_color(h1, lv_color_hex(UI_ACCENT_WAVE), LV_PART_MAIN);
        lv_obj_set_style_text_font(h1, &lv_font_montserrat_12, LV_PART_MAIN);

        const char *chip_txts[4] = {
            CHIPS_SUBJ[s_chip_idx[0] % 6], CHIPS_STYLE[s_chip_idx[1] % 6],
            CHIPS_MOOD[s_chip_idx[2] % 5], CHIPS_COL[s_chip_idx[3] % 5]
        };
        static const char *PREF[4] = { "SUBJ: ", "STYLE: ", "MOOD: ", "COLOR: " };
        for (int i = 0; i < 4; i++) {
            char b[48];
            snprintf(b, sizeof(b), "%s%s", PREF[i], chip_txts[i]);
            s_btn_chips[i] = make_abtn(s_tab_host, b, 250, 38, UI_COL_SURFACE_ALT, UI_ACCENT_FUZZY, UI_COL_TEXT,
                                       on_chip_btn, (void *)(intptr_t)i);
            lv_obj_set_pos(s_btn_chips[i], 0, 22 + i * 44);
        }

        s_btn_backend = make_abtn(s_tab_host, s_backend == 0 ? "API: POLLINATIONS (FREE)" : "API: GEMINI (WEB KEY)",
                                  250, 34, UI_COL_SURFACE_ALT, UI_ACCENT_PHOTO, UI_ACCENT_PHOTO, on_backend_btn, NULL);
        lv_obj_set_pos(s_btn_backend, 0, 206);

        char ab[24];
        snprintf(ab, sizeof(ab), s_auto_sec ? "AUTO: %ds" : "AUTO: OFF", s_auto_sec);
        s_btn_auto = make_abtn(s_tab_host, ab, 122, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_auto_btn, NULL);
        lv_obj_set_pos(s_btn_auto, 0, 248);

        s_btn_remix = make_abtn(s_tab_host, s_remix_fx ? "REMIX FX: ON" : "REMIX FX: OFF", 122, 34,
                                s_remix_fx ? UI_ACCENT_WAVE : UI_COL_SURFACE_ALT, UI_ACCENT_WAVE,
                                s_remix_fx ? UI_COL_BG : UI_COL_TEXT, on_remix_btn, NULL);
        lv_obj_set_pos(s_btn_remix, 128, 248);

        lv_obj_t *bgen = make_abtn(s_tab_host, LV_SYMBOL_REFRESH " GENERATE AI ART", 250, 48,
                                   UI_ACCENT_VJ, UI_ACCENT_VJ, UI_COL_TEXT, on_gen_now, NULL);
        lv_obj_set_pos(bgen, 0, 294);

        lv_obj_t *bfs = make_abtn(s_tab_host, "FULLSCREEN (LONG-PRESS EXIT)", 250, 30,
                                  UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT_MUTED, on_fs_btn, NULL);
        lv_obj_set_pos(bfs, 0, 352);

        s_lbl_status = lv_label_create(s_tab_host);
        lv_label_set_text(s_lbl_status, s_cloud_status);
        lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(s_lbl_status, 250);
        lv_obj_set_pos(s_lbl_status, 0, 392);
        lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
        lv_obj_set_style_text_font(s_lbl_status, &lv_font_montserrat_12, LV_PART_MAIN);
    }
}

static void ai_art_open(lv_obj_t *parent)
{
    init_styles();
    init_luts();
    if (!s_cloud_mux) s_cloud_mux = xSemaphoreCreateMutex();
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    s_fullscreen = false;
    s_touch_x = s_touch_y = -1.0f;

    s_fb_low = (uint16_t *)heap_caps_aligned_alloc(128, ART_LOW_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (!s_fb_low) s_fb_low = (uint16_t *)heap_caps_aligned_alloc(128, ART_LOW_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    s_fb_out = (uint16_t *)heap_caps_aligned_alloc(128, ART_OUT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (!s_fb_low || !s_fb_out) {
        free(s_fb_low); s_fb_low = NULL;
        free(s_fb_out); s_fb_out = NULL;
        return;
    }
    memset(s_fb_low, 0, ART_LOW_BYTES);
    memset(s_fb_out, 0, ART_OUT_BYTES);

    ppa_client_config_t pcfg = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
    if (ppa_register_client(&pcfg, &s_ppa) != ESP_OK) s_ppa = NULL;

    memset(&s_img_dsc, 0, sizeof(s_img_dsc));
    s_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_img_dsc.header.w = ART_OUT_W;
    s_img_dsc.header.h = ART_OUT_H;
    s_img_dsc.header.stride = ART_OUT_W * 2;
    s_img_dsc.data_size = ART_OUT_BYTES;
    s_img_dsc.data = (const uint8_t *)s_fb_out;

    s_img_view = lv_image_create(parent);
    lv_image_set_src(s_img_view, &s_img_dsc);
    lv_obj_set_pos(s_img_view, 0, 0);
    lv_obj_add_flag(s_img_view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_img_view, on_canvas_ev, LV_EVENT_ALL, NULL);

    /* Opaque Right Sidebar (272px wide -> zero alpha-blend overhead!) */
    s_sidebar = lv_obj_create(parent);
    lv_obj_remove_flag(s_sidebar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(s_sidebar, &s_st_card, LV_PART_MAIN);
    lv_obj_set_pos(s_sidebar, ART_OUT_W - 276, 8);
    lv_obj_set_size(s_sidebar, 268, 524);

    s_btn_tabs[0] = make_abtn(s_sidebar, "LIVE GEN", 122, 34, UI_ACCENT_WAVE, UI_ACCENT_WAVE, UI_COL_BG, on_tab_btn, (void *)(intptr_t)0);
    lv_obj_set_pos(s_btn_tabs[0], 0, 0);
    s_btn_tabs[1] = make_abtn(s_sidebar, "AI CLOUD", 122, 34, UI_COL_SURFACE_ALT, UI_ACCENT_WAVE, UI_COL_TEXT, on_tab_btn, (void *)(intptr_t)1);
    lv_obj_set_pos(s_btn_tabs[1], 128, 0);

    s_tab_host = lv_obj_create(s_sidebar);
    lv_obj_remove_flag(s_tab_host, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_tab_host, 0, 44);
    lv_obj_set_size(s_tab_host, 250, 460);
    lv_obj_set_style_bg_opa(s_tab_host, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_tab_host, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_tab_host, 0, LV_PART_MAIN);

    rebuild_sidebar_tab();
    s_midi_slot = usb_midi_register_rx_callback(art_midi_cb, NULL);
    s_timer = lv_timer_create(art_timer_cb, 20, NULL);
}

static void ai_art_close(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (s_midi_slot >= 0) { usb_midi_unregister_rx_callback(s_midi_slot); s_midi_slot = -1; }
    if (s_ppa) { ppa_unregister_client(s_ppa); s_ppa = NULL; }
    free(s_fb_low); s_fb_low = NULL;
    free(s_fb_out); s_fb_out = NULL;
    free(s_cloud_rgb); s_cloud_rgb = NULL;
    s_has_cloud_img = false;

    s_img_view = s_sidebar = s_tab_host = s_lbl_status = NULL;
    s_btn_midi = s_btn_backend = s_btn_auto = s_btn_remix = NULL;
    s_btn_tabs[0] = s_btn_tabs[1] = NULL;
    memset(s_btn_engs, 0, sizeof(s_btn_engs));
    memset(s_btn_pals, 0, sizeof(s_btn_pals));
    memset(s_btn_chips, 0, sizeof(s_btn_chips));
}

static const app_desc_t s_desc = {
    .id = APP_ID_AI_ART,
    .title = "AI Art Studio",
    .subtitle = "5 HW-PPA generative art engines + Wi-Fi AI Cloud",
    .badge_text = "NEW",
    .icon_symbol = LV_SYMBOL_EYE_OPEN,
    .accent_hex = UI_ACCENT_WAVE,
    .on_open = ai_art_open,
    .on_close = ai_art_close,
};

const app_desc_t *app_ai_art_desc(void)
{
    return &s_desc;
}
