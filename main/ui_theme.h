#pragma once

#include "lvgl.h"

/* Dark studio palette */
#define UI_COL_BG           0x0E1015
#define UI_COL_SURFACE      0x171B24
#define UI_COL_SURFACE_ALT  0x1F2533
#define UI_COL_BORDER       0x2A3244
#define UI_COL_TEXT         0xF3F5F9
#define UI_COL_TEXT_MUTED   0x95A0B8

/* Per-app accent colors */
#define UI_ACCENT_VJ        0xFF5722
#define UI_ACCENT_FUZZY     0x00E5FF
#define UI_ACCENT_PHOTO     0xFFB300
#define UI_ACCENT_WAVE      0xE040FB
#define UI_ACCENT_JELLYFIN  0x7C4DFF
#define UI_ACCENT_SETUP     0x00E676
#define UI_ACCENT_LM        0xD4A359
#define UI_ACCENT_CASTLE    0xFF4757

/* Layout constants (1024x600 panel) */
#define UI_SCREEN_WIDTH     1024
#define UI_SCREEN_HEIGHT    600
#define UI_TOPBAR_HEIGHT    60
#define UI_CONTENT_HEIGHT   (UI_SCREEN_HEIGHT - UI_TOPBAR_HEIGHT)
