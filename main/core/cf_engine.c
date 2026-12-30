#include "cf_engine.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

typedef struct {
    int16_t hp;
    int16_t dmg;
    float speed;
    float range;
    float spawn_s;
    float atk_cd;
    int16_t bounty;
    uint8_t proj_kind;
} cf_unit_spec_t;

typedef struct {
    int16_t dmg;
    float range;
    float cd;
    bool splash;
    bool slow;
    uint8_t proj_kind;
} cf_tower_spec_t;

static const int BLD_COSTS[CF_BLD_COUNT] = { 75, 100, 165, 120, 140 };

static const char *RACE_NAMES[CF_RACE_COUNT] = { "IRONHOLD", "BLOODTUSK", "DREADKEEP" };

static const char *BLD_NAMES[CF_RACE_COUNT][CF_BLD_COUNT] = {
    { "Barracks",  "Archery",   "Stables",    "Watchtower",  "Treasury"   },
    { "War Hut",   "Troll Den", "Beastiary",  "Flame Tower", "War Drum"   },
    { "Crypt",     "Temple",    "Slaughter",  "Frost Spire", "Dark Altar" },
};

static const char *BLD_SHORTS[CF_RACE_COUNT][CF_BLD_COUNT] = {
    { "FOOT", "ARCH", "KNGT", "TOWR", "GOLD" },
    { "GRNT", "TROL", "WOLF", "FLAM", "DRUM" },
    { "SKEL", "NECR", "ABOM", "FRST", "ALTR" },
};

static const cf_unit_spec_t UNIT_SPECS[CF_RACE_COUNT][3] = {
    /* HUMAN: Footman, Archer, Knight */
    {
        { 110, 14, 46.0f,  22.0f, 4.5f, 0.85f,  8, 0 },
        {  65, 17, 44.0f, 118.0f, 5.0f, 1.05f, 11, 0 },
        { 230, 28, 62.0f,  24.0f, 7.5f, 0.95f, 18, 0 },
    },
    /* ORC: Grunt, Axe Thrower, Wolf Rider */
    {
        { 130, 16, 44.0f,  22.0f, 4.8f, 0.90f,  8, 1 },
        {  75, 19, 48.0f, 108.0f, 5.2f, 1.05f, 11, 1 },
        { 195, 32, 72.0f,  24.0f, 7.2f, 0.90f, 18, 1 },
    },
    /* UNDEAD: Skeleton, Necromancer, Abomination */
    {
        {  75, 13, 56.0f,  20.0f, 3.2f, 0.78f,  8, 3 },
        {  68, 21, 42.0f, 126.0f, 5.4f, 1.15f, 11, 3 },
        { 290, 26, 36.0f,  26.0f, 8.0f, 1.05f, 18, 3 },
    },
};

static const cf_tower_spec_t TOWER_SPECS[CF_RACE_COUNT] = {
    { 22, 190.0f, 1.10f, false, false, 0 }, /* Human Watchtower */
    { 28, 175.0f, 1.30f, true,  false, 1 }, /* Orc Flame Tower (splash) */
    { 18, 185.0f, 1.00f, false, true,  2 }, /* Undead Frost Obelisk (slow) */
};

static uint32_t s_rng = 0xCAFE1337U;
static uint32_t cf_rand(void)
{
    uint32_t x = s_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_rng = x ? x : 0x12345678U;
    return s_rng;
}

int cf_building_cost(uint8_t btype)
{
    return (btype < CF_BLD_COUNT) ? BLD_COSTS[btype] : 9999;
}

const char *cf_race_name(uint8_t race)
{
    return (race < CF_RACE_COUNT) ? RACE_NAMES[race] : "UNKNOWN";
}

const char *cf_building_name(uint8_t race, uint8_t btype)
{
    if (race >= CF_RACE_COUNT) race = 0;
    if (btype >= CF_BLD_COUNT) btype = 0;
    return BLD_NAMES[race][btype];
}

const char *cf_building_short(uint8_t race, uint8_t btype)
{
    if (race >= CF_RACE_COUNT) race = 0;
    if (btype >= CF_BLD_COUNT) btype = 0;
    return BLD_SHORTS[race][btype];
}

void cf_grid_cell_center(uint8_t side, uint8_t gx, uint8_t gy, float *ox, float *oy)
{
    float bx = (side == 0) ? (92.0f + (float)gx * 48.0f + 22.0f)
                           : (716.0f + (float)gx * 48.0f + 22.0f);
    float by = 32.0f + (float)gy * 96.0f + 44.0f;
    if (ox) *ox = bx;
    if (oy) *oy = by;
}

static void recalc_income(cf_game_t *g)
{
    for (int s = 0; s < 2; s++) {
        int16_t inc = 25;
        for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
            const cf_building_t *b = &g->buildings[i];
            if (!b->active || b->side != s) continue;
            if (b->btype <= CF_BLD_HEAVY) inc += 4;
            else if (b->btype == CF_BLD_INCOME) inc += 12;
        }
        g->income[s] = inc;
    }
}

void cf_game_init(cf_game_t *g, uint8_t left_race, uint8_t right_race, uint8_t ai_diff)
{
    memset(g, 0, sizeof(*g));
    g->phase = CF_PHASE_LOBBY;
    g->winner = -1;
    g->castle_hp[0] = CF_CASTLE_MAX_HP;
    g->castle_hp[1] = CF_CASTLE_MAX_HP;
    g->gold[0] = 200;
    g->gold[1] = 200;
    g->race[0] = (left_race < CF_RACE_COUNT) ? left_race : 0;
    g->race[1] = (right_race < CF_RACE_COUNT) ? right_race : 1;
    g->ai_difficulty = (ai_diff <= 2) ? ai_diff : 1;
    g->income_timer_s = CF_INCOME_PERIOD_S;
    recalc_income(g);
}

void cf_game_start(cf_game_t *g)
{
    uint8_t r0 = g->race[0], r1 = g->race[1], ad = g->ai_difficulty;
    cf_game_init(g, r0, r1, ad);
    g->phase = CF_PHASE_PLAYING;
}

static int find_building(const cf_game_t *g, uint8_t side, uint8_t gx, uint8_t gy)
{
    for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
        if (g->buildings[i].active && g->buildings[i].side == side &&
            g->buildings[i].gx == gx && g->buildings[i].gy == gy) {
            return i;
        }
    }
    return -1;
}

bool cf_game_build(cf_game_t *g, uint8_t side, uint8_t gx, uint8_t gy, uint8_t btype)
{
    if (!g || g->phase != CF_PHASE_PLAYING) return false;
    if (side > 1 || gx >= CF_GRID_COLS || gy >= CF_GRID_ROWS || btype >= CF_BLD_COUNT) return false;
    if (find_building(g, side, gx, gy) >= 0) return false;

    int cost = cf_building_cost(btype);
    if (g->gold[side] < cost) return false;

    int slot = -1;
    for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
        if (!g->buildings[i].active) { slot = i; break; }
    }
    if (slot < 0) return false;

    g->gold[side] -= cost;
    cf_building_t *b = &g->buildings[slot];
    memset(b, 0, sizeof(*b));
    b->active = true;
    b->side = side;
    b->gx = gx;
    b->gy = gy;
    b->btype = btype;
    b->hp = (btype == CF_BLD_TOWER) ? 350 : 250;
    /* Start first wave half-charged so players feel immediate action */
    if (btype <= CF_BLD_HEAVY) {
        b->spawn_timer = UNIT_SPECS[g->race[side]][btype].spawn_s * 0.55f;
        b->prog_pct = 55;
    }
    recalc_income(g);
    return true;
}

bool cf_game_sell(cf_game_t *g, uint8_t side, uint8_t gx, uint8_t gy)
{
    if (!g || g->phase != CF_PHASE_PLAYING) return false;
    int idx = find_building(g, side, gx, gy);
    if (idx < 0) return false;

    int refund = (cf_building_cost(g->buildings[idx].btype) * 70) / 100;
    g->buildings[idx].active = false;
    g->gold[side] += refund;
    recalc_income(g);
    return true;
}

bool cf_game_rescue_strike(cf_game_t *g, uint8_t side)
{
    if (!g || g->phase != CF_PHASE_PLAYING || side > 1) return false;
    if (g->rescue_cd[side] > 0.05f) return false;

    g->rescue_cd[side] = CF_RESCUE_CD_S;
    g->rescue_flash[side] = 1.1f;

    uint8_t enemy = (uint8_t)(1 - side);
    for (int i = 0; i < CF_MAX_UNITS; i++) {
        cf_unit_t *u = &g->units[i];
        if (!u->active || u->side != enemy) continue;
        bool in_zone = (side == 0) ? (u->x < 520.0f) : (u->x > 480.0f);
        if (!in_zone) continue;
        u->hp -= 220;
        if (u->hp <= 0) {
            u->active = false;
            g->gold[side] += UNIT_SPECS[g->race[enemy]][u->utype].bounty;
        }
    }
    return true;
}

static void spawn_unit(cf_game_t *g, uint8_t side, uint8_t utype, float x, float y)
{
    int slot = -1;
    for (int i = 0; i < CF_MAX_UNITS; i++) {
        if (!g->units[i].active) { slot = i; break; }
    }
    if (slot < 0) return;

    const cf_unit_spec_t *sp = &UNIT_SPECS[g->race[side]][utype];
    cf_unit_t *u = &g->units[slot];
    memset(u, 0, sizeof(*u));
    u->active = true;
    u->side = side;
    u->utype = utype;
    u->x = x + ((side == 0) ? 26.0f : -26.0f);
    float jitter = ((float)(cf_rand() % 19) - 9.0f);
    u->y = y + jitter;
    if (u->y < 24.0f) u->y = 24.0f;
    if (u->y > CF_WORLD_H - 24.0f) u->y = CF_WORLD_H - 24.0f;
    u->hp = sp->hp;
    u->max_hp = sp->hp;
}

static void spawn_proj(cf_game_t *g, float x, float y, float tx, float ty, uint8_t side, uint8_t kind)
{
    int slot = -1;
    for (int i = 0; i < CF_MAX_PROJECTILES; i++) {
        if (!g->projs[i].active) { slot = i; break; }
    }
    if (slot < 0) slot = (int)(cf_rand() % CF_MAX_PROJECTILES);
    cf_projectile_t *p = &g->projs[slot];
    p->active = true;
    p->x = x;
    p->y = y;
    p->tx = tx;
    p->ty = ty;
    p->ttl = 0.28f;
    p->side = side;
    p->kind = kind;
}

static void ai_step_right(cf_game_t *g, float dt)
{
    g->ai_think_timer -= dt;
    if (g->ai_think_timer > 0.0f) return;

    /* Difficulty pacing */
    static const float AI_CD[3] = { 3.2f, 2.0f, 1.15f };
    g->ai_think_timer = AI_CD[g->ai_difficulty <= 2 ? g->ai_difficulty : 1];

    /* Brutal AI gets slight income assist */
    if (g->ai_difficulty == 2) g->gold[1] += 4;

    /* Emergency Rescue Strike if enemies swarm right half */
    if (g->rescue_cd[1] <= 0.05f) {
        int threat = 0;
        for (int i = 0; i < CF_MAX_UNITS; i++) {
            if (g->units[i].active && g->units[i].side == 0 && g->units[i].x > 640.0f) threat++;
        }
        if (threat >= 5 || (g->castle_hp[1] < 600 && threat >= 3)) {
            cf_game_rescue_strike(g, 1);
            return;
        }
    }

    int counts[CF_BLD_COUNT] = { 0 };
    for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
        if (g->buildings[i].active && g->buildings[i].side == 1) counts[g->buildings[i].btype]++;
    }

    /* Choose next building smartly */
    uint8_t want = CF_BLD_MELEE;
    int total_b = counts[0] + counts[1] + counts[2] + counts[3] + counts[4];
    if (total_b == 0) want = CF_BLD_MELEE;
    else if (counts[CF_BLD_INCOME] < 2 && g->gold[1] >= 140 && (cf_rand() % 100) < 40) want = CF_BLD_INCOME;
    else if (counts[CF_BLD_TOWER] < 2 && g->castle_hp[1] < 1100 && g->gold[1] >= 120) want = CF_BLD_TOWER;
    else if (g->gold[1] >= 165 && counts[CF_BLD_HEAVY] < 3 && (cf_rand() % 100) < 45) want = CF_BLD_HEAVY;
    else if (g->gold[1] >= 100 && counts[CF_BLD_RANGED] <= counts[CF_BLD_MELEE]) want = CF_BLD_RANGED;
    else want = (uint8_t)(cf_rand() % 3);

    if (g->gold[1] < cf_building_cost(want)) return;

    /* Towers prefer front column gx=0, income prefers back column gx=3 */
    uint8_t pref_cols[4];
    if (want == CF_BLD_TOWER) { pref_cols[0] = 0; pref_cols[1] = 1; pref_cols[2] = 2; pref_cols[3] = 3; }
    else if (want == CF_BLD_INCOME) { pref_cols[0] = 3; pref_cols[1] = 2; pref_cols[2] = 1; pref_cols[3] = 0; }
    else { pref_cols[0] = 1; pref_cols[1] = 2; pref_cols[2] = 0; pref_cols[3] = 3; }

    uint8_t r0 = (uint8_t)(cf_rand() % 4);
    for (int ci = 0; ci < 4; ci++) {
        for (int ri = 0; ri < 4; ri++) {
            uint8_t gx = pref_cols[ci];
            uint8_t gy = (uint8_t)((r0 + ri) % 4);
            if (find_building(g, 1, gx, gy) < 0) {
                cf_game_build(g, 1, gx, gy, want);
                return;
            }
        }
    }
}

void cf_game_step(cf_game_t *g, float dt, bool run_ai_right)
{
    if (!g || g->phase != CF_PHASE_PLAYING) return;
    if (dt <= 0.0f) return;
    if (dt > 0.1f) dt = 0.1f;

    g->elapsed_s += dt;

    /* Cooldowns & VFX timers */
    for (int s = 0; s < 2; s++) {
        if (g->rescue_cd[s] > 0.0f) {
            g->rescue_cd[s] -= dt;
            if (g->rescue_cd[s] < 0.0f) g->rescue_cd[s] = 0.0f;
        }
        if (g->rescue_flash[s] > 0.0f) {
            g->rescue_flash[s] -= dt;
            if (g->rescue_flash[s] < 0.0f) g->rescue_flash[s] = 0.0f;
        }
    }

    /* Income tick */
    g->income_timer_s -= dt;
    if (g->income_timer_s <= 0.0f) {
        g->income_timer_s += CF_INCOME_PERIOD_S;
        recalc_income(g);
        g->gold[0] += g->income[0];
        g->gold[1] += g->income[1];
    }

    /* Buildings: barracks spawning & towers firing */
    for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
        cf_building_t *b = &g->buildings[i];
        if (!b->active) continue;

        float bx, by;
        cf_grid_cell_center(b->side, b->gx, b->gy, &bx, &by);

        if (b->btype <= CF_BLD_HEAVY) {
            float period = UNIT_SPECS[g->race[b->side]][b->btype].spawn_s;
            b->spawn_timer += dt;
            if (b->spawn_timer >= period) {
                b->spawn_timer -= period;
                spawn_unit(g, b->side, b->btype, bx, by);
            }
            int pct = (int)((b->spawn_timer / period) * 100.0f);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            b->prog_pct = (uint8_t)pct;
        } else if (b->btype == CF_BLD_TOWER) {
            const cf_tower_spec_t *ts = &TOWER_SPECS[g->race[b->side]];
            if (b->spawn_timer > 0.0f) b->spawn_timer -= dt;
            if (b->spawn_timer <= 0.0f) {
                int best = -1;
                float best_d2 = ts->range * ts->range;
                for (int u = 0; u < CF_MAX_UNITS; u++) {
                    if (!g->units[u].active || g->units[u].side == b->side) continue;
                    float dx = g->units[u].x - bx;
                    float dy = g->units[u].y - by;
                    float d2 = dx * dx + dy * dy;
                    if (d2 <= best_d2) {
                        best_d2 = d2;
                        best = u;
                    }
                }
                if (best >= 0) {
                    b->spawn_timer = ts->cd;
                    cf_unit_t *tgt = &g->units[best];
                    spawn_proj(g, bx, by - 14.0f, tgt->x, tgt->y, b->side, ts->proj_kind);
                    tgt->hp -= ts->dmg;
                    if (ts->slow) tgt->slow_timer = 2.5f;
                    if (ts->splash) {
                        for (int k = 0; k < CF_MAX_UNITS; k++) {
                            if (k == best || !g->units[k].active || g->units[k].side == b->side) continue;
                            float sdx = g->units[k].x - tgt->x;
                            float sdy = g->units[k].y - tgt->y;
                            if (sdx * sdx + sdy * sdy <= 48.0f * 48.0f) {
                                g->units[k].hp -= ts->dmg / 2;
                                if (g->units[k].hp <= 0) {
                                    g->units[k].active = false;
                                    g->gold[b->side] += UNIT_SPECS[g->race[g->units[k].side]][g->units[k].utype].bounty;
                                }
                            }
                        }
                    }
                    if (tgt->hp <= 0) {
                        tgt->active = false;
                        g->gold[b->side] += UNIT_SPECS[g->race[tgt->side]][tgt->utype].bounty;
                    }
                }
            }
            b->prog_pct = (b->spawn_timer <= 0.0f) ? 100 : (uint8_t)(100.0f * (1.0f - b->spawn_timer / ts->cd));
        } else {
            b->prog_pct = (uint8_t)((1.0f - g->income_timer_s / CF_INCOME_PERIOD_S) * 100.0f);
        }
    }

    /* Units: targeting, marching & combat */
    for (int i = 0; i < CF_MAX_UNITS; i++) {
        cf_unit_t *u = &g->units[i];
        if (!u->active) continue;

        const cf_unit_spec_t *sp = &UNIT_SPECS[g->race[u->side]][u->utype];
        if (u->atk_cd > 0.0f) u->atk_cd -= dt;
        if (u->atk_flash > 0.0f) u->atk_flash -= dt;
        if (u->slow_timer > 0.0f) u->slow_timer -= dt;

        uint8_t enemy = (uint8_t)(1 - u->side);
        float castle_x = (enemy == 0) ? 74.0f : 926.0f;
        float castle_y = CF_WORLD_H * 0.5f;

        /* Find nearest enemy unit within aggro range (185 px) */
        int best_u = -1;
        float best_d2 = 185.0f * 185.0f;
        for (int j = 0; j < CF_MAX_UNITS; j++) {
            if (!g->units[j].active || g->units[j].side != enemy) continue;
            float dx = g->units[j].x - u->x;
            float dy = g->units[j].y - u->y;
            float d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                best_u = j;
            }
        }

        float tx = castle_x, ty = castle_y;
        bool target_is_castle = true;
        if (best_u >= 0) {
            tx = g->units[best_u].x;
            ty = g->units[best_u].y;
            target_is_castle = false;
        } else {
            /* March horizontally along own lane until approaching enemy castle */
            float dist_c = fabsf(castle_x - u->x);
            if (dist_c > 130.0f) ty = u->y;
        }

        float dx = tx - u->x;
        float dy = ty - u->y;
        float dist = sqrtf(dx * dx + dy * dy);
        float eff_rng = target_is_castle ? (sp->range + 16.0f) : sp->range;

        if (dist <= eff_rng) {
            if (u->atk_cd <= 0.0f) {
                u->atk_cd = sp->atk_cd;
                u->atk_flash = 0.22f;
                if (sp->range > 40.0f) {
                    spawn_proj(g, u->x, u->y - 6.0f, tx, ty - 6.0f, u->side, sp->proj_kind);
                }
                if (target_is_castle) {
                    g->castle_hp[enemy] -= sp->dmg;
                    if (g->castle_hp[enemy] <= 0) {
                        g->castle_hp[enemy] = 0;
                        g->phase = CF_PHASE_GAMEOVER;
                        g->winner = (int8_t)u->side;
                        return;
                    }
                } else {
                    cf_unit_t *tgt = &g->units[best_u];
                    tgt->hp -= sp->dmg;
                    if (tgt->hp <= 0) {
                        tgt->active = false;
                        g->gold[u->side] += UNIT_SPECS[g->race[enemy]][tgt->utype].bounty;
                    }
                }
            }
        } else if (dist > 0.1f) {
            float spd = sp->speed * ((u->slow_timer > 0.0f) ? 0.60f : 1.0f);
            u->x += (dx / dist) * spd * dt;
            u->y += (dy / dist) * spd * dt;
            if (u->x < 60.0f) u->x = 60.0f;
            if (u->x > 940.0f) u->x = 940.0f;
            if (u->y < 20.0f) u->y = 20.0f;
            if (u->y > CF_WORLD_H - 20.0f) u->y = CF_WORLD_H - 20.0f;
        }

        u->flags = (uint8_t)((u->atk_flash > 0.0f ? 1 : 0) | (u->slow_timer > 0.0f ? 2 : 0));
    }

    /* Projectiles decay */
    for (int i = 0; i < CF_MAX_PROJECTILES; i++) {
        if (!g->projs[i].active) continue;
        g->projs[i].ttl -= dt;
        if (g->projs[i].ttl <= 0.0f) g->projs[i].active = false;
    }

    if (run_ai_right) {
        ai_step_right(g, dt);
    }
}

/* -------------------- Shared Wire Protocol (Compact Newline JSON) -------------------- */

size_t cf_encode_snapshot(const cf_game_t *g, char *out, size_t out_cap)
{
    if (!g || !out || out_cap < 256) return 0;

    int pos = snprintf(out, out_cap,
                       "{\"p\":%d,\"w\":%d,\"tm\":%d,\"inc\":%d,"
                       "\"ch\":[%d,%d],\"g\":[%ld,%ld],\"ic\":[%d,%d],"
                       "\"rc\":[%u,%u],\"rs\":[%d,%d],\"rf\":[%d,%d],\"bl\":[",
                       (int)g->phase, (int)g->winner, (int)g->elapsed_s, (int)ceilf(g->income_timer_s),
                       (int)g->castle_hp[0], (int)g->castle_hp[1],
                       (long)g->gold[0], (long)g->gold[1],
                       (int)g->income[0], (int)g->income[1],
                       (unsigned)g->race[0], (unsigned)g->race[1],
                       (int)ceilf(g->rescue_cd[0]), (int)ceilf(g->rescue_cd[1]),
                       (int)(g->rescue_flash[0] * 1000.0f), (int)(g->rescue_flash[1] * 1000.0f));
    if (pos < 0 || (size_t)pos >= out_cap - 64) return 0;

    bool first = true;
    for (int i = 0; i < CF_MAX_BUILDINGS; i++) {
        const cf_building_t *b = &g->buildings[i];
        if (!b->active) continue;
        int n = snprintf(out + pos, out_cap - (size_t)pos, "%s[%u,%u,%u,%u,%d,%u]",
                         first ? "" : ",", (unsigned)b->side, (unsigned)b->gx, (unsigned)b->gy,
                         (unsigned)b->btype, (int)b->hp, (unsigned)b->prog_pct);
        if (n < 0 || (size_t)(pos + n) >= out_cap - 64) break;
        pos += n;
        first = false;
    }

    int n = snprintf(out + pos, out_cap - (size_t)pos, "],\"u\":[");
    if (n < 0 || (size_t)(pos + n) >= out_cap - 32) return 0;
    pos += n;

    first = true;
    for (int i = 0; i < CF_MAX_UNITS; i++) {
        const cf_unit_t *u = &g->units[i];
        if (!u->active) continue;
        n = snprintf(out + pos, out_cap - (size_t)pos, "%s[%u,%u,%d,%d,%d,%d,%u]",
                     first ? "" : ",", (unsigned)u->side, (unsigned)u->utype,
                     (int)u->x, (int)u->y, (int)u->hp, (int)u->max_hp, (unsigned)u->flags);
        if (n < 0 || (size_t)(pos + n) >= out_cap - 48) break;
        pos += n;
        first = false;
    }

    n = snprintf(out + pos, out_cap - (size_t)pos, "],\"pr\":[");
    if (n < 0 || (size_t)(pos + n) >= out_cap - 16) return 0;
    pos += n;

    first = true;
    for (int i = 0; i < CF_MAX_PROJECTILES; i++) {
        const cf_projectile_t *p = &g->projs[i];
        if (!p->active) continue;
        n = snprintf(out + pos, out_cap - (size_t)pos, "%s[%d,%d,%d,%d,%u,%u]",
                     first ? "" : ",", (int)p->x, (int)p->y, (int)p->tx, (int)p->ty,
                     (unsigned)p->side, (unsigned)p->kind);
        if (n < 0 || (size_t)(pos + n) >= out_cap - 8) break;
        pos += n;
        first = false;
    }

    n = snprintf(out + pos, out_cap - (size_t)pos, "]}\n");
    if (n < 0 || (size_t)(pos + n) >= out_cap) return 0;
    pos += n;
    return (size_t)pos;
}

bool cf_decode_snapshot(cf_game_t *g, const char *json_line)
{
    if (!g || !json_line) return false;
    cJSON *j = cJSON_Parse(json_line);
    if (!j) return false;

    cJSON *v;
    if ((v = cJSON_GetObjectItem(j, "p")) && cJSON_IsNumber(v)) g->phase = (cf_phase_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "w")) && cJSON_IsNumber(v)) g->winner = (int8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "tm")) && cJSON_IsNumber(v)) g->elapsed_s = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "inc")) && cJSON_IsNumber(v)) g->income_timer_s = (float)v->valuedouble;

    cJSON *arr;
    if ((arr = cJSON_GetObjectItem(j, "ch")) && cJSON_GetArraySize(arr) >= 2) {
        g->castle_hp[0] = (int16_t)cJSON_GetArrayItem(arr, 0)->valueint;
        g->castle_hp[1] = (int16_t)cJSON_GetArrayItem(arr, 1)->valueint;
    }
    if ((arr = cJSON_GetObjectItem(j, "g")) && cJSON_GetArraySize(arr) >= 2) {
        g->gold[0] = (int32_t)cJSON_GetArrayItem(arr, 0)->valueint;
        g->gold[1] = (int32_t)cJSON_GetArrayItem(arr, 1)->valueint;
    }
    if ((arr = cJSON_GetObjectItem(j, "ic")) && cJSON_GetArraySize(arr) >= 2) {
        g->income[0] = (int16_t)cJSON_GetArrayItem(arr, 0)->valueint;
        g->income[1] = (int16_t)cJSON_GetArrayItem(arr, 1)->valueint;
    }
    if ((arr = cJSON_GetObjectItem(j, "rc")) && cJSON_GetArraySize(arr) >= 2) {
        g->race[0] = (uint8_t)cJSON_GetArrayItem(arr, 0)->valueint;
        g->race[1] = (uint8_t)cJSON_GetArrayItem(arr, 1)->valueint;
    }
    if ((arr = cJSON_GetObjectItem(j, "rs")) && cJSON_GetArraySize(arr) >= 2) {
        g->rescue_cd[0] = (float)cJSON_GetArrayItem(arr, 0)->valuedouble;
        g->rescue_cd[1] = (float)cJSON_GetArrayItem(arr, 1)->valuedouble;
    }
    if ((arr = cJSON_GetObjectItem(j, "rf")) && cJSON_GetArraySize(arr) >= 2) {
        g->rescue_flash[0] = (float)cJSON_GetArrayItem(arr, 0)->valuedouble / 1000.0f;
        g->rescue_flash[1] = (float)cJSON_GetArrayItem(arr, 1)->valuedouble / 1000.0f;
    }

    memset(g->buildings, 0, sizeof(g->buildings));
    if ((arr = cJSON_GetObjectItem(j, "bl")) && cJSON_IsArray(arr)) {
        int n = cJSON_GetArraySize(arr);
        if (n > CF_MAX_BUILDINGS) n = CF_MAX_BUILDINGS;
        for (int i = 0; i < n; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);
            if (cJSON_GetArraySize(it) >= 6) {
                g->buildings[i].active = true;
                g->buildings[i].side = (uint8_t)cJSON_GetArrayItem(it, 0)->valueint;
                g->buildings[i].gx = (uint8_t)cJSON_GetArrayItem(it, 1)->valueint;
                g->buildings[i].gy = (uint8_t)cJSON_GetArrayItem(it, 2)->valueint;
                g->buildings[i].btype = (uint8_t)cJSON_GetArrayItem(it, 3)->valueint;
                g->buildings[i].hp = (int16_t)cJSON_GetArrayItem(it, 4)->valueint;
                g->buildings[i].prog_pct = (uint8_t)cJSON_GetArrayItem(it, 5)->valueint;
            }
        }
    }

    memset(g->units, 0, sizeof(g->units));
    if ((arr = cJSON_GetObjectItem(j, "u")) && cJSON_IsArray(arr)) {
        int n = cJSON_GetArraySize(arr);
        if (n > CF_MAX_UNITS) n = CF_MAX_UNITS;
        for (int i = 0; i < n; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);
            if (cJSON_GetArraySize(it) >= 7) {
                g->units[i].active = true;
                g->units[i].side = (uint8_t)cJSON_GetArrayItem(it, 0)->valueint;
                g->units[i].utype = (uint8_t)cJSON_GetArrayItem(it, 1)->valueint;
                g->units[i].x = (float)cJSON_GetArrayItem(it, 2)->valuedouble;
                g->units[i].y = (float)cJSON_GetArrayItem(it, 3)->valuedouble;
                g->units[i].hp = (int16_t)cJSON_GetArrayItem(it, 4)->valueint;
                g->units[i].max_hp = (int16_t)cJSON_GetArrayItem(it, 5)->valueint;
                g->units[i].flags = (uint8_t)cJSON_GetArrayItem(it, 6)->valueint;
            }
        }
    }

    memset(g->projs, 0, sizeof(g->projs));
    if ((arr = cJSON_GetObjectItem(j, "pr")) && cJSON_IsArray(arr)) {
        int n = cJSON_GetArraySize(arr);
        if (n > CF_MAX_PROJECTILES) n = CF_MAX_PROJECTILES;
        for (int i = 0; i < n; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);
            if (cJSON_GetArraySize(it) >= 6) {
                g->projs[i].active = true;
                g->projs[i].x = (float)cJSON_GetArrayItem(it, 0)->valuedouble;
                g->projs[i].y = (float)cJSON_GetArrayItem(it, 1)->valuedouble;
                g->projs[i].tx = (float)cJSON_GetArrayItem(it, 2)->valuedouble;
                g->projs[i].ty = (float)cJSON_GetArrayItem(it, 3)->valuedouble;
                g->projs[i].side = (uint8_t)cJSON_GetArrayItem(it, 4)->valueint;
                g->projs[i].kind = (uint8_t)cJSON_GetArrayItem(it, 5)->valueint;
                g->projs[i].ttl = 0.25f;
            }
        }
    }

    cJSON_Delete(j);
    return true;
}
