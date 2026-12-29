#include "wifi_manager.h"
#include "sd_storage.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_mgr";

#define NVS_NS_WIFI        "ko2_wifi"
#define DEFAULT_SYNOLOGY   "http://192.168.178.193:8133"

static SemaphoreHandle_t s_mux = NULL;
static wifi_mgr_status_t s_status;
static httpd_handle_t s_httpd = NULL;
static bool s_wifi_started = false;
static bool s_sync_busy = false;
static bool s_want_connect = false;
static int s_retry_cnt = 0;

static void url_decode(char *dst, const char *src, size_t dst_len)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_len; i++) {
        if (src[i] == '%' && isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = { src[i + 1], src[i + 2], '\0' };
            dst[j++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (src[i] == '+') {
            dst[j++] = ' ';
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static bool sanitize_filename(const char *in, char *out, size_t out_len)
{
    if (!in || !in[0]) return false;
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j + 1 < out_len; i++) {
        char c = in[i];
        if (c == '/' || c == '\\') { j = 0; continue; }
        if ((unsigned char)c >= 0x20 && c != ':' && c != '*' && c != '?' &&
            c != '"' && c != '<' && c != '>' && c != '|') {
            out[j++] = c;
        }
    }
    out[j] = '\0';
    return j > 0 && out[0] != '.';
}

/* Safely turn a relative path like "/KO2/samples/Drums/kick.wav" into "/sdcard/KO2/samples/Drums/kick.wav" */
static bool resolve_sd_rel_path(const char *rel_in, char *out_abs, size_t out_len)
{
    if (!rel_in) rel_in = "/";
    char clean[224] = { 0 };
    size_t j = 0;
    for (size_t i = 0; rel_in[i] != '\0' && j + 1 < sizeof(clean); i++) {
        char c = (rel_in[i] == '\\') ? '/' : rel_in[i];
        if (c == '/' && j > 0 && clean[j - 1] == '/') continue;
        if ((unsigned char)c < 0x20 || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') continue;
        clean[j++] = c;
    }
    clean[j] = '\0';
    if (strstr(clean, "..") != NULL) return false;

    const char *p = clean;
    while (*p == '/') p++;
    int n;
    if (*p == '\0') {
        n = snprintf(out_abs, out_len, "%s", sd_storage_mount_point());
    } else {
        n = snprintf(out_abs, out_len, "%s/%s", sd_storage_mount_point(), p);
    }
    return (n > 0 && (size_t)n < out_len);
}

static bool resolve_query_path(httpd_req_t *req, char *out_abs, size_t out_len)
{
    char query[384] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return resolve_sd_rel_path("/", out_abs, out_len);
    }

    char path_enc[256] = { 0 };
    if (httpd_query_key_value(query, "path", path_enc, sizeof(path_enc)) == ESP_OK) {
        char path_dec[256] = { 0 };
        url_decode(path_dec, path_enc, sizeof(path_dec));
        return resolve_sd_rel_path(path_dec, out_abs, out_len);
    }

    /* Legacy ?dir=packs|vj&name=... compatibility */
    char dir_q[24] = "packs";
    char name_enc[160] = { 0 };
    char name_dec[128] = { 0 };
    char safe[128] = { 0 };
    httpd_query_key_value(query, "dir", dir_q, sizeof(dir_q));
    if (httpd_query_key_value(query, "name", name_enc, sizeof(name_enc)) != ESP_OK) {
        return false;
    }
    url_decode(name_dec, name_enc, sizeof(name_dec));
    if (!sanitize_filename(name_dec, safe, sizeof(safe))) return false;

    const char *base = sd_storage_packs_dir();
    if (strcmp(dir_q, "vj") == 0) base = sd_storage_vj_dir();
    else if (strcmp(dir_q, "backups") == 0) base = sd_storage_backups_dir();
    else if (strcmp(dir_q, "samples") == 0) base = sd_storage_samples_dir();
    else if (strcmp(dir_q, "pictures") == 0) base = sd_storage_pictures_dir();
    else if (strcmp(dir_q, "videos") == 0) base = sd_storage_videos_dir();
    else if (strcmp(dir_q, "notes") == 0) base = sd_storage_notes_dir();
    else if (strcmp(dir_q, "music") == 0) base = sd_storage_music_dir();
    int n = snprintf(out_abs, out_len, "%s/%s", base, safe);
    return (n > 0 && (size_t)n < out_len);
}

/* -------------------- Embedded LAN Web Studio + SD Explorer -------------------- */

static const char *WEB_STUDIO_HTML =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>KO2 Studio P4 // SD Explorer & Uploader</title>"
    "<style>"
    "body{margin:0;padding:22px;background:#0E1015;color:#F3F5F9;font-family:system-ui,sans-serif;max-width:960px;margin:auto}"
    "h1{margin:0 0 6px;font-size:22px;letter-spacing:1px} .sub{color:#95A0B8;margin-bottom:16px;font-size:13px}"
    ".card{background:#171B24;border:1px solid #2A3244;border-radius:14px;padding:16px;margin-bottom:14px}"
    ".row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}"
    "button,input[type=file],input[type=text]{background:#1F2533;color:#F3F5F9;border:1px solid #2A3244;border-radius:8px;padding:8px 12px;font-size:13px}"
    "button{cursor:pointer} button.pri{background:#FF5722;border-color:#FF5722;font-weight:700}"
    "button.sec{border-color:#00E5FF;color:#00E5FF} button.warn{border-color:#FFB300;color:#FFB300}"
    "ul{list-style:none;padding:0;margin:10px 0 0} li{display:flex;justify-content:space-between;align-items:center;padding:8px 10px;border-bottom:1px solid #232A3A;font-size:13px}"
    ".dir{color:#FFB300;font-weight:600;cursor:pointer} #st{margin-top:8px;color:#00E676;font-family:monospace;font-size:12px}"
    "</style></head><body>"
    "<h1>KO2 STUDIO P4 // SD EXPLORER</h1>"
    "<div class='sub'>Browse & upload to KO2, Pictures, Videos, Notes, and Music directly on the ESP32-P4 microSD.</div>"
    "<div class='card'><div class='row'>"
    "<button onclick=\"go('/')\">ROOT</button>"
    "<button class='pri' onclick=\"go('/KO2/packs')\">KO2 Packs</button>"
    "<button class='pri' onclick=\"go('/KO2/backups')\">KO2 Backups</button>"
    "<button class='sec' onclick=\"go('/KO2/samples')\">KO2 Samples</button>"
    "<button class='sec' onclick=\"go('/KO2/vj')\">VJ Clips</button>"
    "<button onclick=\"go('/Pictures')\">Pictures</button>"
    "<button onclick=\"go('/Videos')\">Videos</button>"
    "<button onclick=\"go('/Notes')\">Notes</button>"
    "<button onclick=\"go('/Music')\">Music</button>"
    "</div></div>"
    "<div class='card'><div class='row'>"
    "<input id='file' type='file' multiple>"
    "<button class='pri' onclick='up()'>UPLOAD HERE</button>"
    "<input id='newdir' type='text' placeholder='New folder name'>"
    "<button onclick='mk()'>+ FOLDER</button>"
    "<button class='sec' onclick='syncNas()'>SYNC SYNOLOGY</button>"
    "<button class='warn' onclick='fmt()'>FORMAT FAT32</button>"
    "</div><div id='st'>Ready.</div></div>"
    "<div class='card'><div class='row' style='justify-content:space-between'>"
    "<strong id='curpath'>/</strong><button onclick='upDir()'>.. UP</button></div>"
    "<ul id='items'></ul></div>"
    "<script>"
    "let cur='/';"
    "async function go(p){"
    "  cur=p||'/'; document.getElementById('curpath').textContent=cur;"
    "  const r=await fetch('/api/ls?path='+encodeURIComponent(cur)); const d=await r.json();"
    "  document.getElementById('st').textContent=d.sd_mounted?`SD OK: ${d.free_mb} MB free / ${d.total_mb} MB`:'SD NOT MOUNTED';"
    "  const ul=document.getElementById('items'); ul.innerHTML='';"
    "  (d.entries||[]).forEach(e=>{"
    "    const li=document.createElement('li');"
    "    const full=(cur==='/'?'':cur)+'/'+e.name;"
    "    if(e.is_dir){"
    "      li.innerHTML=`<span class='dir' onclick=\"go('${full.replace(/'/g,\"\\\\'\")}')\">[DIR] ${e.name}</span><button onclick=\"del('${encodeURIComponent(full)}')\">DEL</button>`;"
    "    }else{"
    "      li.innerHTML=`<span>${e.name} (${(e.size/1024).toFixed(1)} KB)</span><button onclick=\"del('${encodeURIComponent(full)}')\">DEL</button>`;"
    "    } ul.appendChild(li);"
    "  });"
    "}"
    "function upDir(){ if(cur==='/') return; const i=cur.lastIndexOf('/'); go(i<=0?'/':cur.slice(0,i)); }"
    "async function up(){"
    "  const files=document.getElementById('file').files; const st=document.getElementById('st');"
    "  for(const f of files){"
    "    const target=(cur==='/'?'':cur)+'/'+f.name;"
    "    st.textContent='Uploading '+target+'...';"
    "    const r=await fetch('/api/upload?path='+encodeURIComponent(target),{method:'POST',body:f});"
    "    st.textContent=r.ok?('Saved '+target):('Error '+r.status);"
    "  } go(cur);"
    "}"
    "async function mk(){ const n=document.getElementById('newdir').value.trim(); if(!n) return; const target=(cur==='/'?'':cur)+'/'+n; await fetch('/api/mkdir?path='+encodeURIComponent(target),{method:'POST'}); document.getElementById('newdir').value=''; go(cur); }"
    "async function del(p){ await fetch('/api/file?path='+p,{method:'DELETE'}); go(cur); }"
    "async function syncNas(){ document.getElementById('st').textContent='Syncing Synology...'; const r=await fetch('/api/sync-synology',{method:'POST'}); document.getElementById('st').textContent=await r.text(); }"
    "async function fmt(){ if(!confirm('Format SD card to FAT32 and recreate folders?')) return; const r=await fetch('/api/format-sd',{method:'POST'}); document.getElementById('st').textContent=await r.text(); go('/'); }"
    "go('/');"
    "</script></body></html>";

static esp_err_t http_root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, WEB_STUDIO_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_ls_get(httpd_req_t *req)
{
    char abs_dir[SD_PATH_MAX];
    if (!resolve_query_path(req, abs_dir, sizeof(abs_dir))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_CreateObject();
    bool ok = sd_storage_is_mounted();
    uint32_t tot = 0, fre = 0;
    if (ok) sd_storage_get_space_mb(&tot, &fre);
    cJSON_AddBoolToObject(root, "sd_mounted", ok);
    cJSON_AddNumberToObject(root, "total_mb", tot);
    cJSON_AddNumberToObject(root, "free_mb", fre);

    cJSON *arr = cJSON_AddArrayToObject(root, "entries");
    if (ok) {
        sd_file_entry_t *entries = heap_caps_calloc(128, sizeof(sd_file_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!entries) entries = calloc(128, sizeof(sd_file_entry_t));
        if (entries) {
            size_t n = sd_storage_list_dir(abs_dir, entries, 128);
            for (size_t i = 0; i < n; i++) {
                cJSON *o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "name", entries[i].name);
                cJSON_AddBoolToObject(o, "is_dir", entries[i].is_dir);
                cJSON_AddNumberToObject(o, "size", entries[i].size_bytes);
                cJSON_AddItemToArray(arr, o);
            }
            free(entries);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json ? json : "{}", HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

static esp_err_t http_mkdir_post(httpd_req_t *req)
{
    if (!sd_storage_is_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD not mounted");
        return ESP_FAIL;
    }
    char abs_dir[SD_PATH_MAX];
    if (!resolve_query_path(req, abs_dir, sizeof(abs_dir))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }
    sd_storage_mkdir_p(abs_dir);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t http_format_sd_post(httpd_req_t *req)
{
    esp_err_t err = sd_storage_format_fat32();
    if (err == ESP_OK) {
        httpd_resp_sendstr(req, "SD formatted to FAT32 and standard folders created!");
        return ESP_OK;
    }
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD format failed");
    return ESP_FAIL;
}

static esp_err_t http_upload_post(httpd_req_t *req)
{
    if (!sd_storage_is_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD card not mounted");
        return ESP_FAIL;
    }
    char path[SD_PATH_MAX];
    if (!resolve_query_path(req, path, sizeof(path))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
        return ESP_FAIL;
    }

    /* Auto-create parent directories if uploading to nested path (e.g. /KO2/samples/Drums/kick.wav) */
    char parent[SD_PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        sd_storage_mkdir_p(parent);
    }

    FILE *f = fopen(path, "wb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to open file on SD");
        return ESP_FAIL;
    }

    size_t actual_cap = 32768;
    uint8_t *buf = heap_caps_malloc(actual_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        actual_cap = 8192;
        buf = malloc(actual_cap);
    }
    if (!buf) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    size_t remaining = req->content_len;
    bool ok = true;
    while (remaining > 0) {
        size_t chunk = (remaining > actual_cap) ? actual_cap : remaining;
        int r = httpd_req_recv(req, (char *)buf, chunk);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
            ok = false;
            break;
        }
        remaining -= (size_t)r;
    }

    free(buf);
    fclose(f);

    if (!ok) {
        unlink(path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Web upload saved: %s (%u bytes)", path, (unsigned)req->content_len);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t http_file_delete(httpd_req_t *req)
{
    char path[SD_PATH_MAX];
    if (!resolve_query_path(req, path, sizeof(path))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }
    sd_storage_delete(path);
    httpd_resp_sendstr(req, "DELETED");
    return ESP_OK;
}

static esp_err_t http_sync_synology_post(httpd_req_t *req)
{
    esp_err_t err = wifi_manager_sync_synology_packs();
    httpd_resp_sendstr(req, err == ESP_OK ? "Synology pack sync started..." : "Sync busy or Wi-Fi/SD unavailable");
    return ESP_OK;
}

static void start_http_server(void)
{
    if (s_httpd != NULL) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 10;
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 20;
    cfg.send_wait_timeout = 20;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to start Web Studio HTTP server");
        return;
    }

    static const httpd_uri_t u_root   = { .uri = "/",                 .method = HTTP_GET,    .handler = http_root_get };
    static const httpd_uri_t u_ls     = { .uri = "/api/ls",           .method = HTTP_GET,    .handler = http_ls_get };
    static const httpd_uri_t u_mkdir  = { .uri = "/api/mkdir",        .method = HTTP_POST,   .handler = http_mkdir_post };
    static const httpd_uri_t u_up     = { .uri = "/api/upload",       .method = HTTP_POST,   .handler = http_upload_post };
    static const httpd_uri_t u_del    = { .uri = "/api/file",         .method = HTTP_DELETE, .handler = http_file_delete };
    static const httpd_uri_t u_sync   = { .uri = "/api/sync-synology",.method = HTTP_POST,   .handler = http_sync_synology_post };
    static const httpd_uri_t u_fmt    = { .uri = "/api/format-sd",    .method = HTTP_POST,   .handler = http_format_sd_post };

    httpd_register_uri_handler(s_httpd, &u_root);
    httpd_register_uri_handler(s_httpd, &u_ls);
    httpd_register_uri_handler(s_httpd, &u_mkdir);
    httpd_register_uri_handler(s_httpd, &u_up);
    httpd_register_uri_handler(s_httpd, &u_del);
    httpd_register_uri_handler(s_httpd, &u_sync);
    httpd_register_uri_handler(s_httpd, &u_fmt);

    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_status.http_running = true;
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "LAN Web Studio running at http://%s/", s_status.ip_str);
}

/* -------------------- Synology KO2 // LIVE Pack Sync -------------------- */

static bool download_url_to_file(const char *url, const char *dst_path)
{
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 12000, .buffer_size = 4096 };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return false;

    bool ok = false;
    if (esp_http_client_open(cli, 0) == ESP_OK) {
        int64_t content_len = esp_http_client_fetch_headers(cli);
        int code = esp_http_client_get_status_code(cli);
        if (code == 200 && content_len >= 0) {
            FILE *f = fopen(dst_path, "wb");
            uint8_t *buf = malloc(4096);
            if (f && buf) {
                int r;
                ok = true;
                while ((r = esp_http_client_read(cli, (char *)buf, 4096)) > 0) {
                    if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) { ok = false; break; }
                }
            }
            free(buf);
            if (f) fclose(f);
            if (!ok) unlink(dst_path);
        }
        esp_http_client_close(cli);
    }
    esp_http_client_cleanup(cli);
    return ok;
}

static void synology_sync_task(void *arg)
{
    (void)arg;
    char base_url[96];
    xSemaphoreTake(s_mux, portMAX_DELAY);
    snprintf(base_url, sizeof(base_url), "%s", s_status.synology_url);
    snprintf(s_status.last_sync_msg, sizeof(s_status.last_sync_msg), "Fetching pack list...");
    xSemaphoreGive(s_mux);

    char list_url[140];
    snprintf(list_url, sizeof(list_url), "%s/api/packs", base_url);

    esp_http_client_config_t cfg = { .url = list_url, .timeout_ms = 6000 };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    int synced = 0;

    if (cli && esp_http_client_open(cli, 0) == ESP_OK) {
        esp_http_client_fetch_headers(cli);
        if (esp_http_client_get_status_code(cli) == 200) {
            char *body = calloc(1, 16384);
            if (body) {
                int total = 0, r;
                while (total < 16383 && (r = esp_http_client_read(cli, body + total, 16383 - total)) > 0) {
                    total += r;
                }
                cJSON *json = cJSON_Parse(body);
                cJSON *arr = cJSON_IsArray(json) ? json : cJSON_GetObjectItem(json, "packs");
                if (cJSON_IsArray(arr)) {
                    cJSON *item = NULL;
                    cJSON_ArrayForEach(item, arr) {
                        const char *fname = NULL;
                        if (cJSON_IsString(item)) fname = item->valuestring;
                        else if (cJSON_IsObject(item)) {
                            cJSON *fn = cJSON_GetObjectItem(item, "name");
                            if (!fn) fn = cJSON_GetObjectItem(item, "file");
                            if (cJSON_IsString(fn)) fname = fn->valuestring;
                        }
                        if (!fname) continue;
                        char safe[128];
                        if (!sanitize_filename(fname, safe, sizeof(safe))) continue;
                        char dl_url[280], dst[SD_PATH_MAX];
                        snprintf(dl_url, sizeof(dl_url), "%s/packs/%s", base_url, safe);
                        snprintf(dst, sizeof(dst), "%s/%s", sd_storage_packs_dir(), safe);
                        if (download_url_to_file(dl_url, dst)) synced++;
                    }
                }
                if (json) cJSON_Delete(json);
                free(body);
            }
        }
        esp_http_client_close(cli);
    }
    if (cli) esp_http_client_cleanup(cli);

    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (synced > 0) snprintf(s_status.last_sync_msg, sizeof(s_status.last_sync_msg), "Synced %d packs to SD!", synced);
    else snprintf(s_status.last_sync_msg, sizeof(s_status.last_sync_msg), "Sync: 0 packs (check URL)");
    xSemaphoreGive(s_mux);

    s_sync_busy = false;
    vTaskDelete(NULL);
}

esp_err_t wifi_manager_sync_synology_packs(void)
{
    if (!wifi_manager_is_connected() || !sd_storage_is_mounted() || s_sync_busy) return ESP_ERR_INVALID_STATE;
    s_sync_busy = true;
    if (xTaskCreate(synology_sync_task, "ko2_sync", 8192, NULL, 3, NULL) != pdTRUE) {
        s_sync_busy = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* -------------------- ESP-WiFi (via ESP32-C6 ESP-Hosted) -------------------- */

static void wifi_retry_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1800));
    if (s_wifi_started && s_want_connect && !wifi_manager_is_connected()) {
        ESP_LOGI(TAG, "Retrying Wi-Fi connect (attempt %d)...", s_retry_cnt);
        esp_wifi_connect();
    }
    vTaskDelete(NULL);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_status.state = s_want_connect ? WIFI_STATE_CONNECTING : WIFI_STATE_DISCONNECTED;
        s_status.ip_str[0] = '\0';
        s_status.rssi = 0;
        xSemaphoreGive(s_mux);
        if (s_want_connect && s_retry_cnt < 8) {
            s_retry_cnt++;
            xTaskCreate(wifi_retry_task, "wifi_retry", 3072, NULL, 3, NULL);
        } else if (s_want_connect) {
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_status.state = WIFI_STATE_DISCONNECTED;
            xSemaphoreGive(s_mux);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        wifi_ap_record_t ap = { 0 };
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;
        s_retry_cnt = 0;
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_status.state = WIFI_STATE_CONNECTED;
        snprintf(s_status.ip_str, sizeof(s_status.ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        s_status.rssi = rssi;
        xSemaphoreGive(s_mux);
        ESP_LOGI(TAG, "Wi-Fi 6 connected: IP=%s RSSI=%d", s_status.ip_str, rssi);
        start_http_server();
    }
}

static void load_nvs_config(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    ssid[0] = '\0';
    pass[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, "ssid", ssid, &ssid_len);
        nvs_get_str(h, "pass", pass, &pass_len);
        size_t ulen = sizeof(s_status.synology_url);
        if (nvs_get_str(h, "synology", s_status.synology_url, &ulen) != ESP_OK) {
            snprintf(s_status.synology_url, sizeof(s_status.synology_url), "%s", DEFAULT_SYNOLOGY);
        }
        nvs_close(h);
    }
}

static void wifi_init_task(void *arg)
{
    (void)arg;
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    char saved_ssid[33] = { 0 };
    char saved_pass[65] = { 0 };
    load_nvs_config(saved_ssid, sizeof(saved_ssid), saved_pass, sizeof(saved_pass));

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) goto fail;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) goto fail;

    (void)esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) goto fail;

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_country_t eu_country = {
        .cc = "DE",
        .schan = 1,
        .nchan = 13,
        .policy = WIFI_COUNTRY_POLICY_AUTO,
    };
    esp_wifi_set_country(&eu_country);
    if (esp_wifi_start() != ESP_OK) goto fail;

    /* Allow ESP32-C6 STA_START event to settle before first scan/connect */
    vTaskDelay(pdMS_TO_TICKS(500));

    s_wifi_started = true;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_status.state = WIFI_STATE_DISCONNECTED;
    xSemaphoreGive(s_mux);

    ESP_LOGI(TAG, "ESP32-C6 Wi-Fi 6 ready (EU ch 1-13)");
    if (saved_ssid[0] != '\0') {
        ESP_LOGI(TAG, "Auto-connecting saved SSID: %s", saved_ssid);
        wifi_manager_connect(saved_ssid, saved_pass, false);
    }
    vTaskDelete(NULL);
    return;

fail:
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_status.state = WIFI_STATE_ERROR;
    xSemaphoreGive(s_mux);
    vTaskDelete(NULL);
}

esp_err_t wifi_manager_init(void)
{
    if (s_mux != NULL) return ESP_OK;
    s_mux = xSemaphoreCreateMutex();
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = WIFI_STATE_INITIALIZING;
    snprintf(s_status.synology_url, sizeof(s_status.synology_url), "%s", DEFAULT_SYNOLOGY);
    xTaskCreate(wifi_init_task, "wifi_init", 6144, NULL, 4, NULL);
    return ESP_OK;
}

void wifi_manager_get_status(wifi_mgr_status_t *out_status)
{
    if (!out_status) return;
    memset(out_status, 0, sizeof(*out_status));
    if (!s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    *out_status = s_status;
    xSemaphoreGive(s_mux);
}

bool wifi_manager_is_connected(void)
{
    wifi_mgr_status_t st = { 0 };
    wifi_manager_get_status(&st);
    return st.state == WIFI_STATE_CONNECTED;
}

esp_err_t wifi_manager_scan(wifi_ap_item_t *out_aps, size_t max_aps, size_t *out_count)
{
    if (out_count) *out_count = 0;
    if (!s_wifi_started || !out_aps || max_aps == 0) return ESP_ERR_INVALID_STATE;

    wifi_scan_config_t scan_cfg = { 0 };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) return err;

    uint16_t num = (uint16_t)((max_aps > WIFI_SCAN_MAX_APS) ? WIFI_SCAN_MAX_APS : max_aps);
    wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
    if (!recs) return ESP_ERR_NO_MEM;

    err = esp_wifi_scan_get_ap_records(&num, recs);
    if (err == ESP_OK) {
        size_t written = 0;
        for (uint16_t i = 0; i < num && written < max_aps; i++) {
            if (recs[i].ssid[0] == '\0') continue;
            snprintf(out_aps[written].ssid, sizeof(out_aps[written].ssid), "%s", (const char *)recs[i].ssid);
            out_aps[written].rssi = recs[i].rssi;
            out_aps[written].authmode = (uint8_t)recs[i].authmode;
            written++;
        }
        if (out_count) *out_count = written;
    }
    free(recs);
    return err;
}

esp_err_t wifi_manager_connect(const char *ssid, const char *password, bool save_nvs)
{
    if (!s_wifi_started || !ssid || !ssid[0]) return ESP_ERR_INVALID_STATE;

    wifi_config_t cfg = { 0 };
    snprintf((char *)cfg.sta.ssid, sizeof(cfg.sta.ssid), "%s", ssid);
    if (password && password[0]) {
        snprintf((char *)cfg.sta.password, sizeof(cfg.sta.password), "%s", password);
    }
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;

    s_want_connect = true;
    s_retry_cnt = 0;
    esp_wifi_disconnect();
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));

    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_status.state = WIFI_STATE_CONNECTING;
    snprintf(s_status.ssid, sizeof(s_status.ssid), "%s", ssid);
    s_status.ip_str[0] = '\0';
    xSemaphoreGive(s_mux);

    if (save_nvs) {
        nvs_handle_t h;
        if (nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "ssid", ssid);
            nvs_set_str(h, "pass", password ? password : "");
            nvs_commit(h);
            nvs_close(h);
        }
    }
    return esp_wifi_connect();
}

esp_err_t wifi_manager_disconnect(void)
{
    s_want_connect = false;
    if (!s_wifi_started) return ESP_ERR_INVALID_STATE;
    return esp_wifi_disconnect();
}

esp_err_t wifi_manager_set_synology_url(const char *url)
{
    if (!url || !url[0]) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    snprintf(s_status.synology_url, sizeof(s_status.synology_url), "%s", url);
    xSemaphoreGive(s_mux);

    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "synology", url);
        nvs_commit(h);
        nvs_close(h);
    }
    return ESP_OK;
}
