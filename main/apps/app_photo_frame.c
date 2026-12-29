#include "app_registry.h"
#include "ui_theme.h"

static void photo_frame_open(lv_obj_t *parent)
{
    static const char *const items[] = {
        "Reuses the shared ESP32-P4 hardware JPEG decoder and PPA pipeline",
        "Loads photos from microSD card or optional local Wi-Fi 6 upload page",
        "Smooth double-buffered crossfades in PSRAM with optional RTC clock overlay",
        "Touch gestures to pause, skip, or adjust slideshow interval"
    };
    app_render_placeholder_screen(
        parent,
        app_photo_frame_desc(),
        "Pipeline: microSD / Wi-Fi 6  ->  HW JPEG Decoder  ->  PPA Alpha Crossfade  ->  1024x600 MIPI-DSI",
        items,
        sizeof(items) / sizeof(items[0]));
}

static const app_desc_t s_desc = {
    .id = APP_ID_PHOTO_FRAME,
    .title = "Photo Frame",
    .subtitle = "Hardware-decoded photo slideshow from SD & Wi-Fi",
    .badge_text = "STEP 3",
    .icon_symbol = LV_SYMBOL_IMAGE,
    .accent_hex = UI_ACCENT_PHOTO,
    .on_open = photo_frame_open,
    .on_close = NULL,
};

const app_desc_t *app_photo_frame_desc(void)
{
    return &s_desc;
}
