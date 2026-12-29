#include "app_registry.h"
#include "ui_theme.h"
#include "core/sd_storage.h"
#include "core/wifi_manager.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "app_photo_frame";

#define PF_W            1024
#define PF_H            540
#define PF_PIXELS       (PF_W * PF_H)
#define PF_BYTES        (PF_PIXELS * 2)  /* 1,105,920 B (128B aligned) */
#define PF_MAX_PHOTOS   256
#define PF_MAX_ALBUMS   10
#define PF_MAX_JPG_SZ   (2 * 1024 * 1024)
#define PF_MAX_DEC_SZ   (12 * 1024 * 1024)
#define PF_TRANS_STEPS  12

typedef struct {
    char path[SD_PATH_MAX];
    char name[80];
    uint8_t album_idx;
} pf_photo_t;

typedef enum {
    PF_TRANS_FADE = 0,
    PF_TRANS_WIPE,
    PF_TRANS_CUT,
    PF_TRANS_COUNT
} pf_trans_t;

static const int INTERVAL_SECS[4] = { 5, 10, 30, 60 };
static const char *TRANS_NAMES[PF_TRANS_COUNT] = { "FADE", "WIPE", "CUT" };

/* Shared styles */
static bool s_styles_ready = false;
static lv_style_t s_st_btn;

/* Hardware & PSRAM buffers */
static ppa_client_handle_t s_ppa = NULL;
static uint16_t *s_fb_prev = NULL;
static uint16_t *s_fb_next = NULL;
static uint16_t *s_fb_disp = NULL;
static lv_image_dsc_t s_img_dsc;

/* Photo library in PSRAM */
static pf_photo_t *s_photos = NULL;
static size_t s_photo_count = 0;
static int s_order[PF_MAX_PHOTOS];
static size_t s_order_count = 0;
static int s_cur_pos = 0;

static char s_album_names[PF_MAX_ALBUMS][32];
static char s_album_paths[PF_MAX_ALBUMS][SD_PATH_MAX];
static int s_album_count = 0;
static int s_album_filter = 0; /* 0 = ALL */

/* Slideshow state */
static bool s_playing = true;
static int s_interval_idx = 1; /* 10s default */
static bool s_shuffle = false;
static bool s_fill_mode = true;
static pf_trans_t s_trans_mode = PF_TRANS_FADE;
static bool s_show_clock = true;
static bool s_hud_visible = true;
static bool s_has_frame = false;

static int s_trans_step = 0; /* 0 = idle, 1..PF_TRANS_STEPS = active */
static uint32_t s_last_slide_ms = 0;
static uint32_t s_last_touch_ms = 0;
static uint32_t s_cur_img_w = 0;
static uint32_t s_cur_img_h = 0;

/* LVGL widgets */
static lv_obj_t *s_img_view = NULL;
static lv_obj_t *s_clock_box = NULL;
static lv_obj_t *s_lbl_time = NULL;
static lv_obj_t *s_lbl_date = NULL;
static lv_obj_t *s_hud_bar = NULL;
static lv_obj_t *s_lbl_caption = NULL;
static lv_obj_t *s_btn_play = NULL;
static lv_obj_t *s_btn_intv = NULL;
static lv_obj_t *s_btn_shuf = NULL;
static lv_obj_t *s_btn_fit = NULL;
static lv_obj_t *s_btn_trans = NULL;
static lv_obj_t *s_btn_album = NULL;
static lv_obj_t *s_btn_clock = NULL;
static lv_obj_t *s_empty_box = NULL;
static lv_obj_t *s_lbl_empty = NULL;
static lv_timer_t *s_timer = NULL;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static bool is_jpeg_name(const char *name)
{
    if (!name || name[0] == '.') return false;
    size_t l = strlen(name);
    if (l >= 4 && strcasecmp(name + l - 4, ".jpg") == 0) return true;
    if (l >= 5 && strcasecmp(name + l - 5, ".jpeg") == 0) return true;
    return false;
}

static void init_styles(void)
{
    if (s_styles_ready) return;
    lv_style_init(&s_st_btn);
    lv_style_set_bg_color(&s_st_btn, lv_color_hex(UI_COL_SURFACE_ALT));
    lv_style_set_bg_opa(&s_st_btn, LV_OPA_COVER);
    lv_style_set_border_color(&s_st_btn, lv_color_hex(UI_COL_BORDER));
    lv_style_set_border_width(&s_st_btn, 1);
    lv_style_set_radius(&s_st_btn, 8);
    lv_style_set_pad_all(&s_st_btn, 2);
    lv_style_set_shadow_width(&s_st_btn, 0);
    s_styles_ready = true;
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

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(fg), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(l);
    return b;
}

static void fill_bg(uint16_t *fb)
{
    if (!fb) return;
    const uint16_t bg = 0x0841; /* deep obsidian #08080A */
    for (int i = 0; i < PF_PIXELS; i++) fb[i] = bg;
}

/* -------------------- Hardware JPEG Decode + PPA Aspect-Correct Scale -------------------- */

static void cpu_scale_aspect(const uint16_t *src, uint32_t stride_w, uint32_t sw, uint32_t sh,
                             uint16_t *dst, bool fill_mode)
{
    fill_bg(dst);
    float sx_r = (float)PF_W / (float)sw;
    float sy_r = (float)PF_H / (float)sh;
    float sc = fill_mode ? ((sx_r > sy_r) ? sx_r : sy_r) : ((sx_r < sy_r) ? sx_r : sy_r);

    int32_t dw = (int32_t)roundf((float)sw * sc);
    int32_t dh = (int32_t)roundf((float)sh * sc);
    int32_t ox = (PF_W - dw) / 2;
    int32_t oy = (PF_H - dh) / 2;

    int32_t y0 = (oy < 0) ? 0 : oy;
    int32_t y1 = (oy + dh > PF_H) ? PF_H : (oy + dh);
    int32_t x0 = (ox < 0) ? 0 : ox;
    int32_t x1 = (ox + dw > PF_W) ? PF_W : (ox + dw);

    for (int32_t y = y0; y < y1; y++) {
        uint32_t sy = (uint32_t)(((int64_t)(y - oy) * sh) / dh);
        if (sy >= sh) sy = sh - 1;
        const uint16_t *srow = &src[sy * stride_w];
        uint16_t *drow = &dst[y * PF_W];
        for (int32_t x = x0; x < x1; x++) {
            uint32_t sx = (uint32_t)(((int64_t)(x - ox) * sw) / dw);
            if (sx >= sw) sx = sw - 1;
            drow[x] = srow[sx];
        }
    }
}

static void scale_decoded_to_fb(const uint16_t *src, uint32_t aw, uint32_t ah,
                                uint32_t sw, uint32_t sh, uint16_t *dst, bool fill_mode)
{
    if (!src || !dst || sw == 0 || sh == 0) return;

    bool ppa_ok = false;
    if (s_ppa) {
        fill_bg(dst);
        uint32_t in_ox = 0, in_oy = 0, in_bw = sw, in_bh = sh;
        uint32_t out_ox = 0, out_oy = 0;
        float sc = 1.0f;

        if (fill_mode) {
            float src_ar = (float)sw / (float)sh;
            float dst_ar = (float)PF_W / (float)PF_H;
            if (src_ar > dst_ar) {
                /* Crop left/right */
                in_bw = (uint32_t)floorf((float)sh * dst_ar);
                if (in_bw < 16) in_bw = 16;
                if (in_bw > sw) in_bw = sw;
                in_ox = (sw - in_bw) / 2U;
            } else {
                /* Crop top/bottom */
                in_bh = (uint32_t)floorf((float)sw / dst_ar);
                if (in_bh < 16) in_bh = 16;
                if (in_bh > sh) in_bh = sh;
                in_oy = (sh - in_bh) / 2U;
            }
            float sx = (float)PF_W / (float)in_bw;
            float sy = (float)PF_H / (float)in_bh;
            sc = (sx < sy) ? sx : sy;
        } else {
            float sx = (float)PF_W / (float)sw;
            float sy = (float)PF_H / (float)sh;
            sc = (sx < sy) ? sx : sy;
        }

        /* Quantize down to 1/16 step so PPA hardware never overflows dst bounds */
        float qsc = floorf(sc * 16.0f) / 16.0f;
        if (qsc >= 0.125f && qsc <= 8.0f) {
            uint32_t rw = (uint32_t)floorf((float)in_bw * qsc);
            uint32_t rh = (uint32_t)floorf((float)in_bh * qsc);
            if (rw >= 16 && rh >= 16 && rw <= PF_W && rh <= PF_H) {
                out_ox = (PF_W - rw) / 2U;
                out_oy = (PF_H - rh) / 2U;
                ppa_srm_oper_config_t cfg = {
                    .in.buffer = (const void *)src,
                    .in.pic_w = aw,
                    .in.pic_h = ah,
                    .in.block_w = in_bw,
                    .in.block_h = in_bh,
                    .in.block_offset_x = in_ox,
                    .in.block_offset_y = in_oy,
                    .in.srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    .out.buffer = dst,
                    .out.buffer_size = PF_BYTES,
                    .out.pic_w = PF_W,
                    .out.pic_h = PF_H,
                    .out.block_offset_x = out_ox,
                    .out.block_offset_y = out_oy,
                    .out.srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
                    .scale_x = qsc,
                    .scale_y = qsc,
                    .rgb_swap = false,
                    .byte_swap = false,
                    .mode = PPA_TRANS_MODE_BLOCKING,
                };
                if (ppa_do_scale_rotate_mirror(s_ppa, &cfg) == ESP_OK) {
                    ppa_ok = true;
                }
            }
        }
    }

    if (!ppa_ok) {
        cpu_scale_aspect(src, aw, sw, sh, dst, fill_mode);
    }
}

static bool decode_photo_to_fb(const char *path, uint16_t *dst_fb, uint32_t *out_w, uint32_t *out_h)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 32 || fsz > PF_MAX_JPG_SZ) { fclose(f); return false; }

    jpeg_decoder_handle_t dec = NULL;
    jpeg_decode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 250 };
    if (jpeg_new_decoder_engine(&ecfg, &dec) != ESP_OK) { fclose(f); return false; }

    size_t in_cap = 0, out_cap = 0;
    jpeg_decode_memory_alloc_cfg_t tx = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t rx = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };

    uint8_t *jin = (uint8_t *)jpeg_alloc_decoder_mem((size_t)fsz + 64, &tx, &in_cap);
    if (!jin || fread(jin, 1, (size_t)fsz, f) != (size_t)fsz) {
        fclose(f);
        free(jin);
        jpeg_del_decoder_engine(dec);
        return false;
    }
    fclose(f);

    jpeg_decode_picture_info_t info = { 0 };
    if (jpeg_decoder_get_info(jin, (uint32_t)fsz, &info) != ESP_OK || info.width == 0 || info.height == 0) {
        free(jin);
        jpeg_del_decoder_engine(dec);
        return false;
    }

    uint32_t aw = (info.width + 15U) & ~15U;
    uint32_t ah = (info.height + 15U) & ~15U;
    size_t need = (size_t)aw * (size_t)ah * 2U;
    if (need == 0 || need > PF_MAX_DEC_SZ) {
        free(jin);
        jpeg_del_decoder_engine(dec);
        return false;
    }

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
    bool ok = (jpeg_decoder_process(dec, &dcfg, jin, (uint32_t)fsz, jout, (uint32_t)out_cap, &out_sz) == ESP_OK);
    free(jin);
    jpeg_del_decoder_engine(dec);

    if (ok) {
        scale_decoded_to_fb((const uint16_t *)jout, aw, ah, info.width, info.height, dst_fb, s_fill_mode);
        if (out_w) *out_w = info.width;
        if (out_h) *out_h = info.height;
    }
    free(jout);
    return ok;
}

/* -------------------- Fast RGB565 Crossfade / Wipe Transitions -------------------- */

static void blend_frame_step(int step)
{
    if (!s_fb_prev || !s_fb_next || !s_fb_disp) return;

    if (s_trans_mode == PF_TRANS_CUT || step >= PF_TRANS_STEPS || !s_has_frame) {
        memcpy(s_fb_disp, s_fb_next, PF_BYTES);
        s_trans_step = 0;
        s_has_frame = true;
    } else if (s_trans_mode == PF_TRANS_WIPE) {
        int split_x = (PF_W * step) / PF_TRANS_STEPS;
        if (split_x > PF_W) split_x = PF_W;
        for (int y = 0; y < PF_H; y++) {
            uint16_t *d = &s_fb_disp[y * PF_W];
            const uint16_t *a = &s_fb_next[y * PF_W];
            const uint16_t *b = &s_fb_prev[y * PF_W];
            if (split_x > 0) memcpy(d, a, (size_t)split_x * 2);
            if (split_x < PF_W) memcpy(&d[split_x], &b[split_x], (size_t)(PF_W - split_x) * 2);
            if (split_x >= 2 && split_x < PF_W - 2) {
                d[split_x - 1] = 0xFD20; /* warm amber wipe accent */
                d[split_x]     = 0xFFFF;
            }
        }
    } else {
        /* 5-bit fixed-point RGB565 crossfade (0..32) */
        uint32_t alpha = (uint32_t)((step * 32) / PF_TRANS_STEPS);
        uint32_t inv = 32U - alpha;
        const uint16_t *p0 = s_fb_prev;
        const uint16_t *p1 = s_fb_next;
        uint16_t *dst = s_fb_disp;
        for (int i = 0; i < PF_PIXELS; i++) {
            uint32_t a = p0[i];
            uint32_t b = p1[i];
            uint32_t ag = (a | (a << 16)) & 0x07E0F81FU;
            uint32_t bg = (b | (b << 16)) & 0x07E0F81FU;
            uint32_t m = ((ag * inv + bg * alpha) >> 5) & 0x07E0F81FU;
            dst[i] = (uint16_t)(m | (m >> 16));
        }
    }

    if (s_img_view) lv_obj_invalidate(s_img_view);
}

/* -------------------- Album Scanner & Order Builder -------------------- */

static void scan_dir_jpegs(const char *dir_path, uint8_t album_idx)
{
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s_photo_count < PF_MAX_PHOTOS) {
        if (ent->d_name[0] == '.') continue;
        char full[SD_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0 || S_ISDIR(st.st_mode)) continue;
        if (!is_jpeg_name(ent->d_name)) continue;

        pf_photo_t *p = &s_photos[s_photo_count++];
        snprintf(p->path, sizeof(p->path), "%s", full);
        snprintf(p->name, sizeof(p->name), "%s", ent->d_name);
        p->album_idx = album_idx;
    }
    closedir(d);
}

static void rebuild_order(void)
{
    s_order_count = 0;
    for (size_t i = 0; i < s_photo_count; i++) {
        if (s_album_filter == 0 || s_photos[i].album_idx == (uint8_t)s_album_filter) {
            s_order[s_order_count++] = (int)i;
        }
    }
    if (s_shuffle && s_order_count > 1) {
        uint32_t seed = (uint32_t)(esp_timer_get_time() ^ 0xA5A51234U);
        for (size_t i = s_order_count - 1; i > 0; i--) {
            seed = seed * 1664525U + 1013904223U;
            size_t j = seed % (i + 1);
            int tmp = s_order[i];
            s_order[i] = s_order[j];
            s_order[j] = tmp;
        }
    }
    if (s_cur_pos >= (int)s_order_count) s_cur_pos = 0;
}

static void scan_all_photos(void)
{
    s_photo_count = 0;
    s_album_count = 1;
    snprintf(s_album_names[0], sizeof(s_album_names[0]), "ALL");
    snprintf(s_album_paths[0], sizeof(s_album_paths[0]), "%s", sd_storage_pictures_dir());

    if (!sd_storage_is_mounted() || !s_photos) {
        rebuild_order();
        return;
    }

    /* Album 1: /sdcard/Pictures root */
    snprintf(s_album_names[s_album_count], sizeof(s_album_names[0]), "PICTURES");
    snprintf(s_album_paths[s_album_count], sizeof(s_album_paths[0]), "%s", sd_storage_pictures_dir());
    scan_dir_jpegs(s_album_paths[s_album_count], (uint8_t)s_album_count);
    s_album_count++;

    /* Discover immediate subdirectories under /sdcard/Pictures (AI_Art, Vacation, etc.) */
    DIR *d = opendir(sd_storage_pictures_dir());
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && s_album_count < PF_MAX_ALBUMS) {
            if (ent->d_name[0] == '.') continue;
            char sub[SD_PATH_MAX];
            snprintf(sub, sizeof(sub), "%s/%s", sd_storage_pictures_dir(), ent->d_name);
            struct stat st;
            if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
                snprintf(s_album_names[s_album_count], sizeof(s_album_names[0]), "%.20s", ent->d_name);
                snprintf(s_album_paths[s_album_count], sizeof(s_album_paths[0]), "%s", sub);
                scan_dir_jpegs(sub, (uint8_t)s_album_count);
                s_album_count++;
            }
        }
        closedir(d);
    }

    if (s_album_filter >= s_album_count) s_album_filter = 0;
    rebuild_order();
    ESP_LOGI(TAG, "Scanned %u JPEG photo(s) across %d album(s)", (unsigned)s_photo_count, s_album_count - 1);
}

/* -------------------- Slide Navigation & UI Sync -------------------- */

static void update_hud_labels(void)
{
    if (s_btn_play) {
        lv_label_set_text(lv_obj_get_child(s_btn_play, 0), s_playing ? LV_SYMBOL_PAUSE " PAUSE" : LV_SYMBOL_PLAY " PLAY");
        lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(s_playing ? UI_ACCENT_PHOTO : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_play, 0), lv_color_hex(s_playing ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
    }
    if (s_btn_intv) {
        char ib[12];
        snprintf(ib, sizeof(ib), "%ds", INTERVAL_SECS[s_interval_idx]);
        lv_label_set_text(lv_obj_get_child(s_btn_intv, 0), ib);
    }
    if (s_btn_shuf) {
        lv_obj_set_style_bg_color(s_btn_shuf, lv_color_hex(s_shuffle ? UI_ACCENT_FUZZY : UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_text_color(lv_obj_get_child(s_btn_shuf, 0), lv_color_hex(s_shuffle ? UI_COL_BG : UI_COL_TEXT), LV_PART_MAIN);
    }
    if (s_btn_fit) {
        lv_label_set_text(lv_obj_get_child(s_btn_fit, 0), s_fill_mode ? "FILL" : "FIT");
    }
    if (s_btn_trans) {
        lv_label_set_text(lv_obj_get_child(s_btn_trans, 0), TRANS_NAMES[s_trans_mode]);
    }
    if (s_btn_album) {
        char ab[28];
        snprintf(ab, sizeof(ab), "ALB: %.10s", s_album_names[s_album_filter]);
        lv_label_set_text(lv_obj_get_child(s_btn_album, 0), ab);
    }
    if (s_btn_clock) {
        lv_obj_set_style_border_color(s_btn_clock, lv_color_hex(s_show_clock ? UI_ACCENT_PHOTO : UI_COL_BORDER), LV_PART_MAIN);
    }
    if (s_clock_box) {
        if (s_show_clock && s_order_count > 0) lv_obj_remove_flag(s_clock_box, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_clock_box, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_hud_bar) {
        if (s_hud_visible || s_order_count == 0) lv_obj_remove_flag(s_hud_bar, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_hud_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

static void show_current_photo(bool animate)
{
    if (s_order_count == 0 || !s_fb_next || !s_fb_disp) {
        if (s_empty_box) {
            wifi_mgr_status_t ws = { 0 };
            wifi_manager_get_status(&ws);
            char msg[240];
            snprintf(msg, sizeof(msg),
                     "No JPEG photos found in /Pictures.\n\n"
                     "Upload .jpg photos via:\n"
                     "  • Web Studio: http://%s/\n"
                     "  • Windows Drive: http://%s/dav/Pictures\n"
                     "  • Or generate artwork in AI Art Studio!",
                     ws.ip_str[0] ? ws.ip_str : "<ESP-IP>",
                     ws.ip_str[0] ? ws.ip_str : "<ESP-IP>");
            if (s_lbl_empty) lv_label_set_text(s_lbl_empty, msg);
            lv_obj_remove_flag(s_empty_box, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_lbl_caption) lv_label_set_text(s_lbl_caption, "0 / 0 — No photos in album");
        update_hud_labels();
        return;
    }

    if (s_empty_box) lv_obj_add_flag(s_empty_box, LV_OBJ_FLAG_HIDDEN);

    /* Try up to order_count photos in case one file is corrupt/progressive */
    bool loaded = false;
    int tries = (int)s_order_count;
    if (tries > 8) tries = 8;

    for (int t = 0; t < tries; t++) {
        if (s_cur_pos < 0) s_cur_pos = (int)s_order_count - 1;
        if (s_cur_pos >= (int)s_order_count) s_cur_pos = 0;

        const pf_photo_t *p = &s_photos[s_order[s_cur_pos]];
        if (s_has_frame && s_fb_prev && s_fb_disp) {
            memcpy(s_fb_prev, s_fb_disp, PF_BYTES);
        }
        if (decode_photo_to_fb(p->path, s_fb_next, &s_cur_img_w, &s_cur_img_h)) {
            loaded = true;
            if (s_lbl_caption) {
                char cb[112];
                snprintf(cb, sizeof(cb), "[%d/%u] %.26s  (%ux%u)",
                         s_cur_pos + 1, (unsigned)s_order_count, p->name,
                         (unsigned)s_cur_img_w, (unsigned)s_cur_img_h);
                lv_label_set_text(s_lbl_caption, cb);
            }
            break;
        }
        s_cur_pos = (s_cur_pos + 1) % (int)s_order_count;
    }

    s_last_slide_ms = now_ms();
    if (loaded) {
        if (animate && s_has_frame && s_trans_mode != PF_TRANS_CUT) {
            s_trans_step = 1;
            blend_frame_step(1);
        } else {
            blend_frame_step(PF_TRANS_STEPS);
        }
    }
    update_hud_labels();
}

static void step_slide(int delta)
{
    if (s_order_count == 0) return;
    s_cur_pos = (s_cur_pos + delta + (int)s_order_count) % (int)s_order_count;
    show_current_photo(true);
}

/* -------------------- Event Callbacks -------------------- */

static void on_canvas_click(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    s_last_touch_ms = now_ms();
    if (!indev) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (pt.x < 210) {
        step_slide(-1);
    } else if (pt.x > (PF_W - 210)) {
        step_slide(1);
    } else {
        s_hud_visible = !s_hud_visible;
        update_hud_labels();
    }
}

static void on_prev(lv_event_t *e)  { (void)e; s_last_touch_ms = now_ms(); step_slide(-1); }
static void on_next(lv_event_t *e)  { (void)e; s_last_touch_ms = now_ms(); step_slide(1); }
static void on_play(lv_event_t *e)  { (void)e; s_last_touch_ms = now_ms(); s_playing = !s_playing; s_last_slide_ms = now_ms(); update_hud_labels(); }
static void on_intv(lv_event_t *e)  { (void)e; s_last_touch_ms = now_ms(); s_interval_idx = (s_interval_idx + 1) % 4; s_last_slide_ms = now_ms(); update_hud_labels(); }
static void on_shuf(lv_event_t *e)  { (void)e; s_last_touch_ms = now_ms(); s_shuffle = !s_shuffle; rebuild_order(); s_cur_pos = 0; show_current_photo(true); }
static void on_fit(lv_event_t *e)   { (void)e; s_last_touch_ms = now_ms(); s_fill_mode = !s_fill_mode; show_current_photo(false); }
static void on_trans(lv_event_t *e) { (void)e; s_last_touch_ms = now_ms(); s_trans_mode = (pf_trans_t)((s_trans_mode + 1) % PF_TRANS_COUNT); update_hud_labels(); }
static void on_clock(lv_event_t *e) { (void)e; s_last_touch_ms = now_ms(); s_show_clock = !s_show_clock; update_hud_labels(); }
static void on_album(lv_event_t *e)
{
    (void)e;
    s_last_touch_ms = now_ms();
    if (s_album_count > 1) {
        s_album_filter = (s_album_filter + 1) % s_album_count;
        rebuild_order();
        s_cur_pos = 0;
        show_current_photo(true);
    }
}
static void on_rescan(lv_event_t *e)
{
    (void)e;
    s_last_touch_ms = now_ms();
    scan_all_photos();
    s_cur_pos = 0;
    show_current_photo(false);
}

static void frame_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t now = now_ms();

    /* 1. Step active transition smoothly (~30 FPS) */
    if (s_trans_step > 0) {
        s_trans_step++;
        if (s_trans_step >= PF_TRANS_STEPS) {
            blend_frame_step(PF_TRANS_STEPS);
        } else {
            blend_frame_step(s_trans_step);
        }
        return;
    }

    /* 2. Auto-advance slideshow */
    if (s_playing && s_order_count > 1) {
        uint32_t wait_ms = (uint32_t)INTERVAL_SECS[s_interval_idx] * 1000U;
        if ((now - s_last_slide_ms) >= wait_ms) {
            step_slide(1);
        }
    }

    /* 3. Auto-hide HUD after 9 seconds of hands-off viewing while playing */
    if (s_playing && s_hud_visible && s_order_count > 0 && (now - s_last_touch_ms) > 9000U) {
        s_hud_visible = false;
        update_hud_labels();
    }

    /* 4. Update floating ambient clock once per second */
    static uint32_t s_last_clk_ms = 0;
    if (s_show_clock && s_lbl_time && s_lbl_date && (now - s_last_clk_ms) >= 1000U) {
        s_last_clk_ms = now;
        time_t tv = time(NULL);
        struct tm tmv;
        localtime_r(&tv, &tmv);
        if (tmv.tm_year + 1900 >= 2024) {
            char tb[16], db[32];
            strftime(tb, sizeof(tb), "%H:%M", &tmv);
            strftime(db, sizeof(db), "%a %d %b", &tmv);
            lv_label_set_text(s_lbl_time, tb);
            lv_label_set_text(s_lbl_date, db);
        } else {
            char sb[24];
            snprintf(sb, sizeof(sb), "%d / %u", s_order_count ? (s_cur_pos + 1) : 0, (unsigned)s_order_count);
            lv_label_set_text(s_lbl_time, "FRAME");
            lv_label_set_text(s_lbl_date, sb);
        }
    }
}

/* -------------------- App Lifecycle -------------------- */

static void photo_frame_open(lv_obj_t *parent)
{
    init_styles();
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    ppa_client_config_t pcfg = { .oper_type = PPA_OPERATION_SRM };
    if (ppa_register_client(&pcfg, &s_ppa) != ESP_OK) {
        s_ppa = NULL;
    }

    s_fb_prev = (uint16_t *)heap_caps_aligned_alloc(128, PF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    s_fb_next = (uint16_t *)heap_caps_aligned_alloc(128, PF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    s_fb_disp = (uint16_t *)heap_caps_aligned_alloc(128, PF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    s_photos  = (pf_photo_t *)heap_caps_calloc(PF_MAX_PHOTOS, sizeof(pf_photo_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (s_fb_disp) fill_bg(s_fb_disp);
    s_has_frame = false;
    s_trans_step = 0;
    s_hud_visible = true;
    s_last_touch_ms = now_ms();
    s_last_slide_ms = s_last_touch_ms;

    memset(&s_img_dsc, 0, sizeof(s_img_dsc));
    s_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_img_dsc.header.w = PF_W;
    s_img_dsc.header.h = PF_H;
    s_img_dsc.header.stride = PF_W * 2;
    s_img_dsc.data_size = PF_BYTES;
    s_img_dsc.data = (const uint8_t *)s_fb_disp;

    /* Full-bleed 1024x540 1:1 photo canvas */
    s_img_view = lv_image_create(parent);
    lv_obj_set_pos(s_img_view, 0, 0);
    lv_obj_set_size(s_img_view, PF_W, PF_H);
    lv_obj_add_flag(s_img_view, LV_OBJ_FLAG_CLICKABLE);
    if (s_fb_disp) lv_image_set_src(s_img_view, &s_img_dsc);
    lv_obj_add_event_cb(s_img_view, on_canvas_click, LV_EVENT_CLICKED, NULL);

    /* Floating top-right ambient clock card (opaque dark for zero-overhead DSI redraw) */
    s_clock_box = lv_obj_create(parent);
    lv_obj_remove_flag(s_clock_box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_clock_box, PF_W - 154, 14);
    lv_obj_set_size(s_clock_box, 140, 66);
    lv_obj_set_style_bg_color(s_clock_box, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_clock_box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_clock_box, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_clock_box, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_clock_box, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_clock_box, 6, LV_PART_MAIN);

    s_lbl_time = lv_label_create(s_clock_box);
    lv_label_set_text(s_lbl_time, "--:--");
    lv_obj_align(s_lbl_time, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_text_color(s_lbl_time, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_time, &lv_font_montserrat_26, LV_PART_MAIN);

    s_lbl_date = lv_label_create(s_clock_box);
    lv_label_set_text(s_lbl_date, "KO2 FRAME");
    lv_obj_align(s_lbl_date, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_color(s_lbl_date, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_date, &lv_font_montserrat_12, LV_PART_MAIN);

    /* Empty-state guidance card */
    s_empty_box = lv_obj_create(parent);
    lv_obj_remove_flag(s_empty_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_empty_box, 620, 210);
    lv_obj_align(s_empty_box, LV_ALIGN_CENTER, 0, -24);
    lv_obj_set_style_bg_color(s_empty_box, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_empty_box, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_empty_box, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_empty_box, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_empty_box, 20, LV_PART_MAIN);
    lv_obj_add_flag(s_empty_box, LV_OBJ_FLAG_HIDDEN);

    s_lbl_empty = lv_label_create(s_empty_box);
    lv_obj_set_width(s_lbl_empty, 576);
    lv_label_set_long_mode(s_lbl_empty, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s_lbl_empty, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_empty, &lv_font_montserrat_14, LV_PART_MAIN);

    /* Bottom opaque control HUD */
    s_hud_bar = lv_obj_create(parent);
    lv_obj_remove_flag(s_hud_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_hud_bar, 12, PF_H - 72);
    lv_obj_set_size(s_hud_bar, PF_W - 24, 62);
    lv_obj_set_style_bg_color(s_hud_bar, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_hud_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_hud_bar, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_hud_bar, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_hud_bar, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(s_hud_bar, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(s_hud_bar, 4, LV_PART_MAIN);

    s_lbl_caption = lv_label_create(s_hud_bar);
    lv_obj_set_pos(s_lbl_caption, 2, 0);
    lv_obj_set_width(s_lbl_caption, 970);
    lv_label_set_long_mode(s_lbl_caption, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_caption, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_caption, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(s_lbl_caption, "Scanning /Pictures...");

    int bx = 0;
    const int by = 18;
    lv_obj_t *b;
    b = make_btn(s_hud_bar, LV_SYMBOL_PREV, 48, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_prev, NULL);
    lv_obj_set_pos(b, bx, by); bx += 54;
    s_btn_play = make_btn(s_hud_bar, LV_SYMBOL_PAUSE " PAUSE", 86, 34, UI_ACCENT_PHOTO, UI_ACCENT_PHOTO, UI_COL_BG, on_play, NULL);
    lv_obj_set_pos(s_btn_play, bx, by); bx += 92;
    b = make_btn(s_hud_bar, LV_SYMBOL_NEXT, 48, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_next, NULL);
    lv_obj_set_pos(b, bx, by); bx += 62;

    s_btn_intv = make_btn(s_hud_bar, "10s", 52, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_intv, NULL);
    lv_obj_set_pos(s_btn_intv, bx, by); bx += 58;
    s_btn_shuf = make_btn(s_hud_bar, "SHUF", 58, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_shuf, NULL);
    lv_obj_set_pos(s_btn_shuf, bx, by); bx += 64;
    s_btn_fit = make_btn(s_hud_bar, "FILL", 54, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_fit, NULL);
    lv_obj_set_pos(s_btn_fit, bx, by); bx += 60;
    s_btn_trans = make_btn(s_hud_bar, "FADE", 60, 34, UI_COL_SURFACE_ALT, UI_COL_BORDER, UI_COL_TEXT, on_trans, NULL);
    lv_obj_set_pos(s_btn_trans, bx, by); bx += 66;
    s_btn_album = make_btn(s_hud_bar, "ALB: ALL", 126, 34, UI_COL_SURFACE_ALT, UI_ACCENT_PHOTO, UI_ACCENT_PHOTO, on_album, NULL);
    lv_obj_set_pos(s_btn_album, bx, by); bx += 132;
    s_btn_clock = make_btn(s_hud_bar, "CLOCK", 64, 34, UI_COL_SURFACE_ALT, UI_ACCENT_PHOTO, UI_COL_TEXT, on_clock, NULL);
    lv_obj_set_pos(s_btn_clock, bx, by); bx += 70;
    b = make_btn(s_hud_bar, LV_SYMBOL_REFRESH " RESCAN", 94, 34, UI_COL_SURFACE_ALT, UI_ACCENT_SETUP, UI_ACCENT_SETUP, on_rescan, NULL);
    lv_obj_set_pos(b, bx, by);

    lv_obj_t *hint = lv_label_create(s_hud_bar);
    lv_label_set_text(hint, "Tap center: Hide HUD");
    lv_obj_set_pos(hint, 822, 26);
    lv_obj_set_style_text_color(hint, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, LV_PART_MAIN);

    scan_all_photos();
    show_current_photo(false);

    s_timer = lv_timer_create(frame_timer_cb, 33, NULL);
}

static void photo_frame_close(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (s_ppa) { ppa_unregister_client(s_ppa); s_ppa = NULL; }

    free(s_fb_prev); s_fb_prev = NULL;
    free(s_fb_next); s_fb_next = NULL;
    free(s_fb_disp); s_fb_disp = NULL;
    free(s_photos);  s_photos = NULL;
    s_photo_count = 0;
    s_order_count = 0;
    s_has_frame = false;

    s_img_view = s_clock_box = s_lbl_time = s_lbl_date = NULL;
    s_hud_bar = s_lbl_caption = s_btn_play = s_btn_intv = NULL;
    s_btn_shuf = s_btn_fit = s_btn_trans = s_btn_album = s_btn_clock = NULL;
    s_empty_box = s_lbl_empty = NULL;
}

static const app_desc_t s_desc = {
    .id = APP_ID_PHOTO_FRAME,
    .title = "Photo Frame",
    .subtitle = "HW JPEG slideshow, PPA crossfade & ambient clock",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_IMAGE,
    .accent_hex = UI_ACCENT_PHOTO,
    .on_open = photo_frame_open,
    .on_close = photo_frame_close,
};

const app_desc_t *app_photo_frame_desc(void)
{
    return &s_desc;
}
