#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_ID_HOME = 0,
    APP_ID_KO2_LIVE,
    APP_ID_VJ_CLIPS,
    APP_ID_EXPLORER,
    APP_ID_BOARD_SETUP,
    APP_ID_FUZZY_TECHNO,
    APP_ID_PHOTO_FRAME,
    APP_ID_AI_ART,
    APP_ID_JELLYFIN,
    APP_ID_LA_MARZOCCO,
    APP_ID_CASTLE_FIGHT,
} app_id_t;

typedef struct {
    app_id_t id;
    const char *title;
    const char *subtitle;
    const char *badge_text;
    const char *icon_symbol;
    uint32_t accent_hex;
    void (*on_open)(lv_obj_t *parent);
    void (*on_close)(void);
} app_desc_t;

void app_manager_init(void);
void app_manager_open(app_id_t id);

void app_render_placeholder_screen(lv_obj_t *parent,
                                   const app_desc_t *desc,
                                   const char *pipeline_summary,
                                   const char *const *planned_items,
                                   size_t item_count);

#ifdef __cplusplus
}
#endif
