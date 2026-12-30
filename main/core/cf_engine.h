#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared logical battlefield coordinates (1000 x 440, identical on ESP32-P4 & Android) */
#define CF_WORLD_W          1000.0f
#define CF_WORLD_H          440.0f
#define CF_CASTLE_MAX_HP    1500
#define CF_GRID_COLS        4
#define CF_GRID_ROWS        4
#define CF_MAX_BUILDINGS    32
#define CF_MAX_UNITS        48
#define CF_MAX_PROJECTILES  24
#define CF_INCOME_PERIOD_S  8.0f
#define CF_RESCUE_CD_S      75.0f

#define CF_LAN_TCP_PORT     8155
#define CF_LAN_UDP_PORT     8156

typedef enum {
    CF_RACE_HUMAN  = 0, /* IRONHOLD */
    CF_RACE_ORC    = 1, /* BLOODTUSK */
    CF_RACE_UNDEAD = 2, /* DREADKEEP */
    CF_RACE_COUNT  = 3
} cf_race_t;

typedef enum {
    CF_BLD_MELEE  = 0,
    CF_BLD_RANGED = 1,
    CF_BLD_HEAVY  = 2,
    CF_BLD_TOWER  = 3,
    CF_BLD_INCOME = 4,
    CF_BLD_COUNT  = 5
} cf_bld_type_t;

typedef enum {
    CF_PHASE_LOBBY    = 0,
    CF_PHASE_PLAYING  = 1,
    CF_PHASE_GAMEOVER = 2
} cf_phase_t;

typedef enum {
    CF_MODE_VS_AI    = 0,
    CF_MODE_HOST_LAN = 1,
    CF_MODE_JOIN_LAN = 2
} cf_net_mode_t;

typedef struct {
    bool active;
    uint8_t side;       /* 0 = Left (Host/P1), 1 = Right (AI/Client/P2) */
    uint8_t gx;         /* 0..3 */
    uint8_t gy;         /* 0..3 */
    uint8_t btype;      /* cf_bld_type_t */
    int16_t hp;
    float spawn_timer;  /* counts up to spawn_period or tower cooldown */
    uint8_t prog_pct;   /* 0..100 for network/UI */
} cf_building_t;

typedef struct {
    bool active;
    uint8_t side;       /* 0 or 1 */
    uint8_t utype;      /* 0=melee, 1=ranged, 2=heavy */
    float x;
    float y;
    int16_t hp;
    int16_t max_hp;
    float atk_cd;
    float atk_flash;
    float slow_timer;
    uint8_t flags;      /* bit0=attacking, bit1=slowed */
} cf_unit_t;

typedef struct {
    bool active;
    float x, y;
    float tx, ty;
    float ttl;
    uint8_t side;
    uint8_t kind;       /* 0=arrow, 1=fire, 2=frost, 3=magic */
} cf_projectile_t;

typedef struct {
    cf_phase_t phase;
    int8_t winner;              /* -1=none, 0=Left, 1=Right */
    float elapsed_s;
    float income_timer_s;
    int16_t castle_hp[2];
    int32_t gold[2];
    int16_t income[2];
    uint8_t race[2];            /* cf_race_t */
    float rescue_cd[2];         /* 0 = ready */
    float rescue_flash[2];      /* >0 = VFX active (sec) */
    uint8_t ai_difficulty;      /* 0=Easy, 1=Normal, 2=Brutal */
    float ai_think_timer;

    cf_building_t buildings[CF_MAX_BUILDINGS];
    cf_unit_t units[CF_MAX_UNITS];
    cf_projectile_t projs[CF_MAX_PROJECTILES];
} cf_game_t;

/* Metadata helpers */
int cf_building_cost(uint8_t btype);
const char *cf_race_name(uint8_t race);
const char *cf_building_name(uint8_t race, uint8_t btype);
const char *cf_building_short(uint8_t race, uint8_t btype);
void cf_grid_cell_center(uint8_t side, uint8_t gx, uint8_t gy, float *ox, float *oy);

/* Simulation lifecycle */
void cf_game_init(cf_game_t *g, uint8_t left_race, uint8_t right_race, uint8_t ai_diff);
void cf_game_start(cf_game_t *g);
void cf_game_step(cf_game_t *g, float dt, bool run_ai_right);

/* Actions (authoritative) */
bool cf_game_build(cf_game_t *g, uint8_t side, uint8_t gx, uint8_t gy, uint8_t btype);
bool cf_game_sell(cf_game_t *g, uint8_t side, uint8_t gx, uint8_t gy);
bool cf_game_rescue_strike(cf_game_t *g, uint8_t side);

/* Shared JSON LAN wire protocol (ESP32-P4 <-> Android) */
size_t cf_encode_snapshot(const cf_game_t *g, char *out, size_t out_cap);
bool cf_decode_snapshot(cf_game_t *g, const char *json_line);

#ifdef __cplusplus
}
#endif
