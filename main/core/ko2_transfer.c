#include "ko2_transfer.h"
#include "inflate_raw.h"
#include "ko2_sequencer.h"
#include "sd_storage.h"
#include "usb_midi_host.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "ko2_xfer";

#define MAX_ZIP_ITEMS     1050
#define DEFAULT_SR        46875U

typedef struct {
    char name[64];
    uint16_t method;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t local_off;
    bool is_project;
    uint8_t project_num;
    bool is_sound;
    uint16_t sound_slot;
    char sound_name[24];
} zip_item_t;

typedef struct {
    char name[64];
    uint32_t crc32;
    uint32_t size;
    uint32_t local_off;
} zip_wr_entry_t;

typedef struct {
    char pak_path[SD_PATH_MAX];
    uint8_t target_slot;
    bool wipe_unused;
} flash_job_t;

static SemaphoreHandle_t s_st_mux = NULL;
static ko2_transfer_status_t s_st;
static volatile bool s_cancel = false;

static void ensure_mux(void)
{
    if (!s_st_mux) s_st_mux = xSemaphoreCreateMutex();
}

static void set_status(bool active, bool finished, bool ok, uint8_t pct, const char *phase, const char *detail)
{
    ensure_mux();
    if (xSemaphoreTake(s_st_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_st.active = active;
        s_st.finished = finished;
        s_st.ok = ok;
        s_st.pct = (pct > 100) ? 100 : pct;
        if (phase) snprintf(s_st.phase, sizeof(s_st.phase), "%s", phase);
        if (detail) snprintf(s_st.detail, sizeof(s_st.detail), "%s", detail);
        xSemaphoreGive(s_st_mux);
    }
}

void ko2_transfer_get_status(ko2_transfer_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    ensure_mux();
    if (xSemaphoreTake(s_st_mux, pdMS_TO_TICKS(20)) == pdTRUE) {
        *out = s_st;
        xSemaphoreGive(s_st_mux);
    }
}

bool ko2_transfer_is_active(void)
{
    ko2_transfer_status_t st = { 0 };
    ko2_transfer_get_status(&st);
    return st.active;
}

void ko2_transfer_cancel(void)
{
    s_cancel = true;
}

static inline uint16_t rd_u16le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline void wr_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(crc & 1U)));
        }
    }
    return crc;
}

static void *psram_alloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
}

static void *psram_calloc(size_t n, size_t sz)
{
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n, sz);
}

/* ==================== 1. BACKUP FROM EP-133 -> SD CARD (.PAK) ==================== */

typedef struct {
    FILE *f;
    uint32_t crc;
    uint32_t written;
    bool write_wav_hdr;
    bool hdr_written;
    uint32_t sample_rate;
    uint16_t channels;
    uint32_t base_done;
    uint32_t total_work;
    char phase[36];
    char detail[96];
} backup_stream_ctx_t;

static void build_wav_header(uint8_t hdr[44], uint32_t pcm_len, uint32_t sr, uint16_t ch)
{
    uint32_t byte_rate = sr * ch * 2U;
    uint16_t block_align = (uint16_t)(ch * 2U);
    memcpy(&hdr[0], "RIFF", 4);
    wr_u32le(&hdr[4], 36U + pcm_len);
    memcpy(&hdr[8], "WAVE", 4);
    memcpy(&hdr[12], "fmt ", 4);
    wr_u32le(&hdr[16], 16);
    wr_u16le(&hdr[20], 1);
    wr_u16le(&hdr[22], ch);
    wr_u32le(&hdr[24], sr);
    wr_u32le(&hdr[28], byte_rate);
    wr_u16le(&hdr[32], block_align);
    wr_u16le(&hdr[34], 16);
    memcpy(&hdr[36], "data", 4);
    wr_u32le(&hdr[40], pcm_len);
}

static bool backup_chunk_cb(const uint8_t *chunk, size_t len, uint32_t offset, uint32_t total, void *vctx)
{
    (void)offset;
    backup_stream_ctx_t *ctx = (backup_stream_ctx_t *)vctx;
    if (ctx->write_wav_hdr && !ctx->hdr_written) {
        uint8_t wh[44];
        build_wav_header(wh, total, ctx->sample_rate, ctx->channels);
        if (fwrite(wh, 1, 44, ctx->f) != 44) return false;
        ctx->crc = crc32_update(ctx->crc, wh, 44);
        ctx->written += 44;
        ctx->hdr_written = true;
    }
    if (len > 0) {
        if (fwrite(chunk, 1, len, ctx->f) != len) return false;
        ctx->crc = crc32_update(ctx->crc, chunk, len);
        ctx->written += (uint32_t)len;
    }
    if (ctx->total_work > 0) {
        uint32_t pct = 5U + (uint32_t)(((uint64_t)(ctx->base_done + offset + len) * 90ULL) / ctx->total_work);
        if (pct > 95) pct = 95;
        set_status(true, false, false, (uint8_t)pct, ctx->phase, ctx->detail);
    }
    return true;
}

static bool zip_begin_entry(FILE *f, const char *name, uint32_t *out_local_off)
{
    long pos = ftell(f);
    if (pos < 0) return false;
    *out_local_off = (uint32_t)pos;
    uint16_t nl = (uint16_t)strlen(name);
    uint8_t lh[30] = { 0 };
    wr_u32le(&lh[0], 0x04034B50U);
    wr_u16le(&lh[4], 20);
    wr_u16le(&lh[26], nl);
    return (fwrite(lh, 1, 30, f) == 30 && fwrite(name, 1, nl, f) == nl);
}

static bool zip_patch_entry(FILE *f, uint32_t local_off, uint32_t crc, uint32_t size)
{
    long end_pos = ftell(f);
    if (end_pos < 0) return false;
    uint8_t patch[12];
    wr_u32le(&patch[0], crc);
    wr_u32le(&patch[4], size);
    wr_u32le(&patch[8], size);
    if (fseek(f, (long)(local_off + 14U), SEEK_SET) != 0) return false;
    if (fwrite(patch, 1, 12, f) != 12) return false;
    return (fseek(f, end_pos, SEEK_SET) == 0);
}

static bool zip_finish_archive(FILE *f, const zip_wr_entry_t *entries, size_t count)
{
    long cd_start_l = ftell(f);
    if (cd_start_l < 0) return false;
    uint32_t cd_start = (uint32_t)cd_start_l;
    uint32_t cd_size = 0;

    for (size_t i = 0; i < count; i++) {
        uint16_t nl = (uint16_t)strlen(entries[i].name);
        uint8_t cdh[46] = { 0 };
        wr_u32le(&cdh[0], 0x02014B50U);
        wr_u16le(&cdh[4], 20);
        wr_u16le(&cdh[6], 20);
        wr_u32le(&cdh[16], entries[i].crc32);
        wr_u32le(&cdh[20], entries[i].size);
        wr_u32le(&cdh[24], entries[i].size);
        wr_u16le(&cdh[28], nl);
        wr_u32le(&cdh[42], entries[i].local_off);
        if (fwrite(cdh, 1, 46, f) != 46 || fwrite(entries[i].name, 1, nl, f) != nl) return false;
        cd_size += 46U + nl;
    }

    uint8_t eocd[22] = { 0 };
    wr_u32le(&eocd[0], 0x06054B50U);
    wr_u16le(&eocd[8], (uint16_t)count);
    wr_u16le(&eocd[10], (uint16_t)count);
    wr_u32le(&eocd[12], cd_size);
    wr_u32le(&eocd[16], cd_start);
    return (fwrite(eocd, 1, 22, f) == 22);
}

static void backup_task(void *arg)
{
    (void)arg;
    ep133_node_t *proj_nodes = psram_calloc(16, sizeof(ep133_node_t));
    ep133_node_t *snd_nodes = psram_calloc(1024, sizeof(ep133_node_t));
    zip_wr_entry_t *zents = psram_calloc(MAX_ZIP_ITEMS, sizeof(zip_wr_entry_t));
    size_t zcnt = 0;
    FILE *f = NULL;
    char out_path[SD_PATH_MAX] = { 0 };
    bool ok = false;

    if (!proj_nodes || !snd_nodes || !zents) {
        set_status(false, true, false, 0, "Error", "Out of PSRAM for backup");
        goto cleanup;
    }

    set_status(true, false, false, 2, "Connecting", "Opening EP-133 SysEx FILE session...");
    if (usb_midi_ep133_init_session(NULL) != ESP_OK) {
        set_status(false, true, false, 0, "Failed", "EP-133 did not respond to SysEx INIT");
        goto cleanup;
    }

    set_status(true, false, false, 4, "Scanning KO2", "Listing projects (P01-P09) & samples...");
    size_t raw_pcnt = 0, raw_scnt = 0;
    if (usb_midi_ep133_list_nodes(EP133_NODE_PROJECTS, proj_nodes, 16, &raw_pcnt, &s_cancel) != ESP_OK ||
        usb_midi_ep133_list_nodes(EP133_NODE_SOUNDS, snd_nodes, 1024, &raw_scnt, &s_cancel) != ESP_OK) {
        set_status(false, true, false, 0, "Failed", s_cancel ? "Cancelled" : "Failed listing KO2 nodes");
        goto cleanup;
    }

    /* Filter valid projects & occupied sound slots */
    size_t pcnt = 0;
    uint32_t total_work = 1;
    for (size_t i = 0; i < raw_pcnt; i++) {
        if (proj_nodes[i].id >= EP133_NODE_FIRST_PROJECT &&
            proj_nodes[i].id <= EP133_NODE_FIRST_PROJECT + 8 * EP133_NODES_PER_PROJECT) {
            proj_nodes[pcnt++] = proj_nodes[i];
            total_work += (proj_nodes[i].size > 16384) ? proj_nodes[i].size : 16384;
        }
    }
    size_t scnt = 0;
    for (size_t i = 0; i < raw_scnt; i++) {
        if (snd_nodes[i].id >= 1 && snd_nodes[i].id <= 999 && snd_nodes[i].size > 0) {
            snd_nodes[scnt++] = snd_nodes[i];
            total_work += snd_nodes[i].size;
        }
    }

    /* Pick unique backup filename on SD */
    for (int n = 1; n < 1000; n++) {
        snprintf(out_path, sizeof(out_path), "%s/EP-133_HW_Backup_%03d.pak", sd_storage_backups_dir(), n);
        struct stat st;
        if (stat(out_path, &st) != 0) break;
    }
    f = fopen(out_path, "wb");
    if (!f) {
        set_status(false, true, false, 0, "Error", "Failed creating backup file on SD");
        goto cleanup;
    }

    uint32_t done_bytes = 0;

    /* 1. Pull Projects P01..P09 */
    for (size_t i = 0; i < pcnt && zcnt < MAX_ZIP_ITEMS; i++) {
        if (s_cancel) { set_status(false, true, false, 0, "Cancelled", "Backup cancelled"); goto cleanup; }
        uint8_t pnum = (uint8_t)(((proj_nodes[i].id - EP133_NODE_FIRST_PROJECT) / EP133_NODES_PER_PROJECT) + 1U);
        char zname[64];
        snprintf(zname, sizeof(zname), "/projects/P0%u.tar", (unsigned)pnum);

        uint32_t lhoff = 0;
        if (!zip_begin_entry(f, zname, &lhoff)) goto io_fail;

        backup_stream_ctx_t bctx = {
            .f = f, .crc = 0xFFFFFFFFU, .written = 0,
            .write_wav_hdr = false, .hdr_written = false,
            .base_done = done_bytes, .total_work = total_work,
        };
        snprintf(bctx.phase, sizeof(bctx.phase), "Projects (%u/%u)", (unsigned)(i + 1), (unsigned)pcnt);
        snprintf(bctx.detail, sizeof(bctx.detail), "Reading P0%u.tar from KO2...", (unsigned)pnum);
        set_status(true, false, false, (uint8_t)(5 + ((uint64_t)done_bytes * 90ULL) / total_work), bctx.phase, bctx.detail);

        uint32_t rsz = 0;
        if (usb_midi_ep133_file_read(proj_nodes[i].id, backup_chunk_cb, &bctx, &rsz, &s_cancel) != ESP_OK) {
            set_status(false, true, false, 0, "Failed", s_cancel ? "Cancelled" : "Error reading project TAR");
            goto cleanup;
        }
        uint32_t final_crc = ~bctx.crc;
        if (!zip_patch_entry(f, lhoff, final_crc, bctx.written)) goto io_fail;

        snprintf(zents[zcnt].name, sizeof(zents[zcnt].name), "%s", zname);
        zents[zcnt].crc32 = final_crc;
        zents[zcnt].size = bctx.written;
        zents[zcnt].local_off = lhoff;
        zcnt++;
        done_bytes += (rsz > 16384) ? rsz : 16384;
    }

    /* 2. Pull Occupied Samples -> standard WAVs */
    for (size_t i = 0; i < scnt && zcnt < MAX_ZIP_ITEMS; i++) {
        if (s_cancel) { set_status(false, true, false, 0, "Cancelled", "Backup cancelled"); goto cleanup; }
        uint16_t slot = snd_nodes[i].id;
        uint32_t sr = DEFAULT_SR;
        uint16_t ch = 1;
        char sname[24];
        snprintf(sname, sizeof(sname), "snd%03u", (unsigned)slot);

        char mjson[256] = { 0 };
        if (usb_midi_ep133_get_meta(slot, mjson, sizeof(mjson)) == ESP_OK && mjson[0] == '{') {
            cJSON *j = cJSON_Parse(mjson);
            if (j) {
                cJSON *jsr = cJSON_GetObjectItem(j, "samplerate");
                if (cJSON_IsNumber(jsr) && jsr->valueint >= 8000) sr = (uint32_t)jsr->valueint;
                cJSON *jch = cJSON_GetObjectItem(j, "channels");
                if (cJSON_IsNumber(jch) && (jch->valueint == 1 || jch->valueint == 2)) ch = (uint16_t)jch->valueint;
                cJSON *jnm = cJSON_GetObjectItem(j, "name");
                if (cJSON_IsString(jnm) && jnm->valuestring[0]) {
                    size_t w = 0;
                    for (size_t k = 0; jnm->valuestring[k] && w < 20; k++) {
                        char c = jnm->valuestring[k];
                        if (isalnum((unsigned char)c) || c == ' ' || c == '_' || c == '-') sname[w++] = c;
                    }
                    if (w > 0) sname[w] = '\0';
                }
                cJSON_Delete(j);
            }
        }

        char zname[64];
        snprintf(zname, sizeof(zname), "/sounds/%03u %s.wav", (unsigned)slot, sname);
        uint32_t lhoff = 0;
        if (!zip_begin_entry(f, zname, &lhoff)) goto io_fail;

        backup_stream_ctx_t bctx = {
            .f = f, .crc = 0xFFFFFFFFU, .written = 0,
            .write_wav_hdr = true, .hdr_written = false,
            .sample_rate = sr, .channels = ch,
            .base_done = done_bytes, .total_work = total_work,
        };
        snprintf(bctx.phase, sizeof(bctx.phase), "Samples (%u/%u)", (unsigned)(i + 1), (unsigned)scnt);
        snprintf(bctx.detail, sizeof(bctx.detail), "Slot %03u %s (%u KB)", (unsigned)slot, sname, (unsigned)(snd_nodes[i].size / 1024U));
        set_status(true, false, false, (uint8_t)(5 + ((uint64_t)done_bytes * 90ULL) / total_work), bctx.phase, bctx.detail);

        uint32_t rsz = 0;
        if (usb_midi_ep133_file_read(slot, backup_chunk_cb, &bctx, &rsz, &s_cancel) != ESP_OK) {
            set_status(false, true, false, 0, "Failed", s_cancel ? "Cancelled" : "Error reading sample");
            goto cleanup;
        }
        uint32_t final_crc = ~bctx.crc;
        if (!zip_patch_entry(f, lhoff, final_crc, bctx.written)) goto io_fail;

        snprintf(zents[zcnt].name, sizeof(zents[zcnt].name), "%s", zname);
        zents[zcnt].crc32 = final_crc;
        zents[zcnt].size = bctx.written;
        zents[zcnt].local_off = lhoff;
        zcnt++;
        done_bytes += snd_nodes[i].size;
    }

    /* 3. Append /meta.json & finish ZIP */
    if (zcnt < MAX_ZIP_ITEMS) {
        const char *meta =
            "{\"info\":\"teenage engineering - pak file\",\"pak_version\":1,\"pak_type\":\"backup\","
            "\"pak_release\":\"1.2.3\",\"device_name\":\"EP-133 KO2\",\"device_sku\":\"TE032AS001\","
            "\"device_version\":\"2.5.1\",\"author\":\"KO2 Studio P4\"}";
        size_t mlen = strlen(meta);
        uint32_t lhoff = 0;
        if (!zip_begin_entry(f, "/meta.json", &lhoff)) goto io_fail;
        if (fwrite(meta, 1, mlen, f) != mlen) goto io_fail;
        uint32_t mcrc = ~crc32_update(0xFFFFFFFFU, (const uint8_t *)meta, mlen);
        if (!zip_patch_entry(f, lhoff, mcrc, (uint32_t)mlen)) goto io_fail;
        snprintf(zents[zcnt].name, sizeof(zents[zcnt].name), "/meta.json");
        zents[zcnt].crc32 = mcrc;
        zents[zcnt].size = (uint32_t)mlen;
        zents[zcnt].local_off = lhoff;
        zcnt++;
    }

    set_status(true, false, false, 98, "Finalizing", "Writing .pak ZIP index to SD...");
    if (!zip_finish_archive(f, zents, zcnt)) goto io_fail;
    fclose(f);
    f = NULL;

    ok = true;
    ko2_seq_rescan_setlist();
    char done_msg[96];
    snprintf(done_msg, sizeof(done_msg), "Saved %u projs & %u WAVs -> %s",
             (unsigned)pcnt, (unsigned)scnt, strrchr(out_path, '/') ? strrchr(out_path, '/') + 1 : out_path);
    set_status(false, true, true, 100, "Backup Complete!", done_msg);
    ESP_LOGI(TAG, "%s", done_msg);
    goto cleanup;

io_fail:
    set_status(false, true, false, 0, "SD Error", "Write error while saving .pak");

cleanup:
    if (f) fclose(f);
    if (!ok && out_path[0]) remove(out_path);
    free(proj_nodes);
    free(snd_nodes);
    free(zents);
    usb_midi_ep133_release_session();
    vTaskDelete(NULL);
}

/* ==================== 2. FLASH .PAK / SEND .PPAK SONG TO EP-133 ==================== */

static uint8_t *extract_zip_item(FILE *f, const zip_item_t *it, size_t *out_len)
{
    if (it->comp_size > 12 * 1024 * 1024 || it->uncomp_size > 16 * 1024 * 1024) return NULL;
    uint8_t lh[30];
    if (fseek(f, (long)it->local_off, SEEK_SET) != 0 || fread(lh, 1, 30, f) != 30) return NULL;
    if (rd_u32le(lh) != 0x04034B50U) return NULL;
    uint16_t nl = rd_u16le(&lh[26]);
    uint16_t el = rd_u16le(&lh[28]);
    if (fseek(f, (long)(it->local_off + 30U + nl + el), SEEK_SET) != 0) return NULL;

    uint8_t *comp = psram_alloc(it->comp_size + 1);
    if (!comp) return NULL;
    if (fread(comp, 1, it->comp_size, f) != it->comp_size) { free(comp); return NULL; }
    comp[it->comp_size] = 0;

    if (it->method == 0) {
        *out_len = it->comp_size;
        return comp;
    }
    if (it->method == 8) {
        size_t cap = (it->uncomp_size > 0) ? it->uncomp_size : (it->comp_size * 4 + 4096);
        uint8_t *out = psram_alloc(cap + 1);
        if (!out) { free(comp); return NULL; }
        size_t dlen = cap;
        int rc = inflate_raw(out, &dlen, comp, it->comp_size);
        free(comp);
        if (rc != 0) { free(out); return NULL; }
        out[dlen] = 0;
        *out_len = dlen;
        return out;
    }
    free(comp);
    return NULL;
}

static bool parse_wav_pcm(const uint8_t *wav, size_t len, const uint8_t **out_pcm, size_t *out_pcm_len,
                          uint32_t *out_sr, uint16_t *out_ch)
{
    if (!wav || len < 44) return false;
    if (memcmp(wav, "RIFF", 4) != 0 || memcmp(&wav[8], "WAVE", 4) != 0) return false;
    uint32_t sr = DEFAULT_SR;
    uint16_t ch = 1;
    const uint8_t *pcm = NULL;
    size_t pcm_len = 0;

    size_t off = 12;
    while (off + 8 <= len) {
        uint32_t csz = rd_u32le(&wav[off + 4]);
        size_t dstart = off + 8;
        size_t dend = (dstart + csz <= len) ? (dstart + csz) : len;
        if (memcmp(&wav[off], "fmt ", 4) == 0 && csz >= 16 && dstart + 16 <= len) {
            if (rd_u16le(&wav[dstart]) != 1) return false; /* PCM only */
            ch = rd_u16le(&wav[dstart + 2]);
            sr = rd_u32le(&wav[dstart + 4]);
        } else if (memcmp(&wav[off], "data", 4) == 0) {
            pcm = &wav[dstart];
            pcm_len = dend - dstart;
        }
        off = dstart + csz + (csz & 1U);
    }
    if (!pcm || pcm_len == 0) return false;
    *out_pcm = pcm;
    *out_pcm_len = pcm_len;
    *out_sr = (sr >= 8000) ? sr : DEFAULT_SR;
    *out_ch = (ch == 2) ? 2 : 1;
    return true;
}

typedef struct {
    uint32_t base_sent;
    uint32_t total_bytes;
    char phase[36];
    char detail[96];
} flash_prog_ctx_t;

static void flash_prog_cb(uint32_t done, uint32_t total, void *vctx)
{
    (void)total;
    flash_prog_ctx_t *ctx = (flash_prog_ctx_t *)vctx;
    if (ctx->total_bytes > 0) {
        uint32_t pct = 12U + (uint32_t)(((uint64_t)(ctx->base_sent + done) * 80ULL) / ctx->total_bytes);
        if (pct > 92) pct = 92;
        set_status(true, false, false, (uint8_t)pct, ctx->phase, ctx->detail);
    }
}

static void flash_task(void *arg)
{
    flash_job_t *job = (flash_job_t *)arg;
    zip_item_t *items = psram_calloc(MAX_ZIP_ITEMS, sizeof(zip_item_t));
    ep133_node_t *existing = psram_calloc(1024, sizeof(ep133_node_t));
    FILE *f = NULL;

    if (!items || !existing) {
        set_status(false, true, false, 0, "Error", "Out of PSRAM");
        goto cleanup;
    }

    set_status(true, false, false, 2, "Reading Archive", "Parsing .pak/.ppak index on SD...");
    f = fopen(job->pak_path, "rb");
    if (!f) {
        set_status(false, true, false, 0, "Error", "Cannot open archive on SD");
        goto cleanup;
    }

    fseek(f, 0, SEEK_END);
    long flen_l = ftell(f);
    if (flen_l < 22) { set_status(false, true, false, 0, "Error", "Invalid ZIP archive"); goto cleanup; }
    size_t flen = (size_t)flen_l;

    size_t tail_len = (flen > 65558) ? 65558 : flen;
    uint8_t *tail = psram_alloc(tail_len);
    if (!tail) { set_status(false, true, false, 0, "Error", "Out of memory"); goto cleanup; }
    fseek(f, (long)(flen - tail_len), SEEK_SET);
    if (fread(tail, 1, tail_len, f) != tail_len) { free(tail); set_status(false, true, false, 0, "Error", "Read failed"); goto cleanup; }

    int eocd = -1;
    for (int i = (int)tail_len - 22; i >= 0; i--) {
        if (rd_u32le(&tail[i]) == 0x06054B50U) { eocd = i; break; }
    }
    if (eocd < 0) { free(tail); set_status(false, true, false, 0, "Error", "Missing ZIP EOCD"); goto cleanup; }

    uint16_t ztotal = rd_u16le(&tail[eocd + 10]);
    uint32_t cd_sz = rd_u32le(&tail[eocd + 12]);
    uint32_t cd_off = rd_u32le(&tail[eocd + 16]);
    free(tail);

    if (cd_sz == 0 || cd_sz > 2 * 1024 * 1024 || cd_off + cd_sz > flen) {
        set_status(false, true, false, 0, "Error", "Corrupt ZIP central directory");
        goto cleanup;
    }
    uint8_t *cd = psram_alloc(cd_sz);
    if (!cd) { set_status(false, true, false, 0, "Error", "Out of memory"); goto cleanup; }
    fseek(f, (long)cd_off, SEEK_SET);
    if (fread(cd, 1, cd_sz, f) != cd_sz) { free(cd); set_status(false, true, false, 0, "Error", "CD read failed"); goto cleanup; }

    size_t item_cnt = 0, proj_cnt = 0, snd_cnt = 0;
    uint32_t total_bytes = 1;
    size_t pos = 0;
    for (uint16_t i = 0; i < ztotal && pos + 46 <= cd_sz && item_cnt < MAX_ZIP_ITEMS; i++) {
        if (rd_u32le(&cd[pos]) != 0x02014B50U) break;
        uint16_t method = rd_u16le(&cd[pos + 10]);
        uint32_t csz = rd_u32le(&cd[pos + 20]);
        uint32_t usz = rd_u32le(&cd[pos + 24]);
        uint16_t nl = rd_u16le(&cd[pos + 28]);
        uint16_t el = rd_u16le(&cd[pos + 30]);
        uint16_t cl = rd_u16le(&cd[pos + 32]);
        uint32_t loff = rd_u32le(&cd[pos + 42]);

        char ename[128] = { 0 };
        size_t cp = (nl < sizeof(ename) - 1) ? nl : (sizeof(ename) - 1);
        if (pos + 46 + cp <= cd_sz) memcpy(ename, &cd[pos + 46], cp);
        pos += 46U + nl + el + cl;

        const char *clean = ename;
        while (*clean == '/' || *clean == '\\') clean++;

        if (strncasecmp(clean, "projects/P0", 11) == 0 && strlen(clean) == 16 && strcasecmp(&clean[12], ".tar") == 0) {
            int pnum = clean[11] - '0';
            if (pnum >= 1 && pnum <= 9) {
                zip_item_t *it = &items[item_cnt++];
                snprintf(it->name, sizeof(it->name), "%s", clean);
                it->method = method; it->comp_size = csz; it->uncomp_size = usz; it->local_off = loff;
                it->is_project = true; it->project_num = (uint8_t)pnum;
                proj_cnt++;
                total_bytes += usz;
            }
        } else if (strncasecmp(clean, "sounds/", 7) == 0) {
            const char *fn = clean + 7;
            size_t fnlen = strlen(fn);
            if (fnlen > 4 && strcasecmp(fn + fnlen - 4, ".wav") == 0) {
                int slot = atoi(fn);
                if (slot >= 1 && slot <= 999) {
                    zip_item_t *it = &items[item_cnt++];
                    snprintf(it->name, sizeof(it->name), "%s", clean);
                    it->method = method; it->comp_size = csz; it->uncomp_size = usz; it->local_off = loff;
                    it->is_sound = true; it->sound_slot = (uint16_t)slot;
                    const char *nm = fn;
                    while (*nm && isdigit((unsigned char)*nm)) nm++;
                    while (*nm == ' ' || *nm == '_') nm++;
                    size_t w = 0;
                    while (*nm && nm < fn + fnlen - 4 && w < 20) {
                        if (isalnum((unsigned char)*nm) || *nm == ' ' || *nm == '_' || *nm == '-') it->sound_name[w++] = *nm;
                        nm++;
                    }
                    if (w == 0) snprintf(it->sound_name, sizeof(it->sound_name), "snd%03d", slot);
                    else it->sound_name[w] = '\0';
                    snd_cnt++;
                    total_bytes += usz;
                }
            }
        }
    }
    free(cd);

    if (proj_cnt == 0 && snd_cnt == 0) {
        set_status(false, true, false, 0, "Error", "Archive has no projects or WAVs");
        goto cleanup;
    }

    set_status(true, false, false, 5, "Connecting KO2", "Initializing EP-133 SysEx session...");
    if (usb_midi_ep133_init_session(NULL) != ESP_OK) {
        set_status(false, true, false, 0, "Failed", "EP-133 did not reply to SysEx INIT");
        goto cleanup;
    }

    /* Optional full-restore wipe of unused sound slots (only when flashing multi-project .pak) */
    if (job->wipe_unused && proj_cnt > 1) {
        set_status(true, false, false, 7, "Scanning KO2", "Checking old sound slots to free...");
        size_t ex_cnt = 0;
        if (usb_midi_ep133_list_nodes(EP133_NODE_SOUNDS, existing, 1024, &ex_cnt, &s_cancel) == ESP_OK) {
            for (size_t i = 0; i < ex_cnt; i++) {
                if (s_cancel) { set_status(false, true, false, 0, "Cancelled", "Flash cancelled"); goto cleanup; }
                uint16_t slot = existing[i].id;
                if (slot < 1 || slot > 999) continue;
                bool wanted = false;
                for (size_t k = 0; k < item_cnt; k++) {
                    if (items[k].is_sound && items[k].sound_slot == slot) { wanted = true; break; }
                }
                if (!wanted) {
                    char dbuf[64];
                    snprintf(dbuf, sizeof(dbuf), "Freeing unused slot %03u...", (unsigned)slot);
                    set_status(true, false, false, (uint8_t)(8 + (i * 4) / (ex_cnt ? ex_cnt : 1)), "Cleaning Flash", dbuf);
                    usb_midi_ep133_file_delete(slot);
                }
            }
        }
    }

    /* 1. Upload Sounds */
    uint32_t sent_bytes = 0;
    size_t snd_done = 0;
    for (size_t i = 0; i < item_cnt; i++) {
        if (!items[i].is_sound) continue;
        if (s_cancel) { set_status(false, true, false, 0, "Cancelled", "Flash cancelled"); goto cleanup; }
        snd_done++;
        size_t wlen = 0;
        uint8_t *wav = extract_zip_item(f, &items[i], &wlen);
        if (!wav) continue;

        const uint8_t *pcm = NULL;
        size_t pcm_len = 0;
        uint32_t sr = DEFAULT_SR;
        uint16_t ch = 1;
        if (parse_wav_pcm(wav, wlen, &pcm, &pcm_len, &sr, &ch)) {
            char fname[16];
            snprintf(fname, sizeof(fname), "%03u.pcm", (unsigned)items[i].sound_slot);
            flash_prog_ctx_t pctx = { .base_sent = sent_bytes, .total_bytes = total_bytes };
            snprintf(pctx.phase, sizeof(pctx.phase), "Samples (%u/%u)", (unsigned)snd_done, (unsigned)snd_cnt);
            snprintf(pctx.detail, sizeof(pctx.detail), "Slot %03u %s (%u KB)",
                     (unsigned)items[i].sound_slot, items[i].sound_name, (unsigned)(pcm_len / 1024U));
            set_status(true, false, false, (uint8_t)(12 + ((uint64_t)sent_bytes * 80ULL) / total_bytes), pctx.phase, pctx.detail);

            esp_err_t werr = usb_midi_ep133_file_write(
                items[i].sound_slot, pcm, pcm_len,
                EP133_NODE_SOUNDS, fname, EP133_FLAG_SOUND_FILE,
                flash_prog_cb, &pctx, &s_cancel);
            if (werr == ESP_OK) {
                char meta[128];
                snprintf(meta, sizeof(meta), "{\"samplerate\":%u,\"channels\":%u,\"format\":\"s16\",\"name\":\"%s\"}",
                         (unsigned)sr, (unsigned)ch, items[i].sound_name);
                usb_midi_ep133_set_meta(items[i].sound_slot, meta);
            } else {
                free(wav);
                set_status(false, true, false, 0, "Failed", s_cancel ? "Cancelled" : "Error writing sample to KO2");
                goto cleanup;
            }
        }
        sent_bytes += items[i].uncomp_size;
        free(wav);
    }

    /* 2. Upload Project TARs */
    size_t proj_done = 0;
    uint8_t first_proj = 1;
    for (size_t i = 0; i < item_cnt; i++) {
        if (!items[i].is_project) continue;
        if (s_cancel) { set_status(false, true, false, 0, "Cancelled", "Flash cancelled"); goto cleanup; }
        proj_done++;
        uint8_t pnum = (proj_cnt == 1 && job->target_slot >= 1 && job->target_slot <= 9)
                           ? job->target_slot : items[i].project_num;
        if (proj_done == 1) first_proj = pnum;

        size_t tlen = 0;
        uint8_t *tar = extract_zip_item(f, &items[i], &tlen);
        if (!tar) continue;

        uint16_t fid = (uint16_t)(EP133_NODE_FIRST_PROJECT + (uint16_t)(pnum - 1U) * EP133_NODES_PER_PROJECT);
        char pname[8];
        snprintf(pname, sizeof(pname), "%02u", (unsigned)pnum);

        flash_prog_ctx_t pctx = { .base_sent = sent_bytes, .total_bytes = total_bytes };
        snprintf(pctx.phase, sizeof(pctx.phase), "Projects (%u/%u)", (unsigned)proj_done, (unsigned)proj_cnt);
        snprintf(pctx.detail, sizeof(pctx.detail), "Flashing P%s.tar (%u KB)...", pname, (unsigned)(tlen / 1024U));
        set_status(true, false, false, (uint8_t)(12 + ((uint64_t)sent_bytes * 80ULL) / total_bytes), pctx.phase, pctx.detail);

        esp_err_t werr = usb_midi_ep133_file_write(
            fid, tar, tlen,
            EP133_NODE_PROJECTS, pname, EP133_FLAG_PROJECT_DIR,
            flash_prog_cb, &pctx, &s_cancel);
        free(tar);
        if (werr != ESP_OK) {
            set_status(false, true, false, 0, "Failed", s_cancel ? "Cancelled" : "Error writing project TAR");
            goto cleanup;
        }
        sent_bytes += items[i].uncomp_size;
    }

    /* 3. Reload Project on EP-133 hardware */
    char rmsg[80];
    snprintf(rmsg, sizeof(rmsg), "Reloading Project P0%u on EP-133...", (unsigned)first_proj);
    set_status(true, false, false, 95, "Reloading KO2", rmsg);
    usb_midi_ep133_reload_project(first_proj, true);
    vTaskDelay(pdMS_TO_TICKS(1500));

    /* Auto-load the flashed .pak as active Setlist (for multi-project backups) so P01..P09 match hardware 1:1! */
    if (proj_cnt > 1) {
        ko2_seq_load_pak_file(job->pak_path);
    } else if (job->target_slot >= 1 && job->target_slot <= 9) {
        ko2_seq_set_active_song_slot(job->target_slot);
    }

    char okmsg[96];
    snprintf(okmsg, sizeof(okmsg), "Flashed %u proj(s) & %u WAV(s) -> Active P0%u!",
             (unsigned)proj_done, (unsigned)snd_done, (unsigned)first_proj);
    set_status(false, true, true, 100, "Flash Complete!", okmsg);
    ESP_LOGI(TAG, "%s", okmsg);

cleanup:
    if (f) fclose(f);
    free(items);
    free(existing);
    free(job);
    usb_midi_ep133_release_session();
    vTaskDelete(NULL);
}

esp_err_t ko2_transfer_start_backup(void)
{
    if (!usb_midi_is_connected() || !sd_storage_is_mounted()) return ESP_ERR_INVALID_STATE;
    if (!usb_midi_ep133_acquire_session()) return ESP_ERR_INVALID_STATE;
    s_cancel = false;
    set_status(true, false, false, 1, "Starting Backup", "Preparing EP-133 hardware backup...");
    if (xTaskCreate(backup_task, "ko2_backup", 8192, NULL, 4, NULL) != pdTRUE) {
        usb_midi_ep133_release_session();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ko2_transfer_start_flash(const char *pak_path, uint8_t target_slot_override, bool wipe_unused_sounds)
{
    if (!pak_path || !pak_path[0] || !usb_midi_is_connected() || !sd_storage_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!usb_midi_ep133_acquire_session()) return ESP_ERR_INVALID_STATE;
    flash_job_t *job = calloc(1, sizeof(flash_job_t));
    if (!job) {
        usb_midi_ep133_release_session();
        return ESP_ERR_NO_MEM;
    }
    snprintf(job->pak_path, sizeof(job->pak_path), "%s", pak_path);
    job->target_slot = target_slot_override;
    job->wipe_unused = wipe_unused_sounds;
    s_cancel = false;
    set_status(true, false, false, 1, "Starting Flash", "Preparing EP-133 hardware transfer...");
    if (xTaskCreate(flash_task, "ko2_flash", 8192, job, 4, NULL) != pdTRUE) {
        free(job);
        usb_midi_ep133_release_session();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
