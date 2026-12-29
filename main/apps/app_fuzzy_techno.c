#include "app_registry.h"
#include "ui_theme.h"

static void fuzzy_techno_open(lv_obj_t *parent)
{
    static const char *const items[] = {
        "Bidirectional USB Host MIDI OUT to drive EP-133 K.O. II groups A-D",
        "Dedicated microsecond esp_timer clock (24 PPQN) decoupled from LVGL refresh",
        "Fuzzy membership rules for Energy, Chaos, Density, Swing, Acid & Accent",
        "5-point multi-touch XY performance pad with one-tap fills and mute toggles"
    };
    app_render_placeholder_screen(
        parent,
        app_fuzzy_techno_desc(),
        "Pipeline: Touch XY Pad  ->  Fuzzy Rule Engine (FPU)  ->  esp_timer 24 PPQN  ->  USB MIDI OUT (KO2)",
        items,
        sizeof(items) / sizeof(items[0]));
}

static const app_desc_t s_desc = {
    .id = APP_ID_FUZZY_TECHNO,
    .title = "Fuzzy Techno",
    .subtitle = "Fuzzy logic generative techno MIDI out for K.O. II",
    .badge_text = "STEP 4",
    .icon_symbol = LV_SYMBOL_AUDIO,
    .accent_hex = UI_ACCENT_FUZZY,
    .on_open = fuzzy_techno_open,
    .on_close = NULL,
};

const app_desc_t *app_fuzzy_techno_desc(void)
{
    return &s_desc;
}
