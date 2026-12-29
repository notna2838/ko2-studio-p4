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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "app_vj_clips";

#define VJ_W             512
#define VJ_H             270
#define VJ_MAX_CLIPS     24
#define VJ_JPG_BUF_MAX   (192 * 1024)
#define VJ_OUT_BUF_MAX   (640 * 384 * 2)

typedef enum {
    VJ_MODE_TUNNEL = 0,
    VJ_MODE_SYNTHWAVE,
    VJ_MODE_PAD_WALL,
    VJ_MODE_PLASMA,
    VJ_MODE_SD_CLIPS,
} vj_mode_t;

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
    volatile float hue_shift;
    volatile float fx_x;
    volatile float fx_y;
    volatile int pending_clip_idx;
    float pad_energy[12];
    uint8_t pad_group[12];
} vj_midi_state_t;

static vj_midi_state_t s_midi;
static int s_midi_cb_slot = -1;
static vj_mode_t s_mode = VJ_MODE_TUNNEL;
static bool s_midi_clip_map = true;
static bool s_hud_visible = true;

/* Framebuffer & LVGL objects */
static uint16_t *s_fb = NULL;
static lv_image_dsc_t s_img_dsc;
static lv_obj_t *s_img_view = NULL;
static lv_obj_t *s_hud_top = NULL;
static lv_obj_t *s_hud_bot = NULL;
static lv_obj_t *s_lbl_info = NULL;
static lv_obj_t *s_lbl_midi = NULL;
static lv_obj_t *s_lbl_clip = NULL;
static lv_obj_t *s_btn_modes[5];
static lv_obj_t *s_btn_map = NULL;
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

/* Fast RGB565 helper (standard little-endian RGB565 for LVGL 9) */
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

/* -------------------- MIDI Callback (runs from USB Host or Sequencer context) -------------------- */

static void vj_on_midi_event(const usb_midi_event_t *evt, void *ctx)
{
    (void)ctx;
    if (!evt) return;

    if (evt->type == MIDI_EVT_NOTE_ON && evt->data2 > 0) {
        float vel_n = (float)evt->data2 / 127.0f;
        s_midi.hit_count++;
        s_midi.last_note = evt->data1;
        s_midi.last_vel = evt->data2;

        uint8_t grp = 0, pad = 10;
        if (ko2_midi_note_to_pad(evt->data1, &grp, &pad)) {
            s_midi.pad_energy[pad - 1] = 0.55f + 0.45f * vel_n;
            s_midi.pad_group[pad - 1] = grp;
            if (grp == 0 && (pad == 10 || pad == 11)) {
                s_midi.kick_energy = fminf(1.5f, s_midi.kick_energy + vel_n);
                s_midi.flash_energy = fminf(1.0f, s_midi.flash_energy + vel_n * 0.65f);
            } else if (grp == 0 && (pad == 7 || pad == 8)) {
                s_midi.snare_energy = fminf(1.5f, s_midi.snare_energy + vel_n);
                s_midi.flash_energy = fminf(1.0f, s_midi.flash_energy + vel_n * 0.5f);
            } else {
                s_midi.synth_energy = fminf(1.5f, s_midi.synth_energy + vel_n);
                s_midi.hue_shift = fmodf(s_midi.hue_shift + 28.0f + (float)pad * 11.0f, 360.0f);
            }
        } else {
            s_midi.kick_energy = fminf(1.5f, s_midi.kick_energy + vel_n * 0.8f);
            s_midi.hue_shift = fmodf(s_midi.hue_shift + 35.0f, 360.0f);
        }

        if (s_midi_clip_map && s_mode == VJ_MODE_SD_CLIPS && s_clip_count > 0) {
            int target = (int)(evt->data1 % s_clip_count);
            s_midi.pending_clip_idx = target;
        }
    } else if (evt->type == MIDI_EVT_CC) {
        s_midi.last_cc = evt->data1;
        s_midi.last_cc_val = evt->data2;
        if (evt->data1 == 12 || evt->data1 == 1) {
            s_midi.fx_x = (float)evt->data2 / 127.0f;
        } else if (evt->data1 == 13 || evt->data1 == 7) {
            s_midi.fx_y = (float)evt->data2 / 127.0f;
        }
    }
}

/* -------------------- Hardware JPEG / MJPEG Clip Decoder -------------------- */

static void close_clip_file(void)
{
    if (s_clip_file) {
        fclose(s_clip_file);
        s_clip_file = NULL;
    }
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

/* Scan MJPEG / AVI stream for next SOI (FF D8) .. EOI (FF D9) frame */
static size_t read_next_jpeg_frame(void)
{
    if (!s_clip_file || !s_jpg_in || !s_file_chunk) return 0;

    for (int attempt = 0; attempt < 2; attempt++) {
        int prev = -1;
        int c;
        bool found_soi = false;
        while ((c = next_file_byte()) >= 0) {
            if (prev == 0xFF && c == 0xD8) {
                found_soi = true;
                break;
            }
            prev = c;
        }
        if (!found_soi) {
            /* Loop clip from start */
            fseek(s_clip_file, 0, SEEK_SET);
            s_chunk_len = 0;
            s_chunk_pos = 0;
            continue;
        }

        size_t len = 0;
        s_jpg_in[len++] = 0xFF;
        s_jpg_in[len++] = 0xD8;
        prev = 0;
        while ((c = next_file_byte()) >= 0 && len < s_jpg_in_cap) {
            s_jpg_in[len++] = (uint8_t)c;
            if (prev == 0xFF && c == 0xD9) {
                return len;
            }
            prev = c;
        }
        fseek(s_clip_file, 0, SEEK_SET);
        s_chunk_len = 0;
        s_chunk_pos = 0;
    }
    return 0;
}

static bool render_sd_mjpeg_frame(void)
{
    if (!s_jpg_dec || s_clip_count == 0) return false;

    if (s_midi.pending_clip_idx >= 0) {
        int idx = s_midi.pending_clip_idx;
        s_midi.pending_clip_idx = -1;
        if (idx != s_cur_clip) {
            open_clip_index(idx);
        }
    }
    if (!s_clip_file && !open_clip_index(s_cur_clip)) {
        return false;
    }

    /* Fast-forward extra frames when FX X > 0.65 for live speed control */
    int skip = (s_midi.fx_x > 0.65f) ? 1 : 0;
    size_t jlen = 0;
    for (int k = 0; k <= skip; k++) {
        jlen = read_next_jpeg_frame();
    }
    if (jlen < 64) return false;

    jpeg_decode_picture_info_t info = { 0 };
    if (jpeg_decoder_get_info(s_jpg_in, (uint32_t)jlen, &info) != ESP_OK) {
        return false;
    }
    uint32_t align_w = (info.width + 15U) & ~15U;
    uint32_t align_h = (info.height + 15U) & ~15U;
    if (align_w == 0 || align_h == 0 || (align_w * align_h * 2U) > s_jpg_out_cap) {
        return false;
    }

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

    /* Nearest-neighbor scale decoded RGB565 frame into 512x270 canvas + MIDI strobe FX */
    const uint16_t *src = (const uint16_t *)s_jpg_out;
    bool invert = (s_midi.flash_energy > 0.72f && s_midi.fx_y > 0.55f);
    for (int y = 0; y < VJ_H; y++) {
        uint32_t sy = ((uint32_t)y * info.height) / VJ_H;
        const uint16_t *srow = &src[sy * align_w];
        uint16_t *drow = &s_fb[y * VJ_W];
        for (int x = 0; x < VJ_W; x++) {
            uint32_t sx = ((uint32_t)x * info.width) / VJ_W;
            uint16_t px = srow[sx];
            if (invert) px = (uint16_t)(~px);
            drow[x] = px;
        }
    }
    return true;
}

/* -------------------- Procedural Live MIDI Visual Engines -------------------- */

static void render_tunnel(void)
{
    const int cx = VJ_W / 2;
    const int cy = VJ_H / 2;
    float pulse = 1.0f + s_midi.kick_energy * 0.55f;
    float speed = 1.0f + s_midi.fx_x * 2.5f;
    float base_hue = fmodf(s_midi.hue_shift + s_time * 18.0f, 360.0f);
    uint16_t col_ring = hsv_to_565(base_hue, 0.95f, 0.95f);
    uint16_t col_alt = hsv_to_565(base_hue + 145.0f, 0.95f, 0.90f);
    uint16_t col_bg = (s_midi.flash_energy > 0.35f)
                          ? rgb565((uint8_t)(s_midi.flash_energy * 65.0f),
                                   (uint8_t)(s_midi.flash_energy * 22.0f),
                                   (uint8_t)(s_midi.flash_energy * 45.0f))
                          : rgb565(10, 12, 18);

    /* Fast background fill */
    for (int i = 0; i < VJ_W * VJ_H; i++) {
        s_fb[i] = col_bg;
    }

    /* Concentric perspective tunnel rings */
    for (int r = 0; r < 14; r++) {
        float z = fmodf((float)r * 0.25f - s_time * 0.65f * speed, 3.5f);
        if (z < 0.0f) z += 3.5f;
        if (z < 0.08f) continue;
        float rad = (110.0f * pulse) / z;
        int rx = (int)(rad * 1.45f);
        int ry = (int)(rad * 0.85f);
        if (rx < 4 || rx > VJ_W) continue;
        uint16_t col = (r % 2 == 0) ? col_ring : col_alt;
        int thick = (z < 0.7f) ? 3 : 2;

        /* Draw rectangle/octagon perspective ring */
        int x0 = cx - rx, x1 = cx + rx;
        int y0 = cy - ry, y1 = cy + ry;
        for (int t = 0; t < thick; t++) {
            int ya = y0 + t, yb = y1 - t;
            int xa = x0 + t, xb = x1 - t;
            int cx0 = (xa < 0) ? 0 : xa;
            int cx1 = (xb >= VJ_W) ? VJ_W - 1 : xb;
            if (ya >= 0 && ya < VJ_H) {
                for (int x = cx0; x <= cx1; x++) s_fb[ya * VJ_W + x] = col;
            }
            if (yb >= 0 && yb < VJ_H) {
                for (int x = cx0; x <= cx1; x++) s_fb[yb * VJ_W + x] = col;
            }
            int cy0 = (ya < 0) ? 0 : ya;
            int cy1 = (yb >= VJ_H) ? VJ_H - 1 : yb;
            if (xa >= 0 && xa < VJ_W) {
                for (int y = cy0; y <= cy1; y++) s_fb[y * VJ_W + xa] = col;
            }
            if (xb >= 0 && xb < VJ_W) {
                for (int y = cy0; y <= cy1; y++) s_fb[y * VJ_W + xb] = col;
            }
        }
    }

    /* Center bass reactor diamond */
    int dr = (int)(26.0f + s_midi.kick_energy * 48.0f + s_midi.snare_energy * 26.0f);
    uint16_t core_col = (s_midi.snare_energy > 0.4f) ? rgb565(255, 255, 255) : rgb565(255, 87, 34);
    for (int dy = -dr; dy <= dr; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= VJ_H) continue;
        int span = dr - abs(dy);
        int x0 = cx - span;
        int x1 = cx + span;
        if (x0 < 0) x0 = 0;
        if (x1 >= VJ_W) x1 = VJ_W - 1;
        for (int x = x0; x <= x1; x++) {
            s_fb[y * VJ_W + x] = core_col;
        }
    }
}

static void render_synthwave(void)
{
    int horizon = VJ_H / 2 - 12;
    float flash = s_midi.snare_energy * 0.6f + s_midi.kick_energy * 0.25f;

    /* Sky gradient */
    for (int y = 0; y < horizon; y++) {
        float t = (float)y / (float)horizon;
        uint8_t r = (uint8_t)fminf(255.0f, 16.0f + t * 90.0f + flash * 80.0f);
        uint8_t g = (uint8_t)fminf(255.0f, 8.0f + t * 24.0f + flash * 30.0f);
        uint8_t b = (uint8_t)fminf(255.0f, 40.0f + t * 115.0f + flash * 50.0f);
        uint16_t c = rgb565(r, g, b);
        uint16_t *row = &s_fb[y * VJ_W];
        for (int x = 0; x < VJ_W; x++) row[x] = c;
    }

    /* Segmented retro sun */
    int sun_r = (int)(56.0f + s_midi.kick_energy * 18.0f);
    int sun_cx = VJ_W / 2;
    int sun_cy = horizon - 10;
    for (int dy = -sun_r; dy <= 0; dy++) {
        int y = sun_cy + dy;
        if (y < 0 || y >= horizon) continue;
        if ((y % 10) >= 7 && y > sun_cy - sun_r / 2) continue; /* retro scanline slice */
        int span = (int)sqrtf((float)(sun_r * sun_r - dy * dy));
        float gt = (float)(dy + sun_r) / (float)sun_r;
        uint16_t scol = rgb565(255, (uint8_t)(210.0f - gt * 155.0f), (uint8_t)(30.0f + gt * 120.0f));
        int x0 = sun_cx - span;
        int x1 = sun_cx + span;
        if (x0 < 0) x0 = 0;
        if (x1 >= VJ_W) x1 = VJ_W - 1;
        for (int x = x0; x <= x1; x++) s_fb[y * VJ_W + x] = scol;
    }

    /* Ground grid */
    uint16_t gbg = rgb565(12, 6, 24);
    for (int y = horizon; y < VJ_H; y++) {
        uint16_t *row = &s_fb[y * VJ_W];
        for (int x = 0; x < VJ_W; x++) row[x] = gbg;
    }

    uint16_t grid_col = hsv_to_565(fmodf(190.0f + s_midi.hue_shift, 360.0f), 0.95f, 0.95f);
    uint16_t horiz_col = rgb565(255, 64, 180);

    /* Horizontal scrolling depth lines */
    float scroll = fmodf(s_time * (1.8f + s_midi.fx_x * 3.0f), 1.0f);
    for (int i = 0; i < 12; i++) {
        float d = ((float)i + scroll) / 12.0f;
        int y = horizon + (int)(d * d * (float)(VJ_H - horizon));
        if (y >= horizon && y < VJ_H) {
            uint16_t *row = &s_fb[y * VJ_W];
            for (int x = 0; x < VJ_W; x++) row[x] = (i == 0) ? horiz_col : grid_col;
        }
    }

    /* Perspective vertical spokes */
    for (int s = -8; s <= 8; s++) {
        int bx = VJ_W / 2 + s * 68;
        int tx = VJ_W / 2 + s * 8;
        int steps = VJ_H - horizon;
        for (int dy = 0; dy < steps; dy++) {
            int y = horizon + dy;
            int x = tx + ((bx - tx) * dy) / steps;
            if (x >= 0 && x < VJ_W) {
                s_fb[y * VJ_W + x] = grid_col;
                if (x + 1 < VJ_W) s_fb[y * VJ_W + x + 1] = grid_col;
            }
        }
    }
}

static void render_pad_wall(void)
{
    uint16_t bg = rgb565(12, 14, 20);
    for (int i = 0; i < VJ_W * VJ_H; i++) s_fb[i] = bg;

    static const float GRP_HUES[4] = { 16.0f, 188.0f, 292.0f, 44.0f };
    const int cols = 4, rows = 3;
    const int gap = 10;
    const int cell_w = (VJ_W - (cols + 1) * gap) / cols;
    const int cell_h = (VJ_H - (rows + 1) * gap) / rows;

    for (int idx = 0; idx < 12; idx++) {
        int r = idx / cols;
        int c = idx % cols;
        int x0 = gap + c * (cell_w + gap);
        int y0 = gap + r * (cell_h + gap);
        float e = s_midi.pad_energy[idx];
        uint8_t g = s_midi.pad_group[idx] & 3;
        float hue = fmodf(GRP_HUES[g] + s_midi.fx_x * 90.0f, 360.0f);
        uint16_t fill = (e > 0.04f)
                            ? hsv_to_565(hue, 0.92f, fminf(1.0f, 0.16f + e * 0.84f))
                            : rgb565(24, 28, 38);
        uint16_t border = hsv_to_565(hue, 0.85f, (e > 0.04f) ? 1.0f : 0.35f);

        for (int y = y0; y < y0 + cell_h; y++) {
            uint16_t *row = &s_fb[y * VJ_W];
            bool yb = (y < y0 + 2 || y >= y0 + cell_h - 2);
            for (int x = x0; x < x0 + cell_w; x++) {
                bool xb = (x < x0 + 2 || x >= x0 + cell_w - 2);
                row[x] = (yb || xb) ? border : fill;
            }
        }
    }
}

static void render_plasma(void)
{
    float t = s_time * (1.6f + s_midi.fx_x * 2.4f);
    float kick = s_midi.kick_energy;
    float hue_base = s_midi.hue_shift;

    /* Render at 2x2 macroblocks for blazing speed */
    for (int y = 0; y < VJ_H; y += 2) {
        float fy = (float)y * 0.025f;
        float s1 = sinf(fy + t);
        uint16_t *r0 = &s_fb[y * VJ_W];
        uint16_t *r1 = &s_fb[(y + 1) * VJ_W];
        for (int x = 0; x < VJ_W; x += 2) {
            float fx = (float)x * 0.022f;
            float v = s1 + sinf(fx - t * 0.8f) + sinf((fx + fy) * 0.7f + t * 1.2f);
            float h = fmodf(hue_base + v * 65.0f + 180.0f, 360.0f);
            float val = fminf(1.0f, 0.45f + 0.35f * fabsf(v) * 0.45f + kick * 0.35f);
            uint16_t c = hsv_to_565(h, 0.90f, val);
            r0[x] = c; r0[x + 1] = c;
            r1[x] = c; r1[x + 1] = c;
        }
    }

    /* Overlay reactive oscilloscope line across center */
    int cy = VJ_H / 2;
    float amp = 22.0f + s_midi.kick_energy * 58.0f + s_midi.synth_energy * 36.0f;
    uint16_t wave_col = rgb565(255, 255, 255);
    for (int x = 0; x < VJ_W; x++) {
        float phase = (float)x * (0.04f + s_midi.fx_y * 0.08f) + t * 4.0f;
        int wy = cy + (int)(sinf(phase) * amp * sinf((float)x * 3.14159f / (float)VJ_W));
        for (int dy = -2; dy <= 2; dy++) {
            int yy = wy + dy;
            if (yy >= 0 && yy < VJ_H) s_fb[yy * VJ_W + x] = wave_col;
        }
    }
}

/* -------------------- LVGL Timer Render Loop -------------------- */

static void update_mode_buttons(void)
{
    for (int i = 0; i < 5; i++) {
        if (!s_btn_modes[i]) continue;
        bool active = ((int)s_mode == i);
        lv_obj_set_style_bg_color(s_btn_modes[i],
                                  lv_color_hex(active ? UI_ACCENT_VJ : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_btn_modes[i],
                                      lv_color_hex(active ? UI_ACCENT_VJ : UI_COL_BORDER), LV_PART_MAIN);
    }
    if (s_lbl_clip) {
        if (s_mode == VJ_MODE_SD_CLIPS) {
            if (s_clip_count > 0) {
                char buf[80];
                snprintf(buf, sizeof(buf), "CLIP %d/%u: %s", s_cur_clip + 1, (unsigned)s_clip_count,
                         s_clips[s_cur_clip].name);
                lv_label_set_text(s_lbl_clip, buf);
            } else {
                lv_label_set_text(s_lbl_clip, "NO SD CLIPS (/sdcard/ko2/vj/*.mjpeg) -> FALLBACK VISUAL");
            }
        } else {
            static const char *MODE_NAMES[4] = {
                "LIVE ENGINE: CYBER TUNNEL", "LIVE ENGINE: SYNTHWAVE",
                "LIVE ENGINE: KO2 PAD WALL", "LIVE ENGINE: PLASMA SCOPE"
            };
            lv_label_set_text(s_lbl_clip, MODE_NAMES[(int)s_mode]);
        }
    }
}

static void vj_anim_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fb || !s_img_view) return;

    s_time += 0.033f;

    /* Smooth decay of MIDI reactive envelopes */
    s_midi.kick_energy *= 0.84f;
    s_midi.snare_energy *= 0.80f;
    s_midi.synth_energy *= 0.86f;
    s_midi.flash_energy *= 0.78f;
    for (int i = 0; i < 12; i++) s_midi.pad_energy[i] *= 0.86f;

    bool rendered_clip = false;
    if (s_mode == VJ_MODE_SD_CLIPS && s_clip_count > 0) {
        rendered_clip = render_sd_mjpeg_frame();
    }
    if (!rendered_clip) {
        switch (s_mode) {
        case VJ_MODE_SYNTHWAVE: render_synthwave(); break;
        case VJ_MODE_PAD_WALL:  render_pad_wall(); break;
        case VJ_MODE_PLASMA:    render_plasma(); break;
        default:                render_tunnel(); break;
        }
    }

    lv_obj_invalidate(s_img_view);

    s_frame_cnt++;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
    if (now - s_fps_last_ms >= 500) {
        s_fps = (s_frame_cnt * 1000U) / (now - s_fps_last_ms);
        s_frame_cnt = 0;
        s_fps_last_ms = now;
        if (s_lbl_info) {
            char buf[64];
            snprintf(buf, sizeof(buf), "%u FPS  |  SD CLIPS: %u", (unsigned)s_fps, (unsigned)s_clip_count);
            lv_label_set_text(s_lbl_info, buf);
        }
        if (s_lbl_midi) {
            char mbuf[64];
            snprintf(mbuf, sizeof(mbuf), "MIDI %s  |  N:%u V:%u CC%u:%u",
                     usb_midi_is_connected() ? "USB" : "INT",
                     (unsigned)s_midi.last_note, (unsigned)s_midi.last_vel,
                     (unsigned)s_midi.last_cc, (unsigned)s_midi.last_cc_val);
            lv_label_set_text(s_lbl_midi, mbuf);
        }
        update_mode_buttons();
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
    int m = (int)(intptr_t)lv_event_get_user_data(e);
    s_mode = (vj_mode_t)m;
    if (s_mode == VJ_MODE_SD_CLIPS && s_clip_count > 0 && !s_clip_file) {
        open_clip_index(s_cur_clip);
    }
    update_mode_buttons();
}

static void on_clip_nav(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_clip_count > 0) {
        s_mode = VJ_MODE_SD_CLIPS;
        open_clip_index(s_cur_clip + delta);
    } else {
        s_mode = (vj_mode_t)(((int)s_mode + delta + 4) % 4);
    }
    update_mode_buttons();
}

static void on_toggle_map(lv_event_t *e)
{
    (void)e;
    s_midi_clip_map = !s_midi_clip_map;
    if (s_btn_map) {
        lv_obj_t *lbl = lv_obj_get_child(s_btn_map, 0);
        if (lbl) lv_label_set_text(lbl, s_midi_clip_map ? "MIDI->CLIP: ON" : "MIDI->CLIP: OFF");
    }
}

static void on_test_hit(lv_event_t *e)
{
    uint8_t note = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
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
    s_midi.pending_clip_idx = -1;
    s_midi.fx_x = 0.35f;
    s_midi.fx_y = 0.35f;
    s_hud_visible = true;
    s_fps_last_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    s_frame_cnt = 0;

    /* Allocate 512x270 RGB565 framebuffer in PSRAM */
    s_fb = (uint16_t *)heap_caps_calloc(VJ_W * VJ_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb) {
        ESP_LOGE(TAG, "Failed to alloc VJ framebuffer");
        return;
    }

    /* Scan both /KO2/vj and /Videos on SD card for MJPEG clips */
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

    /* Initialize ESP32-P4 Hardware JPEG Decoder */
    jpeg_decode_engine_cfg_t eng_cfg = { .intr_priority = 0, .timeout_ms = 60 };
    if (jpeg_new_decoder_engine(&eng_cfg, &s_jpg_dec) == ESP_OK) {
        jpeg_decode_memory_alloc_cfg_t tx_cfg = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
        jpeg_decode_memory_alloc_cfg_t rx_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
        s_jpg_in = (uint8_t *)jpeg_alloc_decoder_mem(VJ_JPG_BUF_MAX, &tx_cfg, &s_jpg_in_cap);
        s_jpg_out = (uint8_t *)jpeg_alloc_decoder_mem(VJ_OUT_BUF_MAX, &rx_cfg, &s_jpg_out_cap);
        s_file_chunk = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    if (s_clip_count > 0) {
        s_mode = VJ_MODE_SD_CLIPS;
        open_clip_index(0);
    } else {
        s_mode = VJ_MODE_TUNNEL;
    }

    /* LVGL 9 image descriptor backed by PSRAM RGB565 buffer, scaled 2x -> 1024x540 */
    memset(&s_img_dsc, 0, sizeof(s_img_dsc));
    s_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_img_dsc.header.w = VJ_W;
    s_img_dsc.header.h = VJ_H;
    s_img_dsc.header.stride = VJ_W * 2;
    s_img_dsc.data_size = VJ_W * VJ_H * 2;
    s_img_dsc.data = (const uint8_t *)s_fb;

    s_img_view = lv_image_create(parent);
    lv_image_set_src(s_img_view, &s_img_dsc);
    lv_image_set_pivot(s_img_view, 0, 0);
    lv_image_set_scale(s_img_view, 512); /* 2.0x scale -> fills 1024x540 */
    lv_obj_set_pos(s_img_view, 0, 0);
    lv_obj_add_flag(s_img_view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_img_view, on_canvas_tap, LV_EVENT_CLICKED, NULL);

    /* Top HUD overlay */
    s_hud_top = lv_obj_create(parent);
    lv_obj_remove_flag(s_hud_top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_hud_top, 14, 10);
    lv_obj_set_size(s_hud_top, 996, 40);
    lv_obj_set_style_bg_color(s_hud_top, lv_color_hex(UI_COL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_hud_top, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_hud_top, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_hud_top, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_hud_top, 10, LV_PART_MAIN);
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
    lv_label_set_text(s_lbl_info, "-- FPS  |  TAP VIDEO FOR FULLSCREEN");
    lv_obj_set_style_text_color(s_lbl_info, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_info, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Bottom HUD dock */
    s_hud_bot = lv_obj_create(parent);
    lv_obj_remove_flag(s_hud_bot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_hud_bot, 14, UI_CONTENT_HEIGHT - 86);
    lv_obj_set_size(s_hud_bot, 996, 74);
    lv_obj_set_style_bg_color(s_hud_bot, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_hud_bot, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_hud_bot, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_hud_bot, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_hud_bot, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(s_hud_bot, 12, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_hud_bot, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_hud_bot, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* Mode selector cluster */
    s_btn_modes[0] = make_hud_btn(s_hud_bot, "TUNNEL", 84, 44, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_TUNNEL);
    s_btn_modes[1] = make_hud_btn(s_hud_bot, "SYNTH", 78, 44, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_SYNTHWAVE);
    s_btn_modes[2] = make_hud_btn(s_hud_bot, "PADS", 72, 44, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_PAD_WALL);
    s_btn_modes[3] = make_hud_btn(s_hud_bot, "PLASMA", 82, 44, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_PLASMA);
    s_btn_modes[4] = make_hud_btn(s_hud_bot, "SD CLIP", 86, 44, UI_ACCENT_VJ, on_mode_btn, (void *)(intptr_t)VJ_MODE_SD_CLIPS);

    /* Clip nav + MIDI map */
    make_hud_btn(s_hud_bot, LV_SYMBOL_PREV, 44, 44, UI_COL_BORDER, on_clip_nav, (void *)(intptr_t)-1);
    make_hud_btn(s_hud_bot, LV_SYMBOL_NEXT, 44, 44, UI_COL_BORDER, on_clip_nav, (void *)(intptr_t)1);
    s_btn_map = make_hud_btn(s_hud_bot, "MIDI->CLIP: ON", 122, 44, UI_ACCENT_FUZZY, on_toggle_map, NULL);

    /* Live touch test hits */
    make_hud_btn(s_hud_bot, "KICK", 66, 44, UI_ACCENT_VJ, on_test_hit, (void *)(uintptr_t)36);
    make_hud_btn(s_hud_bot, "CLAP", 66, 44, UI_ACCENT_PHOTO, on_test_hit, (void *)(uintptr_t)39);
    make_hud_btn(s_hud_bot, "BASS", 66, 44, UI_ACCENT_FUZZY, on_test_hit, (void *)(uintptr_t)48);
    make_hud_btn(s_hud_bot, "STAB", 66, 44, UI_ACCENT_WAVE, on_test_hit, (void *)(uintptr_t)60);

    update_mode_buttons();

    s_midi_cb_slot = usb_midi_register_rx_callback(vj_on_midi_event, NULL);
    s_anim_timer = lv_timer_create(vj_anim_timer_cb, 30, NULL);
}

static void vj_clips_close(void)
{
    if (s_anim_timer) {
        lv_timer_delete(s_anim_timer);
        s_anim_timer = NULL;
    }
    if (s_midi_cb_slot >= 0) {
        usb_midi_unregister_rx_callback(s_midi_cb_slot);
        s_midi_cb_slot = -1;
    }
    close_clip_file();
    if (s_jpg_dec) {
        jpeg_del_decoder_engine(s_jpg_dec);
        s_jpg_dec = NULL;
    }
    free(s_jpg_in); s_jpg_in = NULL;
    free(s_jpg_out); s_jpg_out = NULL;
    free(s_file_chunk); s_file_chunk = NULL;
    free(s_clips); s_clips = NULL;
    s_clip_count = 0;
    free(s_fb); s_fb = NULL;

    s_img_view = NULL;
    s_hud_top = NULL;
    s_hud_bot = NULL;
    s_lbl_info = NULL;
    s_lbl_midi = NULL;
    s_lbl_clip = NULL;
    s_btn_map = NULL;
    for (int i = 0; i < 5; i++) s_btn_modes[i] = NULL;
}

static const app_desc_t s_desc = {
    .id = APP_ID_VJ_CLIPS,
    .title = "VJ Clips (KO2)",
    .subtitle = "Live MIDI animations & hardware MJPEG clips from SD",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_VIDEO,
    .accent_hex = UI_ACCENT_VJ,
    .on_open = vj_clips_open,
    .on_close = vj_clips_close,
};

const app_desc_t *app_vj_clips_desc(void)
{
    return &s_desc;
}
