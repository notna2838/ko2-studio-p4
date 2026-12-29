#include "app_registry.h"
#include "ui_theme.h"

static void vj_clips_open(lv_obj_t *parent)
{
    static const char *const items[] = {
        "Pre-rendered MJPEG clips (.avi / .mjpeg) stored on microSD card",
        "Zero-latency playback via ESP32-P4 hardware JPEG decoder + PPA upscale",
        "USB Host MIDI IN on Type-A HS port for Teenage Engineering EP-133 K.O. II",
        "Pad Note -> clip switch, Velocity -> flash/blend, Fader CC -> speed/mirror"
    };
    app_render_placeholder_screen(
        parent,
        app_vj_clips_desc(),
        "Pipeline: PC FFmpeg MJPEG  ->  microSD (SDIO 3.0)  ->  HW JPEG Decoder  ->  PPA 1024x600  ->  MIPI-DSI",
        items,
        sizeof(items) / sizeof(items[0]));
}

static const app_desc_t s_desc = {
    .id = APP_ID_VJ_CLIPS,
    .title = "VJ Clips (KO2)",
    .subtitle = "Pre-rendered MJPEG clips triggered by K.O. II USB MIDI",
    .badge_text = "STEP 2",
    .icon_symbol = LV_SYMBOL_VIDEO,
    .accent_hex = UI_ACCENT_VJ,
    .on_open = vj_clips_open,
    .on_close = NULL,
};

const app_desc_t *app_vj_clips_desc(void)
{
    return &s_desc;
}
