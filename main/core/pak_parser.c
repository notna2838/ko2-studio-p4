#include "pak_parser.h"
#include "inflate_raw.h"
#include "sd_storage.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "pak_parser";

/* Exact EP-133 bottom-up pad note offset (index 1..12 -> MIDI offset 0..11) */
static const uint8_t PAD_NOTE_OFFSET[13] = {
    0,
    9, 10, 11,  /* p01='7', p02='8', p03='9' */
    6,  7,  8,  /* p04='4', p05='5', p06='6' */
    3,  4,  5,  /* p07='1', p08='2', p09='3' */
    0,  1,  2   /* p10='.', p11='0', p12='ENT' */
};

static const char *PAD_KEYS[13] = {
    "", "7", "8", "9", "4", "5", "6", "1", "2", "3", ".", "0", "ENT"
};

static const uint8_t GROUP_BASE_NOTE[KO2_GROUPS] = { 36, 48, 60, 72 };
static const char *FX_NAMES[7] = { "OFF", "DELAY", "REVERB", "DISTORT", "CHORUS", "FILTER", "COMP" };
static const char *SEC_DEF_NAMES[4] = { "Intro", "Main Groove", "Breakdown", "Peak Climax" };

static void *psram_calloc(size_t n, size_t sz)
{
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(n, sz);
    return p;
}

static void *psram_malloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(sz);
    return p;
}

static uint16_t rd_u16le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void wr_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static float rd_f32le(const uint8_t *p)
{
    uint32_t u = rd_u32le(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void wr_f32le(uint8_t *p, float f)
{
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    wr_u32le(p, u);
}

uint8_t ko2_pad_to_midi_note(uint8_t group_idx, uint8_t pad_1_to_12)
{
    if (group_idx >= KO2_GROUPS) group_idx = 0;
    if (pad_1_to_12 < 1 || pad_1_to_12 > 12) pad_1_to_12 = 10;
    return (uint8_t)(GROUP_BASE_NOTE[group_idx] + PAD_NOTE_OFFSET[pad_1_to_12]);
}

bool ko2_midi_note_to_pad(uint8_t midi_note, uint8_t *out_group, uint8_t *out_pad)
{
    if (midi_note < 36 || midi_note > 83) return false;
    uint8_t g = (uint8_t)((midi_note - 36) / 12);
    uint8_t off = (uint8_t)((midi_note - 36) % 12);
    for (uint8_t p = 1; p <= 12; p++) {
        if (PAD_NOTE_OFFSET[p] == off) {
            if (out_group) *out_group = g;
            if (out_pad) *out_pad = p;
            return true;
        }
    }
    return false;
}

const char *ko2_pad_key_label(uint8_t pad_1_to_12)
{
    if (pad_1_to_12 < 1 || pad_1_to_12 > 12) return "?";
    return PAD_KEYS[pad_1_to_12];
}

void ko2_setlist_init(ko2_setlist_t *list)
{
    if (!list) return;
    memset(list, 0, sizeof(*list));
}

void ko2_setlist_free(ko2_setlist_t *list)
{
    if (!list) return;
    for (size_t i = 0; i < list->count; i++) {
        free(list->songs[i]);
        list->songs[i] = NULL;
    }
    list->count = 0;
}

/* -------------------- EP-133 TAR Project Parser -------------------- */

static void parse_pattern_bytes(const uint8_t *data, size_t len, ko2_pattern_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!data || len < 4) {
        out->bars = 4;
        return;
    }
    out->bars = (data[1] >= 1 && data[1] <= 16) ? data[1] : 4;
    uint8_t count = data[2];
    uint16_t written = 0;
    for (uint8_t i = 0; i < count && written < KO2_MAX_EVENTS; i++) {
        size_t o = 4 + (size_t)i * 8;
        if (o + 8 > len) break;
        uint8_t b2 = data[o + 2];
        if (b2 == 1 || b2 == 5) continue;
        if ((b2 % 8) == 0 && b2 <= 88) {
            ko2_note_event_t *ev = &out->events[written++];
            ev->tick = rd_u16le(&data[o]);
            ev->pad = (uint8_t)((b2 / 8) + 1);
            ev->note = data[o + 3];
            ev->velocity = (data[o + 4] == 0) ? 1 : (data[o + 4] > 127 ? 127 : data[o + 4]);
            uint16_t dur = rd_u16le(&data[o + 5]);
            ev->duration = (dur > 0) ? dur : 16;
        }
    }
    out->event_count = written;
}

static void parse_scenes_bytes(const uint8_t *data, size_t len, ko2_song_t *song)
{
    if (!data || len < 620) return;
    song->section_count = 0;
    for (int i = 0; i < KO2_MAX_SECTIONS; i++) {
        size_t o = 7 + (size_t)i * 6;
        uint8_t a = data[o], b = data[o + 1], c = data[o + 2], d = data[o + 3];
        if (a == 0 && b == 0 && c == 0 && d == 0) break;
        ko2_section_t *sec = &song->sections[song->section_count++];
        sec->index = (uint8_t)(i + 1);
        snprintf(sec->name, sizeof(sec->name), "%s", (i < 4) ? SEC_DEF_NAMES[i] : "Section");
        sec->patterns[0] = a;
        sec->patterns[1] = b;
        sec->patterns[2] = c;
        sec->patterns[3] = d;
        sec->bars = 4;
    }
    uint8_t slen = data[612];
    song->song_order_len = 0;
    for (uint8_t i = 0; i < slen && song->song_order_len < 16 && (613 + i) < len; i++) {
        if (data[613 + i] >= 1) {
            song->song_order[song->song_order_len++] = data[613 + i];
        }
    }
}

static ko2_song_t *parse_project_tar(const uint8_t *tar, size_t tar_len,
                                     uint8_t proj_num,
                                     const char *file_path,
                                     const char *file_name,
                                     const char *meta_title,
                                     const char *meta_key,
                                     const char *meta_genre,
                                     const char meta_sec_names[4][24])
{
    ko2_song_t *song = (ko2_song_t *)psram_calloc(1, sizeof(ko2_song_t));
    if (!song) return NULL;

    song->project_num = proj_num;
    song->bpm = 132.0f;
    song->fx_x = 0.5f;
    song->fx_y = 0.5f;
    snprintf(song->fx_name, sizeof(song->fx_name), "DELAY");
    snprintf(song->source_file, sizeof(song->source_file), "%s", file_name);
    snprintf(song->source_path, sizeof(song->source_path), "%s", file_path);

    int pad_count = 0;
    int pat_count = 0;

    size_t off = 0;
    while (off + 512 <= tar_len) {
        bool all_zero = true;
        for (size_t i = 0; i < 512; i++) {
            if (tar[off + i] != 0) { all_zero = false; break; }
        }
        if (all_zero) break;

        char name[104] = { 0 };
        memcpy(name, &tar[off], 100);
        const char *mname = name;
        if (mname[0] == '.' && mname[1] == '/') mname += 2;

        char sz_str[13] = { 0 };
        memcpy(sz_str, &tar[off + 124], 12);
        size_t msize = (size_t)strtoul(sz_str, NULL, 8);
        char typeflag = (char)tar[off + 156];

        size_t data_off = off + 512;
        if (typeflag != '5' && msize > 0 && data_off + msize <= tar_len) {
            const uint8_t *mdata = &tar[data_off];

            if (strcmp(mname, "settings") == 0 && msize >= 8) {
                float bpm = rd_f32le(&mdata[4]);
                if (isfinite(bpm) && bpm >= 40.0f && bpm <= 260.0f) {
                    song->bpm = roundf(bpm * 10.0f) / 10.0f;
                }
            } else if (strcmp(mname, "fx_settings") == 0 && msize >= 144) {
                uint8_t ftype = (mdata[4] <= 6) ? mdata[4] : 0;
                snprintf(song->fx_name, sizeof(song->fx_name), "%s", FX_NAMES[ftype]);
                if (ftype >= 1) {
                    float fx = rd_f32le(&mdata[12 + (ftype - 1) * 4]);
                    float fy = rd_f32le(&mdata[76 + (ftype - 1) * 4]);
                    if (isfinite(fx) && fx >= 0.0f && fx <= 1.0f) song->fx_x = fx;
                    if (isfinite(fy) && fy >= 0.0f && fy <= 1.0f) song->fx_y = fy;
                }
            } else if (strcmp(mname, "scenes") == 0) {
                parse_scenes_bytes(mdata, msize, song);
            } else if (strncmp(mname, "pads/", 5) == 0 && strlen(mname) >= 10) {
                char gc = (char)tolower((unsigned char)mname[5]);
                if (gc >= 'a' && gc <= 'd' && mname[6] == '/' && mname[7] == 'p') {
                    int g = gc - 'a';
                    int p = atoi(&mname[8]);
                    if (p >= 1 && p <= 12 && msize >= 26) {
                        uint16_t slot = rd_u16le(&mdata[1]);
                        if (slot > 0) {
                            ko2_pad_info_t *pi = &song->pads[g][p - 1];
                            pi->active = true;
                            pi->slot = slot;
                            pi->midi_note = ko2_pad_to_midi_note((uint8_t)g, (uint8_t)p);
                            snprintf(pi->name, sizeof(pi->name), "S%03u", (unsigned)slot);
                            pad_count++;
                        }
                    }
                }
            } else if (strncmp(mname, "patterns/", 9) == 0 && strlen(mname) >= 12) {
                char gc = (char)tolower((unsigned char)mname[9]);
                if (gc >= 'a' && gc <= 'd') {
                    int g = gc - 'a';
                    int pidx = atoi(&mname[10]);
                    if (pidx >= 1 && pidx < KO2_MAX_PATTERNS) {
                        parse_pattern_bytes(mdata, msize, &song->patterns[g][pidx]);
                        pat_count++;
                    }
                }
            }
        }

        size_t pad = (512 - (msize % 512)) % 512;
        off = data_off + msize + pad;
    }

    if (pad_count == 0 && pat_count == 0) {
        free(song);
        return NULL;
    }

    if (song->section_count == 0) {
        song->section_count = 1;
        song->sections[0].index = 1;
        snprintf(song->sections[0].name, sizeof(song->sections[0].name), "Main Pattern");
        for (int g = 0; g < KO2_GROUPS; g++) {
            for (int p = 1; p < KO2_MAX_PATTERNS; p++) {
                if (song->patterns[g][p].event_count > 0) {
                    song->sections[0].patterns[g] = (uint8_t)p;
                    break;
                }
            }
        }
        song->sections[0].bars = 4;
    }

    for (int i = 0; i < song->section_count; i++) {
        ko2_section_t *sec = &song->sections[i];
        if (i < 4 && meta_sec_names[i][0] != '\0') {
            snprintf(sec->name, sizeof(sec->name), "%s", meta_sec_names[i]);
        }
        uint8_t max_b = 1;
        for (int g = 0; g < KO2_GROUPS; g++) {
            uint8_t pidx = sec->patterns[g];
            if (pidx > 0 && pidx < KO2_MAX_PATTERNS && song->patterns[g][pidx].bars > max_b) {
                max_b = song->patterns[g][pidx].bars;
            }
        }
        sec->bars = (max_b >= 1) ? max_b : 4;
    }

    if (song->song_order_len == 0) {
        for (uint8_t i = 0; i < song->section_count && i < 16; i++) {
            song->song_order[song->song_order_len++] = song->sections[i].index;
        }
    }

    if (meta_title && meta_title[0]) {
        snprintf(song->title, sizeof(song->title), "%s", meta_title);
    } else {
        char base[40];
        snprintf(base, sizeof(base), "%s", file_name);
        char *dot = strrchr(base, '.');
        if (dot) *dot = '\0';
        snprintf(song->title, sizeof(song->title), "%.38s P0%u", base, (unsigned)proj_num);
    }
    snprintf(song->key, sizeof(song->key), "%s", (meta_key && meta_key[0]) ? meta_key : "—");
    snprintf(song->vibe, sizeof(song->vibe), "%s", (meta_genre && meta_genre[0]) ? meta_genre : "SD Backup");
    return song;
}

/* -------------------- Streaming ZIP Reader -------------------- */

static uint8_t *extract_zip_entry(FILE *f, uint32_t local_off, uint16_t method,
                                  uint32_t comp_size, uint32_t uncomp_size, size_t *out_len)
{
    if (comp_size > 2 * 1024 * 1024 || uncomp_size > 4 * 1024 * 1024) return NULL;
    uint8_t lhdr[30];
    if (fseek(f, (long)local_off, SEEK_SET) != 0 || fread(lhdr, 1, 30, f) != 30) return NULL;
    if (rd_u32le(lhdr) != 0x04034B50U) return NULL;
    uint16_t nlen = rd_u16le(&lhdr[26]);
    uint16_t elen = rd_u16le(&lhdr[28]);
    if (fseek(f, (long)(local_off + 30U + nlen + elen), SEEK_SET) != 0) return NULL;

    uint8_t *comp = (uint8_t *)psram_malloc(comp_size + 1);
    if (!comp) return NULL;
    if (fread(comp, 1, comp_size, f) != comp_size) { free(comp); return NULL; }
    comp[comp_size] = 0;

    if (method == 0) { *out_len = comp_size; return comp; }
    if (method == 8) {
        size_t alloc_sz = (uncomp_size > 0) ? uncomp_size : (comp_size * 4 + 4096);
        uint8_t *out = (uint8_t *)psram_malloc(alloc_sz + 1);
        if (!out) { free(comp); return NULL; }
        size_t dlen = alloc_sz;
        int res = inflate_raw(out, &dlen, comp, comp_size);
        free(comp);
        if (res != 0) { free(out); return NULL; }
        out[dlen] = 0;
        *out_len = dlen;
        return out;
    }
    free(comp);
    return NULL;
}

size_t ko2_parse_pak_file(const char *file_path, const char *file_name, ko2_setlist_t *list)
{
    if (!file_path || !list || list->count >= KO2_MAX_SONGS) return 0;

    FILE *f = fopen(file_path, "rb");
    if (!f) return 0;

    fseek(f, 0, SEEK_END);
    long fsize_l = ftell(f);
    if (fsize_l < 22) { fclose(f); return 0; }
    size_t fsize = (size_t)fsize_l;

    size_t tail_len = (fsize > 65558) ? 65558 : fsize;
    uint8_t *tail = (uint8_t *)psram_malloc(tail_len);
    if (!tail) { fclose(f); return 0; }
    fseek(f, (long)(fsize - tail_len), SEEK_SET);
    if (fread(tail, 1, tail_len, f) != tail_len) { free(tail); fclose(f); return 0; }

    int eocd_idx = -1;
    for (int i = (int)tail_len - 22; i >= 0; i--) {
        if (rd_u32le(&tail[i]) == 0x06054B50U) { eocd_idx = i; break; }
    }
    if (eocd_idx < 0) { free(tail); fclose(f); return 0; }

    uint16_t total_entries = rd_u16le(&tail[eocd_idx + 10]);
    uint32_t cd_size = rd_u32le(&tail[eocd_idx + 12]);
    uint32_t cd_off = rd_u32le(&tail[eocd_idx + 16]);
    free(tail);

    if (cd_size == 0 || cd_size > 2 * 1024 * 1024 || cd_off + cd_size > fsize) { fclose(f); return 0; }

    uint8_t *cd = (uint8_t *)psram_malloc(cd_size);
    if (!cd) { fclose(f); return 0; }
    fseek(f, (long)cd_off, SEEK_SET);
    if (fread(cd, 1, cd_size, f) != cd_size) { free(cd); fclose(f); return 0; }

    typedef struct {
        bool found;
        uint16_t method;
        uint32_t comp_size;
        uint32_t uncomp_size;
        uint32_t local_off;
    } zip_loc_t;

    zip_loc_t meta_loc = { 0 };
    zip_loc_t proj_locs[10] = { 0 };

    size_t pos = 0;
    for (uint16_t i = 0; i < total_entries && pos + 46 <= cd_size; i++) {
        if (rd_u32le(&cd[pos]) != 0x02014B50U) break;
        uint16_t method = rd_u16le(&cd[pos + 10]);
        uint32_t comp_sz = rd_u32le(&cd[pos + 20]);
        uint32_t uncomp_sz = rd_u32le(&cd[pos + 24]);
        uint16_t nlen = rd_u16le(&cd[pos + 28]);
        uint16_t elen = rd_u16le(&cd[pos + 30]);
        uint16_t clen = rd_u16le(&cd[pos + 32]);
        uint32_t lhoff = rd_u32le(&cd[pos + 42]);

        char ename[128] = { 0 };
        size_t cp = (nlen < sizeof(ename) - 1) ? nlen : (sizeof(ename) - 1);
        if (pos + 46 + cp <= cd_size) memcpy(ename, &cd[pos + 46], cp);
        pos += 46U + nlen + elen + clen;

        const char *clean = ename;
        while (*clean == '/') clean++;

        if (strcmp(clean, "meta.json") == 0) {
            meta_loc = (zip_loc_t){ true, method, comp_sz, uncomp_sz, lhoff };
        } else if (strncmp(clean, "projects/P0", 11) == 0 && strlen(clean) == 16 &&
                   strcmp(&clean[12], ".tar") == 0) {
            int pnum = clean[11] - '0';
            if (pnum >= 1 && pnum <= 9) {
                proj_locs[pnum] = (zip_loc_t){ true, method, comp_sz, uncomp_sz, lhoff };
            }
        }
    }
    free(cd);

    char meta_title[48] = { 0 };
    char meta_key[16] = { 0 };
    char meta_genre[32] = { 0 };
    char meta_sec_names[4][24] = { { 0 } };
    bool is_single_ppak = false;

    if (meta_loc.found) {
        size_t mlen = 0;
        uint8_t *mbytes = extract_zip_entry(f, meta_loc.local_off, meta_loc.method,
                                            meta_loc.comp_size, meta_loc.uncomp_size, &mlen);
        if (mbytes) {
            cJSON *j = cJSON_Parse((const char *)mbytes);
            if (j) {
                cJSON *pt = cJSON_GetObjectItem(j, "pak_type");
                if (cJSON_IsString(pt) && strcmp(pt->valuestring, "project") == 0) is_single_ppak = true;
                cJSON *st = cJSON_GetObjectItem(j, "song_title");
                if (cJSON_IsString(st)) snprintf(meta_title, sizeof(meta_title), "%s", st->valuestring);
                cJSON *sk = cJSON_GetObjectItem(j, "song_key");
                if (cJSON_IsString(sk)) snprintf(meta_key, sizeof(meta_key), "%s", sk->valuestring);
                cJSON *sg = cJSON_GetObjectItem(j, "song_genre");
                if (cJSON_IsString(sg)) snprintf(meta_genre, sizeof(meta_genre), "%s", sg->valuestring);
                cJSON *sn = cJSON_GetObjectItem(j, "section_names");
                if (cJSON_IsArray(sn)) {
                    for (int k = 0; k < 4 && k < cJSON_GetArraySize(sn); k++) {
                        cJSON *it = cJSON_GetArrayItem(sn, k);
                        if (cJSON_IsString(it)) snprintf(meta_sec_names[k], sizeof(meta_sec_names[k]), "%s", it->valuestring);
                    }
                }
                cJSON_Delete(j);
            }
            free(mbytes);
        }
    }

    size_t added = 0;
    for (int p = 1; p <= 9 && list->count < KO2_MAX_SONGS; p++) {
        if (!proj_locs[p].found) continue;
        size_t tlen = 0;
        uint8_t *tbytes = extract_zip_entry(f, proj_locs[p].local_off, proj_locs[p].method,
                                            proj_locs[p].comp_size, proj_locs[p].uncomp_size, &tlen);
        if (!tbytes) continue;

        ko2_song_t *s = parse_project_tar(
            tbytes, tlen, (uint8_t)p, file_path, file_name,
            is_single_ppak ? meta_title : NULL,
            is_single_ppak ? meta_key : NULL,
            is_single_ppak ? meta_genre : NULL,
            meta_sec_names);
        free(tbytes);
        if (s) {
            list->songs[list->count++] = s;
            added++;
        }
    }

    fclose(f);
    ESP_LOGI(TAG, "Parsed %s -> %u song(s)", file_name, (unsigned)added);
    return added;
}

/* -------------------- Song Builder (Built-in & "+ NEW" Song Creator) -------------------- */

static void add_ev(ko2_pattern_t *pat, uint16_t tick, uint8_t pad, uint8_t vel)
{
    if (pat->event_count >= KO2_MAX_EVENTS) return;
    ko2_note_event_t *e = &pat->events[pat->event_count++];
    e->tick = tick;
    e->pad = pad;
    e->note = 60;
    e->velocity = vel;
    e->duration = 16;
}

ko2_song_t *ko2_song_create_new(const char *title, float bpm, uint8_t proj_num, int style)
{
    ko2_song_t *s = (ko2_song_t *)psram_calloc(1, sizeof(ko2_song_t));
    if (!s) return NULL;
    snprintf(s->title, sizeof(s->title), "%s", (title && title[0]) ? title : "New KO2 Jam");
    snprintf(s->key, sizeof(s->key), "F min");
    static const char *VIBES[6] = { "Berlin Techno", "Detroit Electro", "Acid Electro", "Dub Techno", "Breakbeat", "Custom Blank" };
    snprintf(s->vibe, sizeof(s->vibe), "%s", (style >= 0 && style < 6) ? VIBES[style] : "Custom");
    snprintf(s->fx_name, sizeof(s->fx_name), "DELAY");
    snprintf(s->source_file, sizeof(s->source_file), "custom");
    s->project_num = (proj_num >= 1 && proj_num <= 9) ? proj_num : 5;
    s->is_builtin = true;
    s->bpm = (bpm >= 60.0f && bpm <= 200.0f) ? bpm : 135.0f;
    s->fx_x = 0.45f;
    s->fx_y = 0.35f;

    const char *drum_names[12] = { "PERC", "TOM", "CRASH", "OHAT", "CHAT", "SHAK", "CLAP", "SNARE", "RIM", "KICK", "SUBK", "FX" };
    for (int g = 0; g < KO2_GROUPS; g++) {
        for (int p = 0; p < 12; p++) {
            s->pads[g][p].active = true;
            s->pads[g][p].midi_note = ko2_pad_to_midi_note((uint8_t)g, (uint8_t)(p + 1));
            if (g == 0) snprintf(s->pads[g][p].name, sizeof(s->pads[g][p].name), "%s", drum_names[p]);
            else snprintf(s->pads[g][p].name, sizeof(s->pads[g][p].name), "%c%02d", 'A' + g, p + 1);
        }
    }

    s->section_count = 4;
    for (int si = 0; si < 4; si++) {
        ko2_section_t *sec = &s->sections[si];
        sec->index = (uint8_t)(si + 1);
        snprintf(sec->name, sizeof(sec->name), "%s", SEC_DEF_NAMES[si]);
        sec->bars = 4;
        for (int g = 0; g < KO2_GROUPS; g++) sec->patterns[g] = (uint8_t)(si + 1);
        s->song_order[si] = (uint8_t)(si + 1);
    }
    s->song_order_len = 4;

    if (style == 5) { /* Blank slate */
        for (int sec = 1; sec <= 4; sec++) {
            for (int g = 0; g < KO2_GROUPS; g++) s->patterns[g][sec].bars = 4;
        }
        return s;
    }

    for (int sec = 1; sec <= 4; sec++) {
        ko2_pattern_t *pa = &s->patterns[0][sec];
        ko2_pattern_t *pb = &s->patterns[1][sec];
        ko2_pattern_t *pc = &s->patterns[2][sec];
        ko2_pattern_t *pd = &s->patterns[3][sec];
        pa->bars = pb->bars = pc->bars = pd->bars = 4;

        for (int bar = 0; bar < 4; bar++) {
            uint16_t bo = (uint16_t)(bar * 384);
            if (sec != 3) {
                if (style == 0 || style == 3) { /* Berlin / Dub 4x4 */
                    add_ev(pa, bo + 0, 10, 126);
                    add_ev(pa, bo + 96, 10, 124);
                    add_ev(pa, bo + 192, 10, 126);
                    add_ev(pa, bo + 288, 10, 124);
                } else if (style == 4) { /* Breakbeat */
                    add_ev(pa, bo + 0, 10, 125);
                    add_ev(pa, bo + 144, 10, 120);
                    add_ev(pa, bo + 216, 10, 124);
                    add_ev(pa, bo + 336, 10, 114);
                } else { /* Detroit / Acid Broken */
                    add_ev(pa, bo + 0, 10, 127);
                    add_ev(pa, bo + 144, 10, 122);
                    add_ev(pa, bo + 240, 10, 125);
                    if (bar % 2 == 1) add_ev(pa, bo + 312, 10, 114);
                }
            }
            if (sec >= 2) {
                add_ev(pa, bo + 96, 7, (sec == 3) ? 98 : 122);
                add_ev(pa, bo + 288, 7, (sec == 3) ? 104 : 125);
            }
            for (int st = 0; st < 16; st++) {
                uint16_t t = (uint16_t)(bo + st * 24);
                if (st == 2 || st == 6 || st == 10 || st == 14) add_ev(pa, t, (sec == 4) ? 4 : 6, 98);
                else if (st % 2 == 0) add_ev(pa, t, 5, 76);
            }
            if (sec != 3) {
                add_ev(pb, bo + 0, 10, 112);
                add_ev(pb, bo + 72, 11, 96);
                add_ev(pb, bo + 144, 10, 116);
                add_ev(pb, bo + 240, 12, 108);
                if (sec == 4) add_ev(pb, bo + 336, 9, 104);
            }
            if (sec >= 2) {
                add_ev(pc, bo + 0, 10, 102);
                add_ev(pc, bo + 192, 11, 96);
                if (sec == 4) add_ev(pc, bo + 288, 7, 115);
            }
            if (bar == 0) add_ev(pd, bo + 0, 10, 96);
            if (sec == 3 && bar == 3) add_ev(pd, bo + 192, 12, 118);
        }
    }
    return s;
}

/* -------------------- STORE ZIP + TAR .PPAK Writer (Save Edited Songs to SD!) -------------------- */

static uint32_t crc32_calc(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320U & (-(int32_t)(crc & 1U)));
    }
    return ~crc;
}

static size_t tar_append_member(uint8_t *buf, size_t cap, size_t pos,
                                const char *name, const uint8_t *data, size_t len)
{
    size_t padded = (len + 511U) & ~511U;
    if (pos + 512U + padded > cap) return pos;
    uint8_t *hdr = &buf[pos];
    memset(hdr, 0, 512);
    snprintf((char *)hdr, 100, "%s", name);
    snprintf((char *)&hdr[100], 8, "0000644");
    snprintf((char *)&hdr[124], 12, "%011o", (unsigned)len);
    hdr[156] = '0';
    memset(&hdr[148], ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; i++) sum += hdr[i];
    snprintf((char *)&hdr[148], 8, "%06o", sum);
    hdr[154] = '\0';
    hdr[155] = ' ';
    memcpy(&buf[pos + 512], data, len);
    memset(&buf[pos + 512 + len], 0, padded - len);
    return pos + 512U + padded;
}

esp_err_t ko2_save_song_ppak(const ko2_song_t *song, const char *dst_path)
{
    if (!song || !dst_path || !sd_storage_is_mounted()) return ESP_ERR_INVALID_STATE;

    const size_t tar_cap = 160 * 1024;
    uint8_t *tar = (uint8_t *)psram_calloc(1, tar_cap);
    if (!tar) return ESP_ERR_NO_MEM;
    size_t tpos = 0;

    /* 1. settings (222B) */
    uint8_t settings[222] = { 0 };
    wr_f32le(&settings[4], song->bpm);
    tpos = tar_append_member(tar, tar_cap, tpos, "settings", settings, sizeof(settings));

    /* 2. scenes (712B) */
    uint8_t scenes[712] = { 0 };
    for (int i = 0; i < song->section_count && i < 16; i++) {
        size_t o = 7 + (size_t)i * 6;
        scenes[o + 0] = song->sections[i].patterns[0];
        scenes[o + 1] = song->sections[i].patterns[1];
        scenes[o + 2] = song->sections[i].patterns[2];
        scenes[o + 3] = song->sections[i].patterns[3];
        scenes[o + 4] = 4;
        scenes[o + 5] = 4;
    }
    scenes[604] = 1;
    scenes[612] = song->song_order_len;
    for (int i = 0; i < song->song_order_len && i < 16; i++) scenes[613 + i] = song->song_order[i];
    tpos = tar_append_member(tar, tar_cap, tpos, "scenes", scenes, sizeof(scenes));

    /* 3. patterns/a..dNN */
    uint8_t pbuf[4 + KO2_MAX_EVENTS * 8];
    for (int g = 0; g < KO2_GROUPS; g++) {
        for (int pi = 1; pi < KO2_MAX_PATTERNS; pi++) {
            const ko2_pattern_t *pat = &song->patterns[g][pi];
            if (pat->event_count == 0) continue;
            uint16_t cnt = (pat->event_count > 255) ? 255 : pat->event_count;
            pbuf[0] = 0;
            pbuf[1] = (pat->bars >= 1) ? pat->bars : 4;
            pbuf[2] = (uint8_t)cnt;
            pbuf[3] = 0;
            for (uint16_t i = 0; i < cnt; i++) {
                size_t o = 4 + (size_t)i * 8;
                wr_u16le(&pbuf[o], pat->events[i].tick);
                pbuf[o + 2] = (uint8_t)((pat->events[i].pad - 1) * 8);
                pbuf[o + 3] = pat->events[i].note ? pat->events[i].note : 60;
                pbuf[o + 4] = pat->events[i].velocity;
                wr_u16le(&pbuf[o + 5], pat->events[i].duration ? pat->events[i].duration : 16);
                pbuf[o + 7] = 0;
            }
            char pname[24];
            snprintf(pname, sizeof(pname), "patterns/%c%02d", 'a' + g, pi);
            tpos = tar_append_member(tar, tar_cap, tpos, pname, pbuf, 4 + (size_t)cnt * 8);
        }
    }
    /* End-of-tar 1024 zero bytes */
    if (tpos + 1024 <= tar_cap) tpos += 1024;

    /* 4. meta.json */
    char meta_json[512];
    int mlen = snprintf(meta_json, sizeof(meta_json),
                        "{\"pak_type\":\"project\",\"device_sku\":\"TE032AS001\",\"song_title\":\"%s\","
                        "\"song_key\":\"%s\",\"song_genre\":\"%s\",\"section_names\":[\"%s\",\"%s\",\"%s\",\"%s\"]}",
                        song->title, song->key, song->vibe,
                        song->sections[0].name,
                        song->section_count > 1 ? song->sections[1].name : "Main Groove",
                        song->section_count > 2 ? song->sections[2].name : "Breakdown",
                        song->section_count > 3 ? song->sections[3].name : "Peak Climax");

    /* Write 2-entry STORE ZIP (/meta.json + /projects/P0X.tar) */
    FILE *f = fopen(dst_path, "wb");
    if (!f) { free(tar); return ESP_FAIL; }

    char tar_name[32];
    snprintf(tar_name, sizeof(tar_name), "/projects/P0%u.tar", (unsigned)song->project_num);
    const char *names[2] = { "/meta.json", tar_name };
    const uint8_t *datas[2] = { (const uint8_t *)meta_json, tar };
    size_t lens[2] = { (size_t)mlen, tpos };
    uint32_t crcs[2];
    uint32_t offs[2];

    uint32_t cur_off = 0;
    for (int i = 0; i < 2; i++) {
        offs[i] = cur_off;
        crcs[i] = crc32_calc(datas[i], lens[i]);
        uint16_t nl = (uint16_t)strlen(names[i]);
        uint8_t lh[30] = { 0 };
        wr_u32le(&lh[0], 0x04034B50U);
        wr_u16le(&lh[4], 20);
        wr_u32le(&lh[14], crcs[i]);
        wr_u32le(&lh[18], (uint32_t)lens[i]);
        wr_u32le(&lh[22], (uint32_t)lens[i]);
        wr_u16le(&lh[26], nl);
        fwrite(lh, 1, 30, f);
        fwrite(names[i], 1, nl, f);
        fwrite(datas[i], 1, lens[i], f);
        cur_off += 30U + nl + (uint32_t)lens[i];
    }

    uint32_t cd_start = cur_off;
    for (int i = 0; i < 2; i++) {
        uint16_t nl = (uint16_t)strlen(names[i]);
        uint8_t cdh[46] = { 0 };
        wr_u32le(&cdh[0], 0x02014B50U);
        wr_u16le(&cdh[4], 20);
        wr_u16le(&cdh[6], 20);
        wr_u32le(&cdh[16], crcs[i]);
        wr_u32le(&cdh[20], (uint32_t)lens[i]);
        wr_u32le(&cdh[24], (uint32_t)lens[i]);
        wr_u16le(&cdh[28], nl);
        wr_u32le(&cdh[42], offs[i]);
        fwrite(cdh, 1, 46, f);
        fwrite(names[i], 1, nl, f);
        cur_off += 46U + nl;
    }

    uint8_t eocd[22] = { 0 };
    wr_u32le(&eocd[0], 0x06054B50U);
    wr_u16le(&eocd[8], 2);
    wr_u16le(&eocd[10], 2);
    wr_u32le(&eocd[12], cur_off - cd_start);
    wr_u32le(&eocd[16], cd_start);
    fwrite(eocd, 1, 22, f);

    fclose(f);
    free(tar);
    ESP_LOGI(TAG, "Saved edited song to %s", dst_path);
    return ESP_OK;
}

static void scan_dir_into_setlist(const char *dir_path, ko2_setlist_t *list)
{
    sd_file_entry_t *files = (sd_file_entry_t *)psram_calloc(32, sizeof(sd_file_entry_t));
    if (!files) return;
    static const char *const exts[] = { ".ppak", ".pak" };
    size_t n = sd_storage_scan_dir(dir_path, exts, 2, files, 32);
    for (size_t i = 0; i < n && list->count < KO2_MAX_SONGS; i++) {
        ko2_parse_pak_file(files[i].path, files[i].name, list);
    }
    free(files);
}

size_t ko2_setlist_load_all(ko2_setlist_t *list)
{
    ko2_setlist_free(list);

    if (sd_storage_is_mounted()) {
        scan_dir_into_setlist(sd_storage_packs_dir(), list);
        scan_dir_into_setlist(sd_storage_backups_dir(), list);
    }

    if (list->count == 0) {
        ko2_song_t *s1 = ko2_song_create_new("Kraftwerk Overdrive", 135.0f, 6, 1);
        ko2_song_t *s2 = ko2_song_create_new("Tresor Subterranean", 136.0f, 7, 0);
        ko2_song_t *s3 = ko2_song_create_new("Detroit Acid Machine", 140.0f, 8, 2);
        ko2_song_t *s4 = ko2_song_create_new("Spree Dub Minimal", 126.0f, 9, 3);
        if (s1) list->songs[list->count++] = s1;
        if (s2) list->songs[list->count++] = s2;
        if (s3) list->songs[list->count++] = s3;
        if (s4) list->songs[list->count++] = s4;
    }

    return list->count;
}
