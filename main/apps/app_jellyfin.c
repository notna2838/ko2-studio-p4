#include "app_registry.h"
#include "ui_theme.h"

static void jellyfin_open(lv_obj_t *parent)
{
    static const char *const items[] = {
        "Native Jellyfin REST API browsing over ESP32-C6 Wi-Fi 6 co-processor",
        "Stream MP3 / AAC / FLAC music directly to the onboard ES8311 audio codec",
        "Display album art via hardware JPEG decode + optional Wave Sim view",
        "LAN video playback via MJPEG transcode proxy (or remote-control mode)"
    };
    app_render_placeholder_screen(
        parent,
        app_jellyfin_desc(),
        "Pipeline: Jellyfin LAN (Wi-Fi 6 / C6)  ->  HTTP Stream  ->  ES8311 Audio / HW MJPEG Video",
        items,
        sizeof(items) / sizeof(items[0]));
}

static const app_desc_t s_desc = {
    .id = APP_ID_JELLYFIN,
    .title = "Jellyfin",
    .subtitle = "Stream LAN music & video from your Jellyfin server",
    .badge_text = "STEP 5",
    .icon_symbol = LV_SYMBOL_PLAY,
    .accent_hex = UI_ACCENT_JELLYFIN,
    .on_open = jellyfin_open,
    .on_close = NULL,
};

const app_desc_t *app_jellyfin_desc(void)
{
    return &s_desc;
}
