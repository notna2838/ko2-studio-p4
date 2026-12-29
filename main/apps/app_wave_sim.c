#include "app_registry.h"
#include "ui_theme.h"

static void wave_sim_open(lv_obj_t *parent)
{
    static const char *const items[] = {
        "Dual-reactive input: onboard ES7210 mic FFT (esp-dsp) + K.O. II MIDI hits",
        "5-point capacitive touch injects real-time wave ripples across the canvas",
        "Optional pre-rendered PC visual loops mixed behind reactive wave overlay",
        "Low-res internal buffer upscaled cleanly to 1024x600 via hardware PPA"
    };
    app_render_placeholder_screen(
        parent,
        app_wave_sim_desc(),
        "Pipeline: ES7210 / MIDI / Touch  ->  Wavefield & FFT (L2MEM)  ->  PPA 2x/4x Upscale  ->  MIPI-DSI",
        items,
        sizeof(items) / sizeof(items[0]));
}

static const app_desc_t s_desc = {
    .id = APP_ID_WAVE_SIM,
    .title = "Wave Sim",
    .subtitle = "Audio & MIDI reactive wave visualizer",
    .badge_text = "STEP 4",
    .icon_symbol = LV_SYMBOL_LOOP,
    .accent_hex = UI_ACCENT_WAVE,
    .on_open = wave_sim_open,
    .on_close = NULL,
};

const app_desc_t *app_wave_sim_desc(void)
{
    return &s_desc;
}
