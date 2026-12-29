#include "app_registry.h"
#include "ui_theme.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"
#include "core/pak_parser.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "app_vj_clips";

#define VJ_LOW_W         256
#define VJ_LOW_H         135
#define VJ_LOW_BYTES     (VJ_LOW_W * VJ_LOW_H * 2)   /* 69,120 B (multiple of 128) */

#define VJ_OUT_W         1024
#define VJ_OUT_H         540
#define VJ_OUT_BYTES     (VJ_OUT_W * VJ_OUT_H * 2)   /* 1,105,920 B (multiple of 128) */

#define VJ_MAX_CLIPS     24
#define VJ_JPG_BUF_MAX   (192 * 1024)
#define VJ_OUT_BUF_MAX   (640 * 384 * 2)
#define GTA_MAX_CARS     3

typedef enum {
    VJ_MODE_GTA6 = 0,
    VJ_MODE_TUNNEL,
    VJ_MODE_SYNTHWAVE,
    VJ_MODE_PAD_WALL,
    VJ_MODE_PLASMA,
    VJ_MODE_SD_CLIPS,
    VJ_MODE_COUNT
} vj_mode_t;

typedef struct {
    bool active;
    float z;          /* 0.0 (horizon) -> 1.0 (bottom camera) */
    float speed;
    float lane;       /* -0.55 .. +0.55 */
    float target_lane;
    float boost;      /* nitro burst energy 0..1 */
    uint8_t color_id; /* 0=hot pink, 1=electric cyan, 2=vice gold */
} gta_car_t;

typedef struct {
    volatile uint32_t hit_count;
    volatile uint8_t last_note;
    volatile uint8_t last_vel;
    volatile uint8_t last_cc;
    volatile uint8_t last_cc_val;
    volatile float kick_energy;
    volatile float snare_energy;
    volatile float synth_energy;
    volatile float flash_energy;
    volatile float chopper_energy;
    volatile float police_phase;
    volatile float hue_shift;
    volatile float fx_x;
    volatile float fx_y;
    volatile int pending_clip_idx;
    volatile uint32_t pending_car_vel;
    float pad_energy[12];
    uint8_t pad_group[12];
} vj_midi_state_t;

static vj_midi_state_t s_midi;
static int s_midi_cb_slot = -1;
static vj_mode_t s_mode = VJ_MODE_GTA6;
static bool s_midi_clip_map = true;
static bool s_hud_visible = true;
static volatile uint8_t s_car_note = 48; /* Default: EP-133 Group B Bass pad '.' */
static volatile bool s_learn_car = false;
static gta_car_t s_cars[GTA_MAX_CARS];
static float s_chopper_x = 0.2f;

/* Hardware PPA SRM client + aligned framebuffers */
static ppa_client_handle_t s_ppa_srm = NULL;
static uint16_t *s_fb_low = NULL;
static uint16_t *s_fb_out = NULL;

/* Precomputed LUTs */
static bool s_luts_ready = false;
static int8_t s_sin_lut[256];
static uint16_t s_pal_neon[256];
static uint16_t s_pal_flash[256];
static uint8_t *s_tun_d = NULL;
static uint8_t *s_tun_a = NULL;

/* LVGL objects */
static lv_image_dsc_t s_img_dsc;
static lv_obj_t *s_img_view = NULL;
static lv_obj_t *s_hud_top = NULL;
static lv_obj_t *s_hud_bot = NULL;
static lv_obj_t *s_lbl_info = NULL;
static lv_obj_t *s_lbl_midi = NULL;
static lv_obj_t *s_lbl_clip = NULL;
static lv_obj_t *s_btn_modes[VJ_MODE_COUNT];
static lv_obj_t *s_btn_learn = NULL;
static lv_timer_t *s_anim_timer = NULL;

/* SD MJPEG Clip Player state */
static sd_file_entry_t *s_clips = NULL;
static size_t s_clip_count = 0;
static int s_cur_clip = 0;
static FILE *s_clip_file = NULL;
static jpeg_decoder_handle_t s_jpg_dec = NULL;
static uint8_t *s_jpg_in = NULL;
static size_t s_jpg_in_cap = 0;
static uint8_t *s_jpg_out = NULL;
static size_t s_jpg_out_cap = 0;
static uint8_t *s_file_chunk = NULL;
static size_t s_chunk_len = 0;
static size_t s_chunk_pos = 0;

static float s_time = 0.0f;
static uint32_t s_frame_cnt = 0;
static uint32_t s_fps_last_ms = 0;
static uint32_t s_fps = 0;

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

static uint16_t hsv_to_565(float h, float s, float v)
{
    h = fmodf(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    float c = v * s;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    float r = 0, g = 0, b = 0;
    if (h < 60.0f) { r = c; g = x; }
    else if (h < 120.0f) { r = x; g = c; }
    else if (h < 180.0f) { g = c; b = x; }
    else if (h < 240.0f) { g = x; b = c; }
    else if (h < 300.0f) { r = x; b = c; }
    else { r = c; b = x; }
    return rgb565((uint8_t)((r + m) * 255.0f),
                  (uint8_t)((g + m) * 255.0f),
                  (uint8_t)((b + m) * 255.0f));
}

static void init_luts(void)
{
    if (!s_luts_ready) {
        for (int i = 0; i < 256; i++) {
            float rad = (float)i * (6.2831853f / 256.0f);
            s_sin_lut[i] = (int8_t)(sinf(rad) * 127.0f);
            float h = (float)i * (360.0f / 256.0f);
            float wave = 0.5f + 0.5f * sinf(rad * 2.0f);
            s_pal_neon[i] = hsv_to_565(h, 0.96f, 0.18f + 0.82f * wave);
            s_pal_flash[i] = hsv_to_565(h, 0.65f, 0.55f + 0.45f * wave);
        }
        s_luts_ready = true;
    }

    if (!s_tun_d || !s_tun_a) {
        if (!s_tun_d) s_tun_d = (uint8_t *)heap_caps_malloc(VJ_LOW_W * VJ_LOW_H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_tun_a) s_tun_a = (uint8_t *)heap_caps_malloc(VJ_LOW_W * VJ_LOW_H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_tun_d && s_tun_a) {
            const float cx = (float)VJ_LOW_W * 0.5f;
            const float cy = (float)VJ_LOW_H * 0.5f;
            for (int y = 0; y < VJ_LOW_H; y++) {
                float dy = ((float)y - cy) * 1.45f;
                for (int x = 0; x < VJ_LOW_W; x++) {
                    float dx = (float)x - cx;
                    float dist = sqrtf(dx * dx + dy * dy);
                    if (dist < 2.0f) dist = 2.0f;
                    int idx = y * VJ_LOW_W + x;
                    s_tun_d[idx] = (uint8_t)((int)(2400.0f / dist) & 0xFF);
                    float ang = atan2f(dy, dx);
                    s_tun_a[idx] = (uint8_t)((int)((ang + 3.14159265f) * (256.0f / 6.2831853f)) & 0xFF);
                }
            }
        }
    }
}

static inline void fill_span_u16(uint16_t *dst, int count, uint16_t col)
{
    if (count <= 0) return;
    uint32_t pair = ((uint32_t)col << 16) | col;
    uint32_t *d32 = (uint32_t *)dst;
    int pairs = count >> 1;
    while (pairs--) *d32++ = pair;
    if (count & 1) ((uint16_t *)d32)[0] = col;
}

static inline void draw_rect(int x0, int y0, int w, int h, uint16_t col)
{
    int x1 = x0 + w;
    int y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > VJ_LOW_W) x1 = VJ_LOW_W;
    if (y1 > VJ_LOW_H) y1 = VJ_LOW_H;
    int cw = x1 - x0;
    if (cw <= 0) return;
    for (int y = y0; y < y1; y++) {
        fill_span_u16(&s_fb_low[y * VJ_LOW_W + x0], cw, col);
    }
}

static inline void draw_line(int x0, int y0, int x1, int y1, uint16_t col)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (int step = 0; step < 320; step++) {
        if (x0 >= 0 && x0 < VJ_LOW_W && y0 >= 0 && y0 < VJ_LOW_H) {
            s_fb_low[y0 * VJ_LOW_W + x0] = col;
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* -------------------- Hardware PPA SRM Upscale to 1024x540 -------------------- */

static void ppa_upscale_to_out(const uint16_t *src,
                               uint32_t pic_w, uint32_t pic_h,
                               uint32_t blk_w, uint32_t blk_h,
                               bool mirror_x, bool mirror_y)
{
    if (!src || !s_fb_out || blk_w == 0 || blk_h == 0) return;

    if (s_ppa_srm) {
        float sx = floorf(((float)VJ_OUT_W * 16.0f) / (float)blk_w) / 16.0f;
        float sy = floorf(((float)VJ_OUT_H * 16.0f) / (float)blk_h) / 16.0f;
        if (sx < 0.125f) sx = 0.125f;
        if (sy < 0.125f) sy = 0.125f;

        uint32_t out_w = (uint32_t)((float)blk_w * sx);
        uint32_t out_h = (uint32_t)((float)blk_h * sy);
        if (out_w > VJ_OUT_W) out_w = VJ_OUT_W;
        if (out_h > VJ_OUT_H) out_h = VJ_OUT_H;
        uint32_t off_x = (VJ_OUT_W - out_w) / 2U;
        uint32_t off_y = (VJ_OUT_H - out_h) / 2U;

        ppa_srm_oper_config_t srm = {
            .in = {
                .buffer = src,
                .pic_w = pic_w,
                .pic_h = pic_h,
                .block_w = blk_w,
                .block_h = blk_h,
                .block_offset_x = 0,
                .block_offset_y = 0,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            },
            .out = {
                .buffer = s_fb_out,
                .buffer_size = VJ_OUT_BYTES,
                .pic_w = VJ_OUT_W,
                .pic_h = VJ_OUT_H,
                .block_offset_x = off_x,
                .block_offset_y = off_y,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            },
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
            .scale_x = sx,
            .scale_y = sy,
            .mirror_x = mirror_x,
            .mirror_y = mirror_y,
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm) == ESP_OK) return;
    }

    if (blk_w == VJ_LOW_W && blk_h == VJ_LOW_H) {
        for (int y = 0; y < VJ_LOW_H; y++) {
            const uint16_t *sr = &src[y * pic_w];
            uint32_t *d0 = (uint32_t *)&s_fb_out[(y * 4 + 0) * VJ_OUT_W];
            for (int x = 0; x < VJ_LOW_W; x++) {
                uint32_t p = sr[x];
                uint32_t pair = (p << 16) | p;
                d0[x * 2] = pair;
                d0[x * 2 + 1] = pair;
            }
            const uint8_t *row0 = (const uint8_t *)d0;
            memcpy(&s_fb_out[(y * 4 + 1) * VJ_OUT_W], row0, VJ_OUT_W * 2);
            memcpy(&s_fb_out[(y * 4 + 2) * VJ_OUT_W], row0, VJ_OUT_W * 2);
            memcpy(&s_fb_out[(y * 4 + 3) * VJ_OUT_W], row0, VJ_OUT_W * 2);
        }
    }
}

/* -------------------- MIDI Callback -------------------- */

static void vj_on_midi_event(const usb_midi_event_t *evt, void *ctx)
{
    (void)ctx;
    if (!evt) return;

    if (evt->type == MIDI_EVT_NOTE_ON && evt->data2 > 0) {
        float vel_n = (float)evt->data2 / 127.0f;
        s_midi.hit_count++;
        s_midi.last_note = evt->data1;
        s_midi.last_vel = evt->data2;

        if (s_learn_car) {
            s_car_note = evt->data1;
            s_learn_car = false;
            s_midi.pending_car_vel = evt->data2;
        } else if (evt->data1 == s_car_note) {
            s_midi.pending_car_vel = evt->data2;
        }

        uint8_t grp = 0, pad = 10;
        if (ko2_midi_note_to_pad(evt->data1, &grp, &pad)) {
            s_midi.pad_energy[pad - 1] = 0.55f + 0.45f * vel_n;
            s_midi.pad_group[pad - 1] = grp;
            if (grp == 0 && (pad == 10 || pad == 11)) {
                s_midi.kick_energy = fminf(1.5f, s_midi.kick_energy + vel_n);
                s_midi.flash_energy = fminf(1.0f, s_midi.flash_energy + vel_n * 0.65f);
            } else if (grp == 0 && (pad == 7 || pad == 8)) {
                s_midi.snare_energy = fminf(1.5f, s_midi.snare_energy + vel_n);
                s_midi.flash_energy = fminf(1.0f, s_midi.flash_energy + vel_n * 0.55f);
                s_midi.police_phase += 1.0f;
            } else if (grp == 2) {
                s_midi.synth_energy = fminf(1.5f, s_midi.synth_energy + vel_n);
                s_midi.chopper_energy = fminf(1.4f, s_midi.chopper_energy + vel_n * 0.9f);
                s_midi.hue_shift = fmodf(s_midi.hue_shift + 28.0f + (float)pad * 11.0f, 360.0f);
            } else {
                s_midi.synth_energy = fminf(1.5f, s_midi.synth_energy + vel_n * 0.8f);
                s_midi.hue_shift = fmodf(s_midi.hue_shift + 20.0f, 360.0f);
            }
        } else {
            s_midi.kick_energy = fminf(1.5f, s_midi.kick_energy + vel_n * 0.8f);
            s_midi.hue_shift = fmodf(s_midi.hue_shift + 35.0f, 360.0f);
        }

        if (s_midi_clip_map && s_mode == VJ_MODE_SD_CLIPS && s_clip_count > 0) {
            s_midi.pending_clip_idx = (int)(evt->data1 % s_clip_count);
        }
    } else if (evt->type == MIDI_EVT_CC) {
        s_midi.last_cc = evt->data1;
        s_midi.last_cc_val = evt->data2;
        if (evt->data1 == 12 || evt->data1 == 1) s_midi.fx_x = (float)evt->data2 / 127.0f;
        else if (evt->data1 == 13 || evt->data1 == 7) s_midi.fx_y = (float)evt->data2 / 127.0f;
    }
}

/* -------------------- Hardware JPEG + PPA SD MJPEG Player -------------------- */

static void close_clip_file(void)
{
    if (s_clip_file) { fclose(s_clip_file); s_clip_file = NULL; }
    s_chunk_len = 0;
    s_chunk_pos = 0;
}

static bool open_clip_index(int idx)
{
    close_clip_file();
    if (s_clip_count == 0) return false;
    if (idx < 0) idx = (int)s_clip_count - 1;
    if ((size_t)idx >= s_clip_count) idx = 0;
    s_cur_clip = idx;
    s_clip_file = fopen(s_clips[s_cur_clip].path, "rb");
    return (s_clip_file != NULL);
}

static int next_file_byte(void)
{
    if (!s_clip_file) return -1;
    if (s_chunk_pos >= s_chunk_len) {
        s_chunk_len = fread(s_file_chunk, 1, 16384, s_clip_file);
        s_chunk_pos = 0;
        if (s_chunk_len == 0) return -1;
    }
    return s_file_chunk[s_chunk_pos++];
}

static size_t read_next_jpeg_frame(void)
{
    if (!s_clip_file || !s_jpg_in || !s_file_chunk) return 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        int prev = -1, c;
        bool found_soi = false;
        while ((c = next_file_byte()) >= 0) {
            if (prev == 0xFF && c == 0xD8) { found_soi = true; break; }
            prev = c;
        }
        if (!found_soi) { fseek(s_clip_file, 0, SEEK_SET); s_chunk_len = s_chunk_pos = 0; continue; }

        size_t len = 0;
        s_jpg_in[len++] = 0xFF;
        s_jpg_in[len++] = 0xD8;
        prev = 0;
        while ((c = next_file_byte()) >= 0 && len < s_jpg_in_cap) {
            s_jpg_in[len++] = (uint8_t)c;
            if (prev == 0xFF && c == 0xD9) return len;
            prev = c;
        }
        fseek(s_clip_file, 0, SEEK_SET);
        s_chunk_len = s_chunk_pos = 0;
    }
    return 0;
}

static bool render_sd_mjpeg_frame(void)
{
    if (!s_jpg_dec || s_clip_count == 0) return false;
    if (s_midi.pending_clip_idx >= 0) {
        int idx = s_midi.pending_clip_idx;
        s_midi.pending_clip_idx = -1;
        if (idx != s_cur_clip) open_clip_index(idx);
    }
    if (!s_clip_file && !open_clip_index(s_cur_clip)) return false;

    int skip = (s_midi.fx_x > 0.65f) ? 1 : 0;
    size_t jlen = 0;
    for (int k = 0; k <= skip; k++) jlen = read_next_jpeg_frame();
    if (jlen < 64) return false;

    jpeg_decode_picture_info_t info = { 0 };
    if (jpeg_decoder_get_info(s_jpg_in, (uint32_t)jlen, &info) != ESP_OK) return false;
    uint32_t align_w = (info.width + 15U) & ~15U;
    uint32_t align_h = (info.height + 15U) & ~15U;
    if (align_w == 0 || align_h == 0 || (align_w * align_h * 2U) > s_jpg_out_cap) return false;

    jpeg_decode_cfg_t dcfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t out_sz = 0;
    if (jpeg_decoder_process(s_jpg_dec, &dcfg, s_jpg_in, (uint32_t)jlen,
                             s_jpg_out, (uint32_t)s_jpg_out_cap, &out_sz) != ESP_OK) {
        return false;
    }

    bool mx = (s_midi.snare_energy > 0.45f && s_midi.fx_y > 0.45f);
    bool my = (s_midi.flash_energy > 0.65f && s_midi.fx_y > 0.70f);
    ppa_upscale_to_out((const uint16_t *)s_jpg_out, align_w, align_h, info.width, info.height, mx, my);
    return true;
}

/* ==================== LIVE REAL-TIME GTA 6 VICE CITY MIDI SHADER ==================== */

static void spawn_or_boost_gta_car(uint8_t vel)
{
    static const float LANES[3] = { -0.36f, 0.0f, 0.36f };
    static uint8_t s_lane_seq = 0;

    /* Find an inactive car slot to spawn a new neon supercar */
    int free_slot = -1;
    for (int i = 0; i < GTA_MAX_CARS; i++) {
        if (!s_cars[i].active) { free_slot = i; break; }
    }

    /* Also boost + drift any active cars already cruising on Ocean Drive! */
    for (int i = 0; i < GTA_MAX_CARS; i++) {
        if (s_cars[i].active) {
            s_cars[i].boost = 1.0f;
            s_cars[i].target_lane = LANES[(s_lane_seq + i) % 3];
        }
    }

    if (free_slot >= 0) {
        gta_car_t *c = &s_cars[free_slot];
        c->active = true;
        c->z = 0.06f; /* Launches from neon horizon toward camera with nitro! */
        c->speed = 0.018f + ((float)vel / 127.0f) * 0.016f;
        c->lane = LANES[s_lane_seq % 3];
        c->target_lane = LANES[(s_lane_seq + 1) % 3];
        c->boost = 1.0f;
        c->color_id = (vel > 105) ? 0 : (vel > 70 ? 1 : 2);
        s_lane_seq++;
    }
}

static void draw_gta_palm(int bx, int by, int tx, int ty, int scale_x10, uint16_t rim_col)
{
    uint16_t dark = rgb565(10, 6, 22);
    /* Curved trunk (3 segments) */
    int mx = (bx + tx) / 2 + ((bx < VJ_LOW_W / 2) ? -8 : 8);
    int my = (by + ty) / 2 - 4;
    for (int w = -1; w <= 1; w++) {
        uint16_t c = (w == 1) ? rim_col : dark;
        draw_line(bx + w, by, mx + w, my, c);
        draw_line(mx + w, my, tx + w, ty, c);
    }
    /* 6 drooping tropical fronds */
    static const int8_t FX[6] = { -26, -18, -6, 10, 22, 26 };
    static const int8_t FY[6] = {  -4, -14, -18, -15, -7,  4 };
    for (int i = 0; i < 6; i++) {
        int ex = tx + (FX[i] * scale_x10) / 10;
        int ey = ty + (FY[i] * scale_x10) / 10 + 7;
        int cx = (tx + ex) / 2;
        int cy = (ty + ey) / 2 - 5;
        draw_line(tx, ty - 1, cx, cy - 1, rim_col);
        draw_line(cx, cy - 1, ex, ey - 1, rim_col);
        draw_line(tx, ty, cx, cy, dark);
        draw_line(cx, cy, ex, ey, dark);
    }
}

static void draw_gta_supercar(const gta_car_t *c, int horizon)
{
    /* Perspective depth curve */
    float p = c->z * c->z;
    int cy = horizon + 4 + (int)(p * (float)(VJ_LOW_H - horizon - 10));
    float road_hw = 10.0f + (float)(cy - horizon) * 1.48f;
    int cx = (VJ_LOW_W / 2) + (int)(c->lane * road_hw);

    /* Car width & height scale cleanly with depth */
    int cw = 8 + (int)(p * 48.0f);
    int ch = 4 + (int)(p * 20.0f);
    if (cw < 8) cw = 8;
    if (ch < 4) ch = 4;

    uint16_t neon_col = (c->color_id == 0) ? rgb565(255, 36, 185)
                      : (c->color_id == 1) ? rgb565(0, 240, 255)
                                           : rgb565(255, 200, 60);
    uint16_t body_col = rgb565(18, 12, 34);
    uint16_t roof_col = rgb565(34, 20, 60);
    uint16_t glass_col = rgb565(255, 90, 175);
    uint16_t tail_col = rgb565(255, 28, 60);
    uint16_t flame_col = (c->boost > 0.45f) ? rgb565(0, 245, 255) : rgb565(255, 130, 20);

    int x0 = cx - cw / 2;
    int y0 = cy - ch;

    /* 1. Glowing neon underglow pool beneath the supercar */
    draw_rect(x0 - 2, cy, cw + 4, 2, neon_col);

    /* 2. Wide rear tires */
    int tw = (cw / 5) > 2 ? (cw / 5) : 2;
    draw_rect(x0, cy - 3, tw, 4, rgb565(8, 8, 12));
    draw_rect(x0 + cw - tw, cy - 3, tw, 4, rgb565(8, 8, 12));

    /* 3. Wedge Countach/Testarossa lower chassis + neon bumper trim */
    int lower_h = (ch * 3) / 5;
    if (lower_h < 2) lower_h = 2;
    draw_rect(x0, cy - lower_h - 1, cw, lower_h, body_col);
    draw_rect(x0, cy - lower_h - 1, cw, 1, neon_col);

    /* 4. Sloped cabin & retro rear louvers */
    int cab_w = (cw * 3) / 5;
    int cab_h = ch - lower_h;
    if (cab_h >= 2) {
        draw_rect(cx - cab_w / 2, y0, cab_w, cab_h, roof_col);
        draw_rect(cx - cab_w / 2 + 2, y0 + 1, cab_w - 4, (cab_h > 2) ? cab_h - 2 : 1, glass_col);
    }

    /* 5. Rear wing spoiler */
    if (cw >= 16) {
        draw_rect(x0 - 1, cy - lower_h - 3, cw + 2, 1, neon_col);
    }

    /* 6. Iconic glowing twin ruby taillights */
    int lw = (cw / 4) > 2 ? (cw / 4) : 2;
    int ly = cy - lower_h + 1;
    draw_rect(x0 + 1, ly, lw, 2, tail_col);
    draw_rect(x0 + cw - lw - 1, ly, lw, 2, tail_col);

    /* 7. Nitro exhaust flame jets on hit / boost! */
    if (c->boost > 0.12f) {
        int flen = 2 + (int)(c->boost * (float)ch * 0.75f);
        draw_rect(cx - cw / 5 - 1, cy - 1, 3, flen, flame_col);
        draw_rect(cx + cw / 5 - 1, cy - 1, 3, flen, flame_col);
        draw_rect(cx - cw / 5, cy - 1, 1, flen / 2 + 1, rgb565(255, 255, 255));
        draw_rect(cx + cw / 5, cy - 1, 1, flen / 2 + 1, rgb565(255, 255, 255));
    }
}

static void render_gta6_vice(void)
{
    const int horizon = 76;
    const int cx = VJ_LOW_W / 2;

    /* Consume pending MIDI car trigger */
    if (s_midi.pending_car_vel > 0) {
        uint8_t v = (uint8_t)s_midi.pending_car_vel;
        s_midi.pending_car_vel = 0;
        spawn_or_boost_gta_car(v);
    }

    float tod = s_midi.fx_x; /* 0 = golden sunset, 0.5 = hot vice pink, 1.0 = electric midnight */
    float speed = 1.6f + tod * 3.8f + s_midi.kick_energy * 2.2f;
    bool pd_flash = (s_midi.snare_energy > 0.35f);
    bool pd_red_left = (((int)s_midi.police_phase) & 1) == 0;

    /* 1. Leonida Vice City Twilight Sky Gradient + Police Strobe Split */
    for (int y = 0; y < horizon; y++) {
        float t = (float)y / (float)horizon;
        int r = (int)((16.0f + t * 235.0f) * (1.0f - tod * 0.38f));
        int g = (int)((10.0f + t * t * 145.0f) * (1.0f - tod * 0.55f));
        int b = (int)(62.0f + t * 115.0f + tod * 45.0f);
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        uint16_t base = rgb565((uint8_t)r, (uint8_t)g, (uint8_t)b);

        if (pd_flash && y < horizon - 8) {
            int st_i = (int)(s_midi.snare_energy * 95.0f);
            uint16_t left_c  = rgb565((uint8_t)fminf(255, r + (pd_red_left ? st_i : 0)),
                                      (uint8_t)g,
                                      (uint8_t)fminf(255, b + (pd_red_left ? 0 : st_i)));
            uint16_t right_c = rgb565((uint8_t)fminf(255, r + (pd_red_left ? 0 : st_i)),
                                      (uint8_t)g,
                                      (uint8_t)fminf(255, b + (pd_red_left ? st_i : 0)));
            fill_span_u16(&s_fb_low[y * VJ_LOW_W], cx, left_c);
            fill_span_u16(&s_fb_low[y * VJ_LOW_W + cx], VJ_LOW_W - cx, right_c);
        } else {
            fill_span_u16(&s_fb_low[y * VJ_LOW_W], VJ_LOW_W, base);
        }
    }

    /* 2. Pulsing Segmented Vice Sunset Orb */
    int sun_r = 25 + (int)(s_midi.kick_energy * 11.0f);
    int sun_cy = horizon - 8;
    for (int dy = -sun_r; dy <= 0; dy++) {
        int y = sun_cy + dy;
        if (y < 0 || y >= horizon) continue;
        if ((y % 4) == 3 && y > sun_cy - sun_r / 2) continue;
        int span = (int)sqrtf((float)(sun_r * sun_r - dy * dy));
        int gt = ((dy + sun_r) * 185) / (sun_r > 0 ? sun_r : 1);
        uint16_t scol = rgb565(255, (uint8_t)(235 - gt), (uint8_t)(85 + (gt >> 1)));
        int x0 = cx - span;
        int x1 = cx + span;
        if (x0 < 0) x0 = 0;
        if (x1 >= VJ_LOW_W) x1 = VJ_LOW_W - 1;
        fill_span_u16(&s_fb_low[y * VJ_LOW_W + x0], x1 - x0 + 1, scol);
    }

    /* 3. Police Chopper Silhouette + Sweeping Cyan Searchlight on Synth Hits! */
    if (s_midi.chopper_energy > 0.08f) {
        s_chopper_x = fmodf(s_chopper_x + 0.008f, 1.0f);
        int chx = 24 + (int)(s_chopper_x * (float)(VJ_LOW_W - 48));
        int chy = 16 + (s_sin_lut[(uint8_t)(s_time * 36.0f)] >> 5);
        int beam_tx = cx + (s_sin_lut[(uint8_t)(s_time * 52.0f)] >> 1);
        uint16_t beam_c = rgb565(40, 240, 255);
        draw_line(chx, chy + 3, beam_tx - 10, horizon + 12, beam_c);
        draw_line(chx, chy + 3, beam_tx, horizon + 14, rgb565(180, 255, 255));
        draw_line(chx, chy + 3, beam_tx + 10, horizon + 12, beam_c);
        /* Chopper body & rotor */
        draw_rect(chx - 6, chy, 12, 4, rgb565(12, 10, 24));
        draw_rect(chx - 12, chy - 2, 24, 1, rgb565(220, 230, 255));
        draw_rect(chx + 6, chy + 1, 7, 1, rgb565(12, 10, 24));
        draw_rect(chx - 2, chy + 1, 3, 2, rgb565(255, 50, 120));
    }

    /* 4. Parallax Miami Art Deco Skyline (Bounces on Kick!) */
    static const uint8_t B_H[16] = { 16, 26, 18, 36, 22, 14, 30, 42, 20, 28, 16, 38, 24, 18, 32, 22 };
    int scroll_px = (int)(s_time * (14.0f + tod * 22.0f)) % VJ_LOW_W;
    int kick_bounce = (int)(s_midi.kick_energy * 8.0f);
    for (int i = 0; i < 16; i++) {
        int bx = ((i * 16) - scroll_px + VJ_LOW_W) % VJ_LOW_W;
        int bh = B_H[i] + ((i & 1) ? kick_bounce : (kick_bounce >> 1));
        int by = horizon - bh;
        uint16_t trim = (i % 3 == 0) ? rgb565(0, 240, 255)
                      : (i % 3 == 1) ? rgb565(255, 40, 175)
                                     : rgb565(255, 205, 70);
        draw_rect(bx, by, 14, bh, rgb565(14, 10, 30));
        draw_rect(bx, by, 14, 1, trim);
        for (int wy = by + 4; wy < horizon - 3; wy += 4) {
            if (((wy + i) & 1) == 0) draw_rect(bx + 2, wy, 3, 2, trim);
            if (((wy + i) & 2) == 0) draw_rect(bx + 8, wy, 3, 2, trim);
        }
    }

    /* 5. Lower Half: Ocean Drive Perspective Highway + Biscayne Bay Synthwave Grid */
    float grid_scroll = fmodf(s_time * speed, 1.0f);
    uint16_t bay_bg = rgb565(14, 8, 36);
    uint16_t road_bg = rgb565(18, 14, 30);
    uint16_t curb_c = rgb565(255, 36, 185);
    uint16_t grid_c = rgb565(0, 235, 255);
    uint16_t dash_c = rgb565(255, 210, 80);

    for (int y = horizon; y < VJ_LOW_H; y++) {
        int dy = y - horizon;
        int rhw = 10 + (dy * 15) / 10;
        if (rhw > cx) rhw = cx;
        uint16_t *row = &s_fb_low[y * VJ_LOW_W];

        /* Left & right bay water */
        fill_span_u16(row, cx - rhw, bay_bg);
        fill_span_u16(&row[cx + rhw], VJ_LOW_W - (cx + rhw), bay_bg);
        /* Center asphalt boulevard */
        fill_span_u16(&row[cx - rhw], rhw * 2, road_bg);
        /* Glowing pink neon curbs */
        if (cx - rhw >= 0) row[cx - rhw] = curb_c;
        if (cx - rhw + 1 < VJ_LOW_W) row[cx - rhw + 1] = curb_c;
        if (cx + rhw - 1 >= 0 && cx + rhw - 1 < VJ_LOW_W) row[cx + rhw - 1] = curb_c;
        if (cx + rhw < VJ_LOW_W) row[cx + rhw] = curb_c;
    }

    /* Horizontal scrolling synthwave depth lines + dashed highway center line */
    for (int i = 0; i < 10; i++) {
        float d = ((float)i + grid_scroll) / 10.0f;
        int y = horizon + (int)(d * d * (float)(VJ_LOW_H - horizon));
        if (y >= horizon && y < VJ_LOW_H) {
            int dy = y - horizon;
            int rhw = 10 + (dy * 15) / 10;
            if (rhw > cx) rhw = cx;
            uint16_t *row = &s_fb_low[y * VJ_LOW_W];
            uint16_t lc = (i == 0) ? rgb565(255, 110, 200) : grid_c;
            fill_span_u16(row, cx - rhw, lc);
            fill_span_u16(&row[cx + rhw], VJ_LOW_W - (cx + rhw), lc);
            /* Center gold highway dash + cyan side dashes */
            if (y + 2 < VJ_LOW_H) {
                draw_rect(cx - 1, y, 2, 3, dash_c);
                int l1 = cx - (rhw / 2);
                int l2 = cx + (rhw / 2);
                draw_rect(l1, y, 1, 2, grid_c);
                draw_rect(l2, y, 1, 2, grid_c);
            }
        }
    }

    /* Perspective bay spokes outside highway */
    for (int s = -6; s <= 6; s++) {
        if (s >= -1 && s <= 1) continue;
        draw_line(cx + s * 6, horizon, cx + s * 42, VJ_LOW_H - 1, grid_c);
    }

    /* 6. Update & Draw Active MIDI-Spawned Vice City Supercars (sorted far -> near) */
    for (int i = 0; i < GTA_MAX_CARS; i++) {
        if (!s_cars[i].active) continue;
        s_cars[i].z += s_cars[i].speed * (1.0f + s_cars[i].boost * 1.4f + s_midi.fx_y * 0.8f);
        s_cars[i].lane += (s_cars[i].target_lane - s_cars[i].lane) * 0.14f;
        s_cars[i].boost *= 0.90f;
        if (s_cars[i].z >= 1.05f) {
            s_cars[i].active = false;
        }
    }
    /* Draw far cars first */
    int order[GTA_MAX_CARS] = { 0, 1, 2 };
    for (int a = 0; a < GTA_MAX_CARS - 1; a++) {
        for (int b = a + 1; b < GTA_MAX_CARS; b++) {
            if (s_cars[order[a]].z > s_cars[order[b]].z) {
                int tmp = order[a]; order[a] = order[b]; order[b] = tmp;
            }
        }
    }
    for (int k = 0; k < GTA_MAX_CARS; k++) {
        if (s_cars[order[k]].active) draw_gta_supercar(&s_cars[order[k]], horizon);
    }

    /* 7. Swaying Neon-Rimmed Vice City Palm Trees */
    int sway = (s_sin_lut[(uint8_t)(s_time * 24.0f)] >> 5) + (int)(s_midi.snare_energy * 6.0f);
    draw_gta_palm(14, VJ_LOW_H - 1, 42 + sway, 30, 10, rgb565(255, 50, 185));
    draw_gta_palm(54, VJ_LOW_H - 1, 66 + (sway >> 1), 54, 7, rgb565(255, 110, 200));
    draw_gta_palm(VJ_LOW_W - 14, VJ_LOW_H - 1, VJ_LOW_W - 42 + sway, 28, 10, rgb565(0, 240, 255));
    draw_gta_palm(VJ_LOW_W - 54, VJ_LOW_H - 1, VJ_LOW_W - 66 + (sway >> 1), 52, 7, rgb565(80, 240, 255));
}

/* -------------------- Other Sub-Millisecond LUT Shaders -------------------- */

static void render_tunnel(void)
{
    if (!s_tun_d || !s_tun_a) return;
    uint8_t tz = (uint8_t)((int)(s_time * (62.0f + s_midi.fx_x * 110.0f) + s_midi.kick_energy * 36.0f) & 0xFF);
    uint8_t ta = (uint8_t)((int)(s_time * (22.0f + s_midi.fx_y * 65.0f) + s_midi.snare_energy * 28.0f) & 0xFF);
    uint8_t hue = (uint8_t)((int)(s_midi.hue_shift * (256.0f / 360.0f) + s_time * 16.0f) & 0xFF);
    const uint16_t *pal = (s_midi.flash_energy > 0.42f) ? s_pal_flash : s_pal_neon;
    int twist_amp = 1 + (int)(s_midi.fx_y * 3.0f);

    const int n = VJ_LOW_W * VJ_LOW_H;
    for (int i = 0; i < n; i++) {
        uint8_t d = s_tun_d[i];
        uint8_t u = (uint8_t)(d + tz);
        uint8_t v = (uint8_t)(s_tun_a[i] + ta + ((d * twist_amp) >> 3));
        s_fb_low[i] = pal[(uint8_t)(((u ^ v) + (s_sin_lut[u] >> 2)) + hue)];
    }

    const int cx = VJ_LOW_W / 2, cy = VJ_LOW_H / 2;
    int r = 10 + (int)(s_midi.kick_energy * 24.0f + s_midi.snare_energy * 14.0f);
    uint16_t core = (s_midi.snare_energy > 0.4f) ? rgb565(255, 255, 255) : rgb565(255, 87, 34);
    for (int dy = -r; dy <= r; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= VJ_LOW_H) continue;
        int span = r - abs(dy);
        int x0 = (cx - span < 0) ? 0 : (cx - span);
        int x1 = (cx + span >= VJ_LOW_W) ? VJ_LOW_W - 1 : (cx + span);
        fill_span_u16(&s_fb_low[y * VJ_LOW_W + x0], x1 - x0 + 1, core);
    }
}

static void render_synthwave(void)
{
    const int horizon = VJ_LOW_H / 2 - 4;
    int flash = (int)(s_midi.snare_energy * 75.0f + s_midi.kick_energy * 30.0f);
    for (int y = 0; y < horizon; y++) {
        int r = 18 + (y * 95) / horizon + flash;
        int g = 8 + (y * 26) / horizon + (flash >> 1);
        int b = 46 + (y * 125) / horizon + (flash >> 1);
        fill_span_u16(&s_fb_low[y * VJ_LOW_W], VJ_LOW_W, rgb565((uint8_t)fminf(255, r), (uint8_t)fminf(255, g), (uint8_t)fminf(255, b)));
    }
    int sun_r = 28 + (int)(s_midi.kick_energy * 11.0f);
    int sun_cx = VJ_LOW_W / 2, sun_cy = horizon - 4;
    for (int dy = -sun_r; dy <= 0; dy++) {
        int y = sun_cy + dy;
        if (y < 0 || y >= horizon) continue;
        if ((y % 5) == 4 && y > sun_cy - sun_r / 2) continue;
        int span = (int)sqrtf((float)(sun_r * sun_r - dy * dy));
        int gt = ((dy + sun_r) * 160) / (sun_r > 0 ? sun_r : 1);
        uint16_t scol = rgb565(255, (uint8_t)(220 - gt), (uint8_t)(30 + (gt >> 1)));
        int x0 = (sun_cx - span < 0) ? 0 : (sun_cx - span);
        int x1 = (sun_cx + span >= VJ_LOW_W) ? VJ_LOW_W - 1 : (sun_cx + span);
        fill_span_u16(&s_fb_low[y * VJ_LOW_W + x0], x1 - x0 + 1, scol);
    }
    fill_span_u16(&s_fb_low[horizon * VJ_LOW_W], (VJ_LOW_H - horizon) * VJ_LOW_W, rgb565(12, 6, 26));
    uint8_t hidx = (uint8_t)((int)(140.0f + s_midi.hue_shift * (256.0f / 360.0f)) & 0xFF);
    uint16_t grid_col = s_pal_flash[hidx], horiz_col = rgb565(255, 64, 180);
    float scroll = fmodf(s_time * (2.4f + s_midi.fx_x * 4.5f), 1.0f);
    for (int i = 0; i < 11; i++) {
        float d = ((float)i + scroll) / 11.0f;
        int y = horizon + (int)(d * d * (float)(VJ_LOW_H - horizon));
        if (y >= horizon && y < VJ_LOW_H) fill_span_u16(&s_fb_low[y * VJ_LOW_W], VJ_LOW_W, (i == 0) ? horiz_col : grid_col);
    }
    int steps = VJ_LOW_H - horizon;
    for (int s = -7; s <= 7; s++) {
        int bx = VJ_LOW_W / 2 + s * 36, tx = VJ_LOW_W / 2 + s * 4;
        for (int dy = 0; dy < steps; dy++) {
            int x = tx + ((bx - tx) * dy) / steps;
            if (x >= 0 && x < VJ_LOW_W) s_fb_low[(horizon + dy) * VJ_LOW_W + x] = grid_col;
        }
    }
}

static void render_pad_wall(void)
{
    fill_span_u16(s_fb_low, VJ_LOW_W * VJ_LOW_H, rgb565(10, 12, 18));
    static const uint8_t GRP_PAL[4] = { 12, 134, 208, 34 };
    const int cols = 4, rows = 3, gap = 5;
    const int cell_w = (VJ_LOW_W - (cols + 1) * gap) / cols;
    const int cell_h = (VJ_LOW_H - (rows + 1) * gap) / rows;
    uint8_t fx_off = (uint8_t)(s_midi.fx_x * 80.0f);

    for (int idx = 0; idx < 12; idx++) {
        int x0 = gap + (idx % cols) * (cell_w + gap);
        int y0 = gap + (idx / cols) * (cell_h + gap);
        float e = s_midi.pad_energy[idx];
        uint8_t p_i = (uint8_t)(GRP_PAL[s_midi.pad_group[idx] & 3] + fx_off);
        uint16_t fill = (e > 0.06f) ? ((e > 0.6f) ? s_pal_flash[p_i] : s_pal_neon[p_i]) : rgb565(22, 26, 36);
        uint16_t border = s_pal_flash[p_i];
        for (int y = y0; y < y0 + cell_h; y++) {
            uint16_t *row = &s_fb_low[y * VJ_LOW_W + x0];
            if (y == y0 || y == y0 + cell_h - 1) fill_span_u16(row, cell_w, border);
            else { fill_span_u16(row, cell_w, fill); row[0] = border; row[cell_w - 1] = border; }
        }
    }
}

static void render_plasma(void)
{
    uint8_t t1 = (uint8_t)((int)(s_time * (54.0f + s_midi.fx_x * 90.0f)) & 0xFF);
    uint8_t t2 = (uint8_t)((int)(s_time * (38.0f + s_midi.fx_y * 75.0f)) & 0xFF);
    uint8_t hue = (uint8_t)((int)(s_midi.hue_shift * (256.0f / 360.0f)) & 0xFF);
    const uint16_t *pal = (s_midi.kick_energy > 0.55f) ? s_pal_flash : s_pal_neon;
    for (int y = 0; y < VJ_LOW_H; y++) {
        int s1 = s_sin_lut[(uint8_t)((y * 3) + t1)];
        int s2 = s_sin_lut[(uint8_t)((y * 2) - t2)];
        uint16_t *row = &s_fb_low[y * VJ_LOW_W];
        for (int x = 0; x < VJ_LOW_W; x++) {
            int v = s1 + s_sin_lut[(uint8_t)((x * 2) - t1)] + s_sin_lut[(uint8_t)(x + y + t2)] + s2;
            row[x] = pal[(uint8_t)((v >> 2) + hue)];
        }
    }
    int cy = VJ_LOW_H / 2;
    int amp = 10 + (int)(s_midi.kick_energy * 32.0f + s_midi.synth_energy * 20.0f);
    uint8_t freq = (uint8_t)(3 + (int)(s_midi.fx_y * 7.0f));
    uint16_t white = rgb565(255, 255, 255);
    for (int x = 0; x < VJ_LOW_W; x++) {
        int env = s_sin_lut[(uint8_t)(x >> 1)];
        int wy = cy + ((s_sin_lut[(uint8_t)(x * freq + (t1 << 1))] * amp * env) >> 14);
        if (wy >= 1 && wy < VJ_LOW_H - 1) {
            s_fb_low[(wy - 1) * VJ_LOW_W + x] = white;
            s_fb_low[wy * VJ_LOW_W + x] = white;
            s_fb_low[(wy + 1) * VJ_LOW_W + x] = white;
        }
    }
}

/* -------------------- LVGL 60Hz Render Loop -------------------- */

static void update_mode_buttons(void)
{
    for (int i = 0; i < VJ_MODE_COUNT; i++) {
        if (!s_btn_modes[i]) continue;
        bool active = ((int)s_mode == i);
        lv_obj_set_style_bg_color(s_btn_modes[i],
                                  lv_color_hex(active ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_btn_modes[i],
                                      lv_color_hex(active ? UI_ACCENT_VJ : UI_COL_BORDER), LV_PART_MAIN);
    }
    if (s_btn_learn) {
        lv_obj_t *lbl = lv_obj_get_child(s_btn_learn, 0);
        if (s_learn_car) {
            lv_obj_set_style_bg_color(s_btn_learn, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
            if (lbl) lv_label_set_text(lbl, "TAP PAD...");
        } else {
            lv_obj_set_style_bg_color(s_btn_learn, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
            if (lbl) {
                char b[20];
                snprintf(b, sizeof(b), "CAR:N%u", (unsigned)s_car_note);
                lv_label_set_text(lbl, b);
            }
        }
    }
    if (s_lbl_clip) {
        if (s_mode == VJ_MODE_SD_CLIPS) {
            if (s_clip_count > 0) {
                char buf[80];
                snprintf(buf, sizeof(buf), "SD CLIP %d/%u: %s", s_cur_clip + 1, (unsigned)s_clip_count,
                         s_clips[s_cur_clip].name);
                lv_label_set_text(s_lbl_clip, buf);
            } else {
                lv_label_set_text(s_lbl_clip, "NO SD CLIPS -> LIVE GTA6 VICE SHADER");
            }
        } else {
            static const char *MODE_NAMES[5] = {
                "GTA 6 VICE // MIDI SUPERCAR SHADER",
                "HW PPA 4x: WARP TUNNEL",
                "HW PPA 4x: SYNTHWAVE",
                "HW PPA 4x: KO2 PAD WALL",
                "HW PPA 4x: PLASMA SCOPE"
            };
            lv_label_set_text(s_lbl_clip, MODE_NAMES[(int)s_mode]);
        }
    }
}

static void vj_anim_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fb_low || !s_fb_out || !s_img_view) return;

    s_time += 0.025f;
    s_midi.kick_energy *= 0.85f;
    s_midi.snare_energy *= 0.82f;
    s_midi.synth_energy *= 0.87f;
    s_midi.flash_energy *= 0.80f;
    s_midi.chopper_energy *= 0.96f;
    for (int i = 0; i < 12; i++) s_midi.pad_energy[i] *= 0.87f;

    bool rendered_clip = false;
    if (s_mode == VJ_MODE_SD_CLIPS && s_clip_count > 0) {
        rendered_clip = render_sd_mjpeg_frame();
    }
    if (!rendered_clip) {
        switch (s_mode) {
        case VJ_MODE_TUNNEL:    render_tunnel(); break;
        case VJ_MODE_SYNTHWAVE: render_synthwave(); break;
        case VJ_MODE_PAD_WALL:  render_pad_wall(); break;
        case VJ_MODE_PLASMA:    render_plasma(); break;
        default:                render_gta6_vice(); break;
        }
        bool mx = (s_midi.snare_energy > 0.62f && s_midi.fx_y > 0.68f);
        ppa_upscale_to_out(s_fb_low, VJ_LOW_W, VJ_LOW_H, VJ_LOW_W, VJ_LOW_H, mx, false);
    }

    lv_obj_invalidate(s_img_view);

    s_frame_cnt++;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
    if (now - s_fps_last_ms >= 500) {
        s_fps = (s_frame_cnt * 1000U) / (now - s_fps_last_ms);
        s_frame_cnt = 0;
        s_fps_last_ms = now;
        if (s_hud_visible) {
            if (s_lbl_info) {
                char buf[64];
                snprintf(buf, sizeof(buf), "%u FPS (%s) | CLIPS: %u",
                         (unsigned)s_fps, s_ppa_srm ? "PPA HW" : "SW", (unsigned)s_clip_count);
                lv_label_set_text(s_lbl_info, buf);
            }
            if (s_lbl_midi) {
                char mbuf[64];
                snprintf(mbuf, sizeof(mbuf), "MIDI %s | N:%u V:%u CC%u:%u",
                         usb_midi_is_connected() ? "USB" : "INT",
                         (unsigned)s_midi.last_note, (unsigned)s_midi.last_vel,
                         (unsigned)s_midi.last_cc, (unsigned)s_midi.last_cc_val);
                lv_label_set_text(s_lbl_midi, mbuf);
            }
            update_mode_buttons();
        }
    }
}

/* -------------------- UI Event Handlers -------------------- */

static void on_canvas_tap(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    s_hud_visible = !s_hud_visible;
    if (s_hud_visible) {
        lv_obj_remove_flag(s_hud_top, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_hud_bot, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_hud_top, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_hud_bot, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_mode_btn(lv_event_t *e)
{
    s_mode = (vj_mode_t)(int)(intptr_t)lv_event_get_user_data(e);
    if (s_mode == VJ_MODE_SD_CLIPS && s_clip_count > 0 && !s_clip_file) open_clip_index(s_cur_clip);
    update_mode_buttons();
}

static void on_clip_nav(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_mode == VJ_MODE_SD_CLIPS && s_clip_count > 0) open_clip_index(s_cur_clip + delta);
    else s_mode = (vj_mode_t)(((int)s_mode + delta + VJ_MODE_COUNT) % VJ_MODE_COUNT);
    update_mode_buttons();
}

static void on_learn_car(lv_event_t *e)
{
    (void)e;
    s_learn_car = !s_learn_car;
    update_mode_buttons();
}

static void on_test_hit(lv_event_t *e)
{
    uint8_t note = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    if (note == 0xFF) note = s_car_note; /* Dedicated CAR trigger button */
    usb_midi_event_t evt = {
        .type = MIDI_EVT_NOTE_ON,
        .data1 = note,
        .data2 = 122,
        .timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL),
    };
    vj_on_midi_event(&evt, NULL);
}

static lv_obj_t *make_hud_btn(lv_obj_t *parent, const char *txt, int w, int h, uint32_t border_hex,
                              lv_event_cb_t cb, void *udata)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(btn, lv_color_hex(border_hex), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(btn, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, udata);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, txt);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(lbl);
    return btn;
}

static void vj_clips_open(lv_obj_t *parent)
{
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    memset(&s_midi, 0, sizeof(s_midi));
    memset(s_cars, 0, sizeof(s_cars));
    s_midi.pending_clip_idx = -1;
    s_midi.fx_x = 0.25f;
    s_midi.fx_y = 0.35f;
    s_hud_visible = true;
    s_learn_car = false;
    s_fps_last_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    s_frame_cnt = 0;

    init_luts();

    s_fb_low = (uint16_t *)heap_caps_aligned_alloc(128, VJ_LOW_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (!s_fb_low) s_fb_low = (uint16_t *)heap_caps_aligned_alloc(128, VJ_LOW_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    s_fb_out = (uint16_t *)heap_caps_aligned_alloc(128, VJ_OUT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (!s_fb_low || !s_fb_out) {
        free(s_fb_low); s_fb_low = NULL;
        free(s_fb_out); s_fb_out = NULL;
        return;
    }
    memset(s_fb_low, 0, VJ_LOW_BYTES);
    memset(s_fb_out, 0, VJ_OUT_BYTES);

    ppa_client_config_t ppa_cfg = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
    if (ppa_register_client(&ppa_cfg, &s_ppa_srm) != ESP_OK) s_ppa_srm = NULL;

    s_clips = (sd_file_entry_t *)heap_caps_calloc(VJ_MAX_CLIPS, sizeof(sd_file_entry_t), MALLOC_CAP_SPIRAM);
    s_clip_count = 0;
    if (s_clips && sd_storage_is_mounted()) {
        static const char *const vj_exts[] = { ".mjpeg", ".mjpg", ".avi", ".jpg", ".jpeg" };
        s_clip_count = sd_storage_scan_dir(sd_storage_vj_dir(), vj_exts, 5, s_clips, VJ_MAX_CLIPS);
        if (s_clip_count < VJ_MAX_CLIPS) {
            s_clip_count += sd_storage_scan_dir(sd_storage_videos_dir(), vj_exts, 5,
                                                &s_clips[s_clip_count], VJ_MAX_CLIPS - s_clip_count);
        }
    }

    jpeg_decode_engine_cfg_t eng_cfg = { .intr_priority = 0, .timeout_ms = 60 };
    if (jpeg_new_decoder_engine(&eng_cfg, &s_jpg_dec) == ESP_OK) {
        jpeg_decode_memory_alloc_cfg_t tx_cfg = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
        jpeg_decode_memory_alloc_cfg_t rx_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
        s_jpg_in = (uint8_t *)jpeg_alloc_decoder_mem(VJ_JPG_BUF_MAX, &tx_cfg, &s_jpg_in_cap);
        s_jpg_out = (uint8_t *)jpeg_alloc_decoder_mem(VJ_OUT_BUF_MAX, &rx_cfg, &s_jpg_out_cap);
        s_file_chunk = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    /* Default to live interactive GTA6 VICE shader; spawn 1 welcome supercar! */
    s_mode = VJ_MODE_GTA6;
    spawn_or_boost_gta_car(118);

    memset(&s_img_dsc, 0, sizeof(s_img_dsc));
    s_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_img_dsc.header.w = VJ_OUT_W;
    s_img_dsc.header.h = VJ_OUT_H;
    s_img_dsc.header.stride = VJ_OUT_W * 2;
    s_img_dsc.data_size = VJ_OUT_BYTES;
    s_img_dsc.data = (const uint8_t *)s_fb_out;

    s_img_view = lv_image_create(parent);
    lv_image_set_src(s_img_view, &s_img_dsc);
    lv_obj_set_pos(s_img_view, 0, 0);
    lv_obj_add_flag(s_img_view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_img_view, on_canvas_tap, LV_EVENT_CLICKED, NULL);

    /* Opaque Top HUD */
    s_hud_top = lv_obj_create(parent);
    lv_obj_remove_flag(s_hud_top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_hud_top, 14, 10);
    lv_obj_set_size(s_hud_top, 996, 38);
    lv_obj_set_style_bg_color(s_hud_top, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_hud_top, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_hud_top, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_hud_top, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_hud_top, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(s_hud_top, 14, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_hud_top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_hud_top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_lbl_clip = lv_label_create(s_hud_top);
    lv_obj_set_style_text_color(s_lbl_clip, lv_color_hex(UI_ACCENT_VJ), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_clip, &lv_font_montserrat_14, LV_PART_MAIN);

    s_lbl_midi = lv_label_create(s_hud_top);
    lv_label_set_text(s_lbl_midi, "MIDI READY");
    lv_obj_set_style_text_color(s_lbl_midi, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_midi, &lv_font_montserrat_12, LV_PART_MAIN);

    s_lbl_info = lv_label_create(s_hud_top);
    lv_label_set_text(s_lbl_info, "-- FPS | TAP VIDEO FOR FULLSCREEN");
    lv_obj_set_style_text_color(s_lbl_info, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_info, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Opaque Bottom HUD dock */
    s_hud_bot = lv_obj_create(parent);
    lv_obj_remove_flag(s_hud_bot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_hud_bot, 14, UI_CONTENT_HEIGHT - 78);
    lv_obj_set_size(s_hud_bot, 996, 68);
    lv_obj_set_style_bg_color(s_hud_bot, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_hud_bot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_hud_bot, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_hud_bot, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_hud_bot, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(s_hud_bot, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_hud_bot, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_hud_bot, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_btn_modes[0] = make_hud_btn(s_hud_bot, "GTA6",   64, 42, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_GTA6);
    s_btn_modes[1] = make_hud_btn(s_hud_bot, "TUNNEL", 68, 42, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_TUNNEL);
    s_btn_modes[2] = make_hud_btn(s_hud_bot, "SYNTH",  62, 42, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_SYNTHWAVE);
    s_btn_modes[3] = make_hud_btn(s_hud_bot, "PADS",   56, 42, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_PAD_WALL);
    s_btn_modes[4] = make_hud_btn(s_hud_bot, "PLASMA", 68, 42, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_PLASMA);
    s_btn_modes[5] = make_hud_btn(s_hud_bot, "SD VID", 66, 42, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_SD_CLIPS);

    make_hud_btn(s_hud_bot, LV_SYMBOL_PREV, 36, 42, UI_COL_BORDER, on_clip_nav, (void *)(intptr_t)-1);
    make_hud_btn(s_hud_bot, LV_SYMBOL_NEXT, 36, 42, UI_COL_BORDER, on_clip_nav, (void *)(intptr_t)1);
    s_btn_learn = make_hud_btn(s_hud_bot, "CAR:N48", 84, 42, UI_ACCENT_PHOTO, on_learn_car, NULL);

    /* Live touch test hits */
    make_hud_btn(s_hud_bot, "CAR!", 58, 42, UI_ACCENT_WAVE,  on_test_hit, (void *)(uintptr_t)0xFF);
    make_hud_btn(s_hud_bot, "KICK", 58, 42, UI_ACCENT_VJ,    on_test_hit, (void *)(uintptr_t)36);
    make_hud_btn(s_hud_bot, "PD!",  54, 42, UI_ACCENT_PHOTO, on_test_hit, (void *)(uintptr_t)39);
    make_hud_btn(s_hud_bot, "HELI", 58, 42, UI_ACCENT_FUZZY, on_test_hit, (void *)(uintptr_t)60);

    update_mode_buttons();

    s_midi_cb_slot = usb_midi_register_rx_callback(vj_on_midi_event, NULL);
    s_anim_timer = lv_timer_create(vj_anim_timer_cb, 16, NULL);
}

static void vj_clips_close(void)
{
    if (s_anim_timer) { lv_timer_delete(s_anim_timer); s_anim_timer = NULL; }
    if (s_midi_cb_slot >= 0) { usb_midi_unregister_rx_callback(s_midi_cb_slot); s_midi_cb_slot = -1; }
    close_clip_file();
    if (s_ppa_srm) { ppa_unregister_client(s_ppa_srm); s_ppa_srm = NULL; }
    if (s_jpg_dec) { jpeg_del_decoder_engine(s_jpg_dec); s_jpg_dec = NULL; }
    free(s_jpg_in); s_jpg_in = NULL;
    free(s_jpg_out); s_jpg_out = NULL;
    free(s_file_chunk); s_file_chunk = NULL;
    free(s_clips); s_clips = NULL;
    s_clip_count = 0;
    free(s_fb_low); s_fb_low = NULL;
    free(s_fb_out); s_fb_out = NULL;

    s_img_view = s_hud_top = s_hud_bot = s_lbl_info = s_lbl_midi = s_lbl_clip = s_btn_learn = NULL;
    for (int i = 0; i < VJ_MODE_COUNT; i++) s_btn_modes[i] = NULL;
}

static const app_desc_t s_desc = {
    .id = APP_ID_VJ_CLIPS,
    .title = "VJ Clips (KO2)",
    .subtitle = "Live GTA6 Vice MIDI cars, HW PPA & SD clips",
    .badge_text = "60FPS",
    .icon_symbol = LV_SYMBOL_VIDEO,
    .accent_hex = UI_ACCENT_VJ,
    .on_open = vj_clips_open,
    .on_close = vj_clips_close,
};

const app_desc_t *app_vj_clips_desc(void)
{
    return &s_desc;
}
