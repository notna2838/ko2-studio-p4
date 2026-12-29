#include "app_registry.h"
#include "ui_theme.h"
#include "core/sd_storage.h"
#include "core/ko2_sequencer.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "driver/jpeg_decode.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#define EXP_MAX_ITEMS 128

static char s_cur_dir[SD_PATH_MAX] = "/sdcard";
static sd_file_entry_t *s_entries = NULL;
static size_t s_entry_count = 0;

static lv_obj_t *s_lbl_path = NULL;
static lv_obj_t *s_lbl_space = NULL;
static lv_obj_t *s_list_box = NULL;
static lv_obj_t *s_preview_box = NULL;
static lv_obj_t *s_lbl_prev_hdr = NULL;
static lv_obj_t *s_lbl_prev_body = NULL;
static lv_obj_t *s_ta_note = NULL;
static lv_obj_t *s_btn_save_note = NULL;
static lv_obj_t *s_btn_open_app = NULL;
static lv_obj_t *s_btn_delete = NULL;
static lv_obj_t *s_img_preview = NULL;
static lv_obj_t *s_kb = NULL;
static lv_obj_t *s_ta_newdir = NULL;
static lv_obj_t *s_modal_newdir = NULL;
static lv_obj_t *s_modal_fmt = NULL;

static char s_selected_path[SD_PATH_MAX] = { 0 };
static bool s_selected_is_note = false;
static int s_selected_app_target = 0; /* 1=KO2 LIVE, 2=VJ CLIPS */

/* Hardware JPEG preview buffer */
static uint16_t *s_jpg_fb = NULL;
static lv_image_dsc_t s_jpg_dsc;

static void refresh_list(void);

static bool ends_with_ci(const char *s, const char *suf)
{
    size_t sl = strlen(s), fl = strlen(suf);
    return (sl >= fl && strcasecmp(s + sl - fl, suf) == 0);
}

static void free_jpg_preview(void)
{
    if (s_img_preview) {
        lv_obj_add_flag(s_img_preview, LV_OBJ_FLAG_HIDDEN);
    }
    free(s_jpg_fb);
    s_jpg_fb = NULL;
}

static bool load_jpg_preview(const char *path)
{
    free_jpg_preview();
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 384 * 1024) { fclose(f); return false; }

    jpeg_decoder_handle_t dec = NULL;
    jpeg_decode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 120 };
    if (jpeg_new_decoder_engine(&ecfg, &dec) != ESP_OK) { fclose(f); return false; }

    size_t in_cap = 0, out_cap = 0;
    jpeg_decode_memory_alloc_cfg_t tx = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t rx = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    uint8_t *in_buf = jpeg_alloc_decoder_mem((size_t)fsz, &tx, &in_cap);
    if (!in_buf || fread(in_buf, 1, (size_t)fsz, f) != (size_t)fsz) {
        fclose(f); free(in_buf); jpeg_del_decoder_engine(dec); return false;
    }
    fclose(f);

    jpeg_decode_picture_info_t info = { 0 };
    if (jpeg_decoder_get_info(in_buf, (uint32_t)fsz, &info) != ESP_OK) {
        free(in_buf); jpeg_del_decoder_engine(dec); return false;
    }

    uint32_t aw = (info.width + 15U) & ~15U;
    uint32_t ah = (info.height + 15U) & ~15U;
    uint8_t *out_buf = jpeg_alloc_decoder_mem(aw * ah * 2U, &rx, &out_cap);
    if (!out_buf) {
        free(in_buf); jpeg_del_decoder_engine(dec); return false;
    }

    jpeg_decode_cfg_t dcfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t out_sz = 0;
    bool ok = (jpeg_decoder_process(dec, &dcfg, in_buf, (uint32_t)fsz, out_buf, (uint32_t)out_cap, &out_sz) == ESP_OK);
    free(in_buf);
    jpeg_del_decoder_engine(dec);
    if (!ok) { free(out_buf); return false; }

    /* Scale down cleanly to 320x200 thumbnail for preview pane */
    const uint32_t pw = 320, ph = 200;
    s_jpg_fb = heap_caps_malloc(pw * ph * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_jpg_fb) { free(out_buf); return false; }
    const uint16_t *src = (const uint16_t *)out_buf;
    for (uint32_t y = 0; y < ph; y++) {
        uint32_t sy = (y * info.height) / ph;
        for (uint32_t x = 0; x < pw; x++) {
            uint32_t sx = (x * info.width) / pw;
            s_jpg_fb[y * pw + x] = src[sy * aw + sx];
        }
    }
    free(out_buf);

    memset(&s_jpg_dsc, 0, sizeof(s_jpg_dsc));
    s_jpg_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_jpg_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_jpg_dsc.header.w = pw;
    s_jpg_dsc.header.h = ph;
    s_jpg_dsc.header.stride = pw * 2;
    s_jpg_dsc.data_size = pw * ph * 2;
    s_jpg_dsc.data = (const uint8_t *)s_jpg_fb;

    if (s_img_preview) {
        lv_image_set_src(s_img_preview, &s_jpg_dsc);
        lv_obj_remove_flag(s_img_preview, LV_OBJ_FLAG_HIDDEN);
    }
    return true;
}

static void show_file_preview(const sd_file_entry_t *e)
{
    free_jpg_preview();
    s_selected_is_note = false;
    s_selected_app_target = 0;
    snprintf(s_selected_path, sizeof(s_selected_path), "%s", e->path);

    if (s_ta_note) lv_obj_add_flag(s_ta_note, LV_OBJ_FLAG_HIDDEN);
    if (s_btn_save_note) lv_obj_add_flag(s_btn_save_note, LV_OBJ_FLAG_HIDDEN);
    if (s_btn_open_app) lv_obj_add_flag(s_btn_open_app, LV_OBJ_FLAG_HIDDEN);
    if (s_btn_delete) lv_obj_remove_flag(s_btn_delete, LV_OBJ_FLAG_HIDDEN);
    if (s_lbl_prev_body) lv_obj_remove_flag(s_lbl_prev_body, LV_OBJ_FLAG_HIDDEN);

    if (s_lbl_prev_hdr) lv_label_set_text(s_lbl_prev_hdr, e->name);

    char info[320];
    if (ends_with_ci(e->name, ".pak") || ends_with_ci(e->name, ".ppak")) {
        snprintf(info, sizeof(info),
                 "Type: EP-133 K.O. II Archive\nSize: %.2f MB\nPath: %s\n\nTap OPEN IN KO2 // LIVE to load, edit, compose, or send to KO2 hardware!",
                 (float)e->size_bytes / (1024.0f * 1024.0f), e->path);
        lv_label_set_text(s_lbl_prev_body, info);
        s_selected_app_target = 1;
        lv_label_set_text(lv_obj_get_child(s_btn_open_app, 0), LV_SYMBOL_PLAY " OPEN IN KO2 // LIVE");
        lv_obj_remove_flag(s_btn_open_app, LV_OBJ_FLAG_HIDDEN);
    } else if (ends_with_ci(e->name, ".mjpeg") || ends_with_ci(e->name, ".mjpg") || ends_with_ci(e->name, ".avi")) {
        snprintf(info, sizeof(info),
                 "Type: Hardware MJPEG Video Clip\nSize: %.2f MB\n\nTap PLAY IN VJ CLIPS to launch live MIDI-reactive playback!",
                 (float)e->size_bytes / (1024.0f * 1024.0f));
        lv_label_set_text(s_lbl_prev_body, info);
        s_selected_app_target = 2;
        lv_label_set_text(lv_obj_get_child(s_btn_open_app, 0), LV_SYMBOL_VIDEO " PLAY IN VJ CLIPS");
        lv_obj_remove_flag(s_btn_open_app, LV_OBJ_FLAG_HIDDEN);
    } else if (ends_with_ci(e->name, ".jpg") || ends_with_ci(e->name, ".jpeg")) {
        if (load_jpg_preview(e->path)) {
            snprintf(info, sizeof(info), "JPEG Image (%.1f KB) - HW Decoded", (float)e->size_bytes / 1024.0f);
        } else {
            snprintf(info, sizeof(info), "JPEG Image (%.1f KB)\n(Preview supports <= 384 KB baseline JPEG)", (float)e->size_bytes / 1024.0f);
        }
        lv_label_set_text(s_lbl_prev_body, info);
    } else if (ends_with_ci(e->name, ".txt") || ends_with_ci(e->name, ".md")) {
        s_selected_is_note = true;
        char *txt = calloc(1, 2049);
        if (txt) {
            FILE *f = fopen(e->path, "rb");
            if (f) {
                size_t r = fread(txt, 1, 2048, f);
                txt[r] = '\0';
                fclose(f);
            }
            lv_textarea_set_text(s_ta_note, txt);
            free(txt);
        }
        lv_obj_add_flag(s_lbl_prev_body, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ta_note, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_save_note, LV_OBJ_FLAG_HIDDEN);
    } else if (ends_with_ci(e->name, ".wav")) {
        uint32_t sr = 0, data_sz = 0;
        uint16_t ch = 0, bits = 0;
        FILE *f = fopen(e->path, "rb");
        if (f) {
            uint8_t hdr[44] = { 0 };
            if (fread(hdr, 1, 44, f) == 44 && memcmp(hdr, "RIFF", 4) == 0) {
                ch = (uint16_t)(hdr[22] | (hdr[23] << 8));
                sr = (uint32_t)hdr[24] | ((uint32_t)hdr[25] << 8) | ((uint32_t)hdr[26] << 16) | ((uint32_t)hdr[27] << 24);
                bits = (uint16_t)(hdr[34] | (hdr[35] << 8));
                data_sz = (e->size_bytes > 44) ? (e->size_bytes - 44) : 0;
            }
            fclose(f);
        }
        float dur = (sr > 0 && ch > 0 && bits > 0) ? ((float)data_sz / (float)(sr * ch * (bits / 8))) : 0.0f;
        snprintf(info, sizeof(info),
                 "Type: PCM WAV Audio Sample\nSize: %.1f KB\nFormat: %" PRIu32 " Hz, %u-bit, %u ch\nDuration: %.2f sec\n\nReady in /KO2/samples library!",
                 (float)e->size_bytes / 1024.0f, sr, (unsigned)bits, (unsigned)ch, dur);
        lv_label_set_text(s_lbl_prev_body, info);
    } else {
        snprintf(info, sizeof(info), "File: %s\nSize: %.1f KB\nPath: %s",
                 e->name, (float)e->size_bytes / 1024.0f, e->path);
        lv_label_set_text(s_lbl_prev_body, info);
    }
}

static void on_item_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || (size_t)idx >= s_entry_count) return;
    if (s_entries[idx].is_dir) {
        snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", s_entries[idx].path);
        refresh_list();
    } else {
        show_file_preview(&s_entries[idx]);
    }
}

static void refresh_list(void)
{
    if (!s_list_box) return;
    lv_obj_clean(s_list_box);

    uint32_t tot = 0, fre = 0;
    if (sd_storage_is_mounted()) {
        sd_storage_get_space_mb(&tot, &fre);
        if (s_lbl_space) {
            char sb[64];
            snprintf(sb, sizeof(sb), "SD: %.1f GB free\n%.1f GB total",
                     (float)fre / 1024.0f, (float)tot / 1024.0f);
            lv_label_set_text(s_lbl_space, sb);
        }
    } else {
        if (s_lbl_space) lv_label_set_text(s_lbl_space, "SD: NOT MOUNTED\nTap FORMAT FAT32");
    }

    if (s_lbl_path) {
        const char *mp = sd_storage_mount_point();
        const char *rel = (strncmp(s_cur_dir, mp, strlen(mp)) == 0) ? s_cur_dir + strlen(mp) : s_cur_dir;
        lv_label_set_text(s_lbl_path, (rel[0] == '\0') ? "/" : rel);
    }

    if (!sd_storage_is_mounted()) {
        lv_obj_t *l = lv_label_create(s_list_box);
        lv_label_set_text(l, "microSD card not formatted or not inserted.\nTap FORMAT FAT32 on the left to format your fresh SD card!");
        lv_obj_set_style_text_color(l, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
        return;
    }

    s_entry_count = sd_storage_list_dir(s_cur_dir, s_entries, EXP_MAX_ITEMS);
    if (s_entry_count == 0) {
        lv_obj_t *l = lv_label_create(s_list_box);
        lv_label_set_text(l, "(Empty folder - upload via Wi-Fi Web Explorer or tap + FOLDER)");
        lv_obj_set_style_text_color(l, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
        return;
    }

    for (size_t i = 0; i < s_entry_count; i++) {
        const sd_file_entry_t *it = &s_entries[i];
        lv_obj_t *btn = lv_button_create(s_list_box);
        lv_obj_set_size(btn, 418, 40);
        lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
        lv_obj_set_style_border_color(btn, lv_color_hex(it->is_dir ? UI_ACCENT_PHOTO : UI_COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_border_width(btn, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(btn, 8, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(btn, 10, LV_PART_MAIN);
        lv_obj_add_event_cb(btn, on_item_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        const char *ic = it->is_dir ? LV_SYMBOL_DIRECTORY :
                         (ends_with_ci(it->name, ".wav") || ends_with_ci(it->name, ".mp3")) ? LV_SYMBOL_AUDIO :
                         (ends_with_ci(it->name, ".mjpeg") || ends_with_ci(it->name, ".avi")) ? LV_SYMBOL_VIDEO :
                         (ends_with_ci(it->name, ".jpg") || ends_with_ci(it->name, ".jpeg")) ? LV_SYMBOL_IMAGE :
                         LV_SYMBOL_FILE;

        lv_obj_t *lbl = lv_label_create(btn);
        char row[160];
        if (it->is_dir) {
            snprintf(row, sizeof(row), "%s  %s/", ic, it->name);
        } else if (it->size_bytes >= 1024U * 1024U) {
            snprintf(row, sizeof(row), "%s  %s  (%.1f MB)", ic, it->name, (float)it->size_bytes / (1024.0f * 1024.0f));
        } else {
            snprintf(row, sizeof(row), "%s  %s  (%.0f KB)", ic, it->name, (float)it->size_bytes / 1024.0f);
        }
        lv_label_set_text(lbl, row);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lbl, 396);
        lv_obj_set_style_text_color(lbl, lv_color_hex(it->is_dir ? UI_ACCENT_PHOTO : UI_COL_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
    }
}

static void on_shortcut_click(lv_event_t *e)
{
    const char *dir = (const char *)lv_event_get_user_data(e);
    if (dir && dir[0]) {
        snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", dir);
        refresh_list();
    }
}

static void on_up_click(lv_event_t *e)
{
    (void)e;
    const char *mp = sd_storage_mount_point();
    if (strcmp(s_cur_dir, mp) == 0) return;
    char *slash = strrchr(s_cur_dir, '/');
    if (slash && slash > s_cur_dir + strlen(mp) - 1) {
        *slash = '\0';
        if (strlen(s_cur_dir) < strlen(mp)) snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", mp);
    } else {
        snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", mp);
    }
    refresh_list();
}

static void on_refresh_click(lv_event_t *e) { (void)e; refresh_list(); }

static void on_open_app_click(lv_event_t *e)
{
    (void)e;
    if (s_selected_app_target == 1) {
        ko2_seq_rescan_setlist();
        app_manager_open(APP_ID_KO2_LIVE);
    } else if (s_selected_app_target == 2) {
        app_manager_open(APP_ID_VJ_CLIPS);
    }
}

static void on_save_note_click(lv_event_t *e)
{
    (void)e;
    if (!s_selected_is_note || !s_selected_path[0] || !s_ta_note) return;
    FILE *f = fopen(s_selected_path, "wb");
    if (f) {
        const char *txt = lv_textarea_get_text(s_ta_note);
        fwrite(txt, 1, strlen(txt), f);
        fclose(f);
    }
    if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
}

static void on_delete_click(lv_event_t *e)
{
    (void)e;
    if (!s_selected_path[0]) return;
    sd_storage_delete(s_selected_path);
    s_selected_path[0] = '\0';
    free_jpg_preview();
    if (s_lbl_prev_hdr) lv_label_set_text(s_lbl_prev_hdr, "Deleted");
    if (s_lbl_prev_body) lv_label_set_text(s_lbl_prev_body, "Select a file or folder.");
    if (s_btn_delete) lv_obj_add_flag(s_btn_delete, LV_OBJ_FLAG_HIDDEN);
    if (s_btn_open_app) lv_obj_add_flag(s_btn_open_app, LV_OBJ_FLAG_HIDDEN);
    refresh_list();
}

static void on_newdir_open(lv_event_t *e)
{
    (void)e;
    if (s_modal_newdir && s_ta_newdir && s_kb) {
        lv_textarea_set_text(s_ta_newdir, "");
        lv_obj_remove_flag(s_modal_newdir, LV_OBJ_FLAG_HIDDEN);
        lv_keyboard_set_textarea(s_kb, s_ta_newdir);
        lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_newdir_create(lv_event_t *e)
{
    (void)e;
    if (s_ta_newdir) {
        const char *nm = lv_textarea_get_text(s_ta_newdir);
        if (nm && nm[0]) {
            char full[SD_PATH_MAX];
            snprintf(full, sizeof(full), "%s/%s", s_cur_dir, nm);
            sd_storage_mkdir_p(full);
        }
    }
    if (s_modal_newdir) lv_obj_add_flag(s_modal_newdir, LV_OBJ_FLAG_HIDDEN);
    if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    refresh_list();
}

static void on_newdir_cancel(lv_event_t *e)
{
    (void)e;
    if (s_modal_newdir) lv_obj_add_flag(s_modal_newdir, LV_OBJ_FLAG_HIDDEN);
    if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
}

static void on_fmt_open(lv_event_t *e) { (void)e; if (s_modal_fmt) lv_obj_remove_flag(s_modal_fmt, LV_OBJ_FLAG_HIDDEN); }
static void on_fmt_cancel(lv_event_t *e) { (void)e; if (s_modal_fmt) lv_obj_add_flag(s_modal_fmt, LV_OBJ_FLAG_HIDDEN); }
static void on_fmt_confirm(lv_event_t *e)
{
    (void)e;
    if (s_modal_fmt) lv_obj_add_flag(s_modal_fmt, LV_OBJ_FLAG_HIDDEN);
    sd_storage_format_fat32();
    snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", sd_storage_mount_point());
    refresh_list();
}

static void on_ta_note_click(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_FOCUSED && s_kb && s_ta_note) {
        lv_keyboard_set_textarea(s_kb, s_ta_note);
        lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_kb_evt(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY || c == LV_EVENT_CANCEL) {
        if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *mk_btn(lv_obj_t *p, const char *txt, int w, int h, uint32_t border, uint32_t txt_c,
                        lv_event_cb_t cb, void *udata)
{
    lv_obj_t *b = lv_button_create(p);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(UI_COL_SURFACE_ALT), LV_PART_MAIN);
    lv_obj_set_style_border_color(b, lv_color_hex(border), LV_PART_MAIN);
    lv_obj_set_style_border_width(b, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(b, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(b, 2, LV_PART_MAIN);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, udata);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(txt_c), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(l);
    return b;
}

static void file_explorer_open(lv_obj_t *parent)
{
    lv_obj_set_layout(parent, LV_LAYOUT_NONE);

    s_entries = heap_caps_calloc(EXP_MAX_ITEMS, sizeof(sd_file_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_entries) s_entries = calloc(EXP_MAX_ITEMS, sizeof(sd_file_entry_t));
    snprintf(s_cur_dir, sizeof(s_cur_dir), "%s", sd_storage_mount_point());

    /* ===== LEFT SIDEBAR: QUICK FOLDERS (184 x 524) ===== */
    lv_obj_t *side = lv_obj_create(parent);
    lv_obj_remove_flag(side, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(side, 8, 8);
    lv_obj_set_size(side, 184, 524);
    lv_obj_set_style_bg_color(side, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(side, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(side, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(side, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(side, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(side, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(side, 6, LV_PART_MAIN);

    mk_btn(side, LV_SYMBOL_SD_CARD "  SD ROOT", 162, 34, UI_COL_BORDER, UI_COL_TEXT, on_shortcut_click, (void *)sd_storage_mount_point());
    mk_btn(side, LV_SYMBOL_AUDIO "  KO2", 162, 34, UI_ACCENT_VJ, UI_ACCENT_VJ, on_shortcut_click, (void *)sd_storage_ko2_dir());
    mk_btn(side, "  - KO2 Packs", 162, 30, UI_COL_BORDER, UI_COL_TEXT, on_shortcut_click, (void *)sd_storage_packs_dir());
    mk_btn(side, "  - KO2 Backups", 162, 30, UI_COL_BORDER, UI_COL_TEXT, on_shortcut_click, (void *)sd_storage_backups_dir());
    mk_btn(side, "  - KO2 Samples", 162, 30, UI_COL_BORDER, UI_COL_TEXT, on_shortcut_click, (void *)sd_storage_samples_dir());
    mk_btn(side, LV_SYMBOL_IMAGE "  Pictures", 162, 34, UI_ACCENT_PHOTO, UI_ACCENT_PHOTO, on_shortcut_click, (void *)sd_storage_pictures_dir());
    mk_btn(side, LV_SYMBOL_VIDEO "  Videos", 162, 34, UI_ACCENT_WAVE, UI_ACCENT_WAVE, on_shortcut_click, (void *)sd_storage_videos_dir());
    mk_btn(side, LV_SYMBOL_EDIT "  Notes", 162, 34, UI_ACCENT_FUZZY, UI_ACCENT_FUZZY, on_shortcut_click, (void *)sd_storage_notes_dir());
    mk_btn(side, LV_SYMBOL_PLAY "  Music", 162, 34, UI_ACCENT_JELLYFIN, UI_ACCENT_JELLYFIN, on_shortcut_click, (void *)sd_storage_music_dir());

    s_lbl_space = lv_label_create(side);
    lv_label_set_text(s_lbl_space, "SD: --");
    lv_obj_set_style_text_color(s_lbl_space, lv_color_hex(UI_COL_TEXT_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_space, &lv_font_montserrat_12, LV_PART_MAIN);

    mk_btn(side, LV_SYMBOL_WARNING " FORMAT FAT32", 162, 36, 0xD32F2F, 0xFF8A80, on_fmt_open, NULL);

    /* ===== CENTER PANE: FILE & FOLDER LIST (450 x 524) ===== */
    lv_obj_t *mid = lv_obj_create(parent);
    lv_obj_remove_flag(mid, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(mid, 200, 8);
    lv_obj_set_size(mid, 450, 524);
    lv_obj_set_style_bg_color(mid, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(mid, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(mid, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(mid, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(mid, 10, LV_PART_MAIN);

    lv_obj_t *bar = lv_obj_create(mid);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, 428, 36);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bar, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    mk_btn(bar, LV_SYMBOL_UP " UP", 64, 32, UI_COL_BORDER, UI_COL_TEXT, on_up_click, NULL);
    s_lbl_path = lv_label_create(bar);
    lv_label_set_text(s_lbl_path, "/");
    lv_label_set_long_mode(s_lbl_path, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(s_lbl_path, 198);
    lv_obj_set_style_text_color(s_lbl_path, lv_color_hex(UI_ACCENT_FUZZY), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_path, &lv_font_montserrat_12, LV_PART_MAIN);
    mk_btn(bar, "+ DIR", 68, 32, UI_ACCENT_SETUP, UI_ACCENT_SETUP, on_newdir_open, NULL);
    mk_btn(bar, LV_SYMBOL_REFRESH, 38, 32, UI_COL_BORDER, UI_COL_TEXT, on_refresh_click, NULL);

    s_list_box = lv_obj_create(mid);
    lv_obj_set_pos(s_list_box, 0, 44);
    lv_obj_set_size(s_list_box, 428, 458);
    lv_obj_set_style_bg_opa(s_list_box, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_list_box, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_list_box, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_list_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list_box, 6, LV_PART_MAIN);

    /* ===== RIGHT PANE: INSPECTOR / PREVIEW / NOTE EDITOR (358 x 524) ===== */
    s_preview_box = lv_obj_create(parent);
    lv_obj_remove_flag(s_preview_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_preview_box, 658, 8);
    lv_obj_set_size(s_preview_box, 358, 524);
    lv_obj_set_style_bg_color(s_preview_box, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_preview_box, lv_color_hex(UI_COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_preview_box, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(s_preview_box, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_preview_box, 14, LV_PART_MAIN);

    s_lbl_prev_hdr = lv_label_create(s_preview_box);
    lv_label_set_text(s_lbl_prev_hdr, "FILE INSPECTOR");
    lv_label_set_long_mode(s_lbl_prev_hdr, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(s_lbl_prev_hdr, 328);
    lv_obj_set_pos(s_lbl_prev_hdr, 0, 0);
    lv_obj_set_style_text_color(s_lbl_prev_hdr, lv_color_hex(UI_ACCENT_PHOTO), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_prev_hdr, &lv_font_montserrat_16, LV_PART_MAIN);

    s_img_preview = lv_image_create(s_preview_box);
    lv_obj_set_pos(s_img_preview, 4, 34);
    lv_obj_add_flag(s_img_preview, LV_OBJ_FLAG_HIDDEN);

    s_lbl_prev_body = lv_label_create(s_preview_box);
    lv_label_set_text(s_lbl_prev_body, "Select any file on the left to inspect:\n\n- .pak / .ppak -> Launch KO2 // LIVE\n- .mjpeg / .avi -> Play in VJ Clips\n- .jpg -> Hardware JPEG preview\n- .txt / .md -> View & edit Notes\n- .wav -> Inspect sample info");
    lv_label_set_long_mode(s_lbl_prev_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_lbl_prev_body, 328);
    lv_obj_set_pos(s_lbl_prev_body, 0, 244);
    lv_obj_set_style_text_color(s_lbl_prev_body, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_lbl_prev_body, &lv_font_montserrat_14, LV_PART_MAIN);

    s_ta_note = lv_textarea_create(s_preview_box);
    lv_obj_set_pos(s_ta_note, 0, 34);
    lv_obj_set_size(s_ta_note, 328, 380);
    lv_obj_add_flag(s_ta_note, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_ta_note, on_ta_note_click, LV_EVENT_ALL, NULL);

    s_btn_open_app = mk_btn(s_preview_box, LV_SYMBOL_PLAY " OPEN", 210, 44, UI_ACCENT_VJ, UI_ACCENT_VJ, on_open_app_click, NULL);
    lv_obj_align(s_btn_open_app, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_flag(s_btn_open_app, LV_OBJ_FLAG_HIDDEN);

    s_btn_save_note = mk_btn(s_preview_box, LV_SYMBOL_SAVE " SAVE NOTE", 180, 44, UI_ACCENT_SETUP, UI_ACCENT_SETUP, on_save_note_click, NULL);
    lv_obj_align(s_btn_save_note, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_flag(s_btn_save_note, LV_OBJ_FLAG_HIDDEN);

    s_btn_delete = mk_btn(s_preview_box, LV_SYMBOL_TRASH " DEL", 94, 44, 0xD32F2F, 0xFF8A80, on_delete_click, NULL);
    lv_obj_align(s_btn_delete, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_add_flag(s_btn_delete, LV_OBJ_FLAG_HIDDEN);

    /* Modal: New Folder */
    s_modal_newdir = lv_obj_create(parent);
    lv_obj_set_size(s_modal_newdir, 440, 170);
    lv_obj_align(s_modal_newdir, LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_set_style_bg_color(s_modal_newdir, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_modal_newdir, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_modal_newdir, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(s_modal_newdir, 14, LV_PART_MAIN);
    lv_obj_add_flag(s_modal_newdir, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *nl = lv_label_create(s_modal_newdir);
    lv_label_set_text(nl, "CREATE NEW FOLDER");
    lv_obj_set_pos(nl, 0, 0);
    lv_obj_set_style_text_color(nl, lv_color_hex(UI_ACCENT_SETUP), LV_PART_MAIN);

    s_ta_newdir = lv_textarea_create(s_modal_newdir);
    lv_textarea_set_one_line(s_ta_newdir, true);
    lv_textarea_set_placeholder_text(s_ta_newdir, "Folder name...");
    lv_obj_set_pos(s_ta_newdir, 0, 32);
    lv_obj_set_size(s_ta_newdir, 404, 42);

    lv_obj_t *b_nc = mk_btn(s_modal_newdir, "CREATE", 180, 40, UI_ACCENT_SETUP, UI_ACCENT_SETUP, on_newdir_create, NULL);
    lv_obj_align(b_nc, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_t *b_nx = mk_btn(s_modal_newdir, "CANCEL", 180, 40, UI_COL_BORDER, UI_COL_TEXT, on_newdir_cancel, NULL);
    lv_obj_align(b_nx, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    /* Modal: Confirm Format FAT32 */
    s_modal_fmt = lv_obj_create(parent);
    lv_obj_set_size(s_modal_fmt, 480, 190);
    lv_obj_center(s_modal_fmt);
    lv_obj_set_style_bg_color(s_modal_fmt, lv_color_hex(UI_COL_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_modal_fmt, lv_color_hex(0xD32F2F), LV_PART_MAIN);
    lv_obj_set_style_border_width(s_modal_fmt, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(s_modal_fmt, 14, LV_PART_MAIN);
    lv_obj_add_flag(s_modal_fmt, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *fl = lv_label_create(s_modal_fmt);
    lv_label_set_text(fl, "FORMAT microSD CARD TO FAT32?\n\nThis erases the SD card and creates:\n/KO2 (packs, backups, samples, vj), /Pictures, /Videos, /Notes, /Music");
    lv_label_set_long_mode(fl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(fl, 444);
    lv_obj_set_style_text_color(fl, lv_color_hex(UI_COL_TEXT), LV_PART_MAIN);

    lv_obj_t *b_fy = mk_btn(s_modal_fmt, "YES, FORMAT FAT32", 200, 44, 0xD32F2F, 0xFF8A80, on_fmt_confirm, NULL);
    lv_obj_align(b_fy, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_t *b_fn = mk_btn(s_modal_fmt, "CANCEL", 160, 44, UI_COL_BORDER, UI_COL_TEXT, on_fmt_cancel, NULL);
    lv_obj_align(b_fn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    /* Shared Keyboard */
    s_kb = lv_keyboard_create(parent);
    lv_obj_set_size(s_kb, UI_SCREEN_WIDTH, 220);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb, on_kb_evt, LV_EVENT_ALL, NULL);

    refresh_list();
}

static void file_explorer_close(void)
{
    free_jpg_preview();
    free(s_entries);
    s_entries = NULL;
    s_entry_count = 0;
    s_lbl_path = s_lbl_space = s_list_box = s_preview_box = NULL;
    s_lbl_prev_hdr = s_lbl_prev_body = s_ta_note = s_btn_save_note = NULL;
    s_btn_open_app = s_btn_delete = s_img_preview = s_kb = s_ta_newdir = NULL;
    s_modal_newdir = s_modal_fmt = NULL;
}

static const app_desc_t s_desc = {
    .id = APP_ID_EXPLORER,
    .title = "SD Explorer",
    .subtitle = "Browse KO2, Pictures, Videos, Notes, Music & FAT32 format",
    .badge_text = "LIVE",
    .icon_symbol = LV_SYMBOL_DIRECTORY,
    .accent_hex = UI_ACCENT_PHOTO,
    .on_open = file_explorer_open,
    .on_close = file_explorer_close,
};

const app_desc_t *app_file_explorer_desc(void)
{
    return &s_desc;
}
