#include "wifi_manager.h"
#include "sd_storage.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_mgr";

#define NVS_NS_WIFI        "ko2_wifi"
#define NVS_NS_JELLYFIN    "ko2_jf"
#define NVS_NS_LM          "ko2_lm"
#define DEFAULT_SYNOLOGY   "http://192.168.178.193:8133"
#define DEFAULT_JELLYFIN   "http://192.168.178.193:8096"
#define DEFAULT_LM_URL     "http://192.168.178.193:8144"

static SemaphoreHandle_t s_mux = NULL;
static wifi_mgr_status_t s_status;
static httpd_handle_t s_httpd = NULL;
static bool s_wifi_started = false;
static bool s_sntp_started = false;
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
    "<div class='sub'>Browse & upload to KO2, Pictures, Videos, Notes, and Music. Windows File Explorer WebDAV: <code>http://&lt;ESP-IP&gt;/dav</code></div>"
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
    "<input id='gkey' type='password' placeholder='Optional Gemini API Key'>"
    "<button class='sec' onclick='saveKey()'>SAVE AI KEY</button>"
    "</div><div class='row' style='margin-top:8px'>"
    "<input id='jfurl' type='text' placeholder='Jellyfin URL (http://192.168.178.193:8096)' style='min-width:250px'>"
    "<input id='jfusr' type='text' placeholder='Jellyfin User' style='width:120px'>"
    "<input id='jftok' type='password' placeholder='Jellyfin API Key / Token' style='min-width:190px'>"
    "<button class='sec' onclick='saveJf()'>SAVE JELLYFIN</button>"
    "</div><div class='row' style='margin-top:8px'>"
    "<select id='lmmode' style='background:#1F2533;color:#F3F5F9;border:1px solid #2A3244;border-radius:8px;padding:8px'>"
    "<option value='0'>La Marzocco: NAS Bridge</option><option value='1'>La Marzocco: Home Assistant</option><option value='2'>La Marzocco: Demo</option></select>"
    "<input id='lmurl' type='text' placeholder='http://192.168.178.193:8144' style='min-width:210px'>"
    "<input id='lmpfx' type='text' placeholder='HA prefix (linea_micra)' style='width:140px'>"
    "<input id='lmtok' type='password' placeholder='Token (HA / Bridge)' style='width:160px'>"
    "<button class='warn' onclick='saveLm()'>SAVE LA MARZOCCO</button>"
    "<a href='/coffee-scan' style='display:inline-block;padding:8px 12px;border-radius:8px;background:#d4a359;color:#0d0b0a;font-weight:700;text-decoration:none'>PHONE COFFEE SCANNER</a>"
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
    "async function saveKey(){ const k=document.getElementById('gkey').value.trim(); const r=await fetch('/api/ai-key',{method:'POST',body:k}); document.getElementById('st').textContent=await r.text(); document.getElementById('gkey').value=''; }"
    "async function saveJf(){ const body=JSON.stringify({url:document.getElementById('jfurl').value.trim(),user:document.getElementById('jfusr').value.trim(),token:document.getElementById('jftok').value.trim()}); const r=await fetch('/api/jellyfin-cfg',{method:'POST',headers:{'Content-Type':'application/json'},body}); document.getElementById('st').textContent=await r.text(); }"
    "async function loadJf(){ try{ const r=await fetch('/api/jellyfin-cfg'); const d=await r.json(); if(d.url) document.getElementById('jfurl').value=d.url; if(d.user) document.getElementById('jfusr').value=d.user; }catch(e){} }"
    "async function saveLm(){ const body=JSON.stringify({mode:+document.getElementById('lmmode').value,url:document.getElementById('lmurl').value.trim(),ha_prefix:document.getElementById('lmpfx').value.trim(),token:document.getElementById('lmtok').value.trim()}); const r=await fetch('/api/lm-cfg',{method:'POST',headers:{'Content-Type':'application/json'},body}); document.getElementById('st').textContent=await r.text(); }"
    "async function loadLm(){ try{ const r=await fetch('/api/lm-cfg'); const d=await r.json(); document.getElementById('lmmode').value=d.mode||0; if(d.url) document.getElementById('lmurl').value=d.url; if(d.ha_prefix) document.getElementById('lmpfx').value=d.ha_prefix; }catch(e){} }"
    "go('/'); loadJf(); loadLm();"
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

static esp_err_t http_ai_key_post(httpd_req_t *req)
{
    char key[112] = { 0 };
    if (req->content_len > 0 && req->content_len < sizeof(key)) {
        int r = httpd_req_recv(req, key, req->content_len);
        if (r > 0) key[r] = '\0';
    }
    nvs_handle_t h;
    if (nvs_open("ko2_ai", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "gemini_key", key);
        nvs_commit(h);
        nvs_close(h);
        httpd_resp_sendstr(req, key[0] ? "Gemini API key saved to NVS!" : "Gemini API key cleared (using free Pollinations).");
        return ESP_OK;
    }
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS write failed");
    return ESP_FAIL;
}

static esp_err_t http_jellyfin_cfg_get(httpd_req_t *req)
{
    jellyfin_cfg_t cfg = { 0 };
    wifi_manager_get_jellyfin_cfg(&cfg);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "url", cfg.url);
    cJSON_AddStringToObject(root, "user", cfg.user);
    cJSON_AddBoolToObject(root, "has_token", cfg.token[0] != '\0');
    cJSON_AddStringToObject(root, "user_id", cfg.user_id);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json ? json : "{}", HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

static esp_err_t http_jellyfin_cfg_post(httpd_req_t *req)
{
    char body[512] = { 0 };
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON body");
        return ESP_FAIL;
    }
    int r = httpd_req_recv(req, body, req->content_len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Read failed");
        return ESP_FAIL;
    }
    body[r] = '\0';

    cJSON *j = cJSON_Parse(body);
    if (!j) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    jellyfin_cfg_t cfg = { 0 };
    wifi_manager_get_jellyfin_cfg(&cfg);
    cJSON *ju = cJSON_GetObjectItem(j, "url");
    cJSON *jn = cJSON_GetObjectItem(j, "user");
    cJSON *jt = cJSON_GetObjectItem(j, "token");
    cJSON *ji = cJSON_GetObjectItem(j, "user_id");
    if (cJSON_IsString(ju) && ju->valuestring[0]) {
        snprintf(cfg.url, sizeof(cfg.url), "%s", ju->valuestring);
        size_t ul = strlen(cfg.url);
        while (ul > 1 && cfg.url[ul - 1] == '/') cfg.url[--ul] = '\0';
    }
    if (cJSON_IsString(jn)) snprintf(cfg.user, sizeof(cfg.user), "%s", jn->valuestring);
    if (cJSON_IsString(jt) && jt->valuestring[0]) snprintf(cfg.token, sizeof(cfg.token), "%s", jt->valuestring);
    if (cJSON_IsString(ji)) snprintf(cfg.user_id, sizeof(cfg.user_id), "%s", ji->valuestring);
    cJSON_Delete(j);

    if (wifi_manager_set_jellyfin_cfg(&cfg) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS write failed");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, "Jellyfin settings saved! Open Jellyfin app on ESP32-P4.");
    return ESP_OK;
}

static esp_err_t http_lm_cfg_get(httpd_req_t *req)
{
    lm_cfg_t cfg = { 0 };
    wifi_manager_get_lm_cfg(&cfg);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "mode", cfg.mode);
    cJSON_AddStringToObject(root, "url", cfg.url);
    cJSON_AddStringToObject(root, "ha_prefix", cfg.ha_prefix);
    cJSON_AddBoolToObject(root, "has_token", cfg.token[0] != '\0');
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json ? json : "{}", HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

static esp_err_t http_lm_cfg_post(httpd_req_t *req)
{
    char body[640] = { 0 };
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON body");
        return ESP_FAIL;
    }
    int r = httpd_req_recv(req, body, req->content_len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Read failed");
        return ESP_FAIL;
    }
    body[r] = '\0';

    cJSON *j = cJSON_Parse(body);
    if (!j) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    lm_cfg_t cfg = { 0 };
    wifi_manager_get_lm_cfg(&cfg);
    cJSON *jm = cJSON_GetObjectItem(j, "mode");
    cJSON *ju = cJSON_GetObjectItem(j, "url");
    cJSON *jp = cJSON_GetObjectItem(j, "ha_prefix");
    cJSON *jt = cJSON_GetObjectItem(j, "token");
    if (cJSON_IsNumber(jm) && jm->valueint >= 0 && jm->valueint <= 2) cfg.mode = (uint8_t)jm->valueint;
    if (cJSON_IsString(ju) && ju->valuestring[0]) {
        snprintf(cfg.url, sizeof(cfg.url), "%s", ju->valuestring);
        size_t ul = strlen(cfg.url);
        while (ul > 1 && cfg.url[ul - 1] == '/') cfg.url[--ul] = '\0';
    }
    if (cJSON_IsString(jp) && jp->valuestring[0]) snprintf(cfg.ha_prefix, sizeof(cfg.ha_prefix), "%s", jp->valuestring);
    if (cJSON_IsString(jt) && jt->valuestring[0]) snprintf(cfg.token, sizeof(cfg.token), "%s", jt->valuestring);
    cJSON_Delete(j);

    if (wifi_manager_set_lm_cfg(&cfg) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS write failed");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, "La Marzocco settings saved! Open La Marzocco app on ESP32-P4.");
    return ESP_OK;
}

/* -------------------- La Marzocco Phone Barcode Scanner & Presets Bridge -------------------- */

extern const uint8_t coffee_scan_html_start[] asm("_binary_coffee_scan_html_start");
extern const uint8_t coffee_scan_html_end[]   asm("_binary_coffee_scan_html_end");

static lm_preset_meta_t s_lm_pmeta[LM_PRESET_META_MAX] = {
    { "Light Nordic",   94.5f, 2 },
    { "House Espresso", 93.5f, 2 },
    { "Dark Italian",   91.5f, 3 },
    { "Decaf / Night",  92.0f, 0 },
    { "Single Origin",  94.0f, 2 },
    { "Custom Profile", 93.0f, 2 },
};
static size_t s_lm_pmeta_cnt = LM_PRESET_META_MAX;
static bool s_lm_scan_pending = false;
static uint8_t s_lm_scan_preset = 0;
static char s_lm_scan_bean[28] = "";
static char s_lm_scan_code[24] = "";

static esp_err_t http_coffee_scan_get(httpd_req_t *req)
{
    size_t sz = (size_t)(coffee_scan_html_end - coffee_scan_html_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, (const char *)coffee_scan_html_start, (ssize_t)sz);
}

static esp_err_t http_lm_barcodes_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *parr = cJSON_CreateArray();
    if (s_mux) xSemaphoreTake(s_mux, portMAX_DELAY);
    for (size_t i = 0; i < s_lm_pmeta_cnt && i < LM_PRESET_META_MAX; i++) {
        cJSON *po = cJSON_CreateObject();
        cJSON_AddStringToObject(po, "name", s_lm_pmeta[i].name);
        cJSON_AddNumberToObject(po, "temp", s_lm_pmeta[i].coffee_target_c);
        cJSON_AddNumberToObject(po, "steam", s_lm_pmeta[i].steam_level);
        cJSON_AddItemToArray(parr, po);
    }
    if (s_mux) xSemaphoreGive(s_mux);
    cJSON_AddItemToObject(root, "presets", parr);

    lm_barcode_t list[LM_MAX_BARCODES];
    size_t cnt = wifi_manager_get_lm_barcodes(list, LM_MAX_BARCODES);
    cJSON *barr = cJSON_CreateArray();
    for (size_t i = 0; i < cnt; i++) {
        cJSON *bo = cJSON_CreateObject();
        cJSON_AddStringToObject(bo, "code", list[i].code);
        cJSON_AddStringToObject(bo, "bean", list[i].bean);
        cJSON_AddNumberToObject(bo, "preset", list[i].preset_idx);
        cJSON_AddItemToArray(barr, bo);
    }
    cJSON_AddItemToObject(root, "barcodes", barr);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json ? json : "{}", HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

static esp_err_t http_lm_barcodes_post(httpd_req_t *req)
{
    char body[256] = { 0 };
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }
    int r = httpd_req_recv(req, body, req->content_len);
    if (r <= 0) return ESP_FAIL;
    body[r] = '\0';

    cJSON *j = cJSON_Parse(body);
    if (!j) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON"); return ESP_FAIL; }
    cJSON *jc = cJSON_GetObjectItem(j, "code");
    cJSON *jb = cJSON_GetObjectItem(j, "bean");
    cJSON *jp = cJSON_GetObjectItem(j, "preset");
    if (!cJSON_IsString(jc) || !jc->valuestring[0]) {
        cJSON_Delete(j);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing code");
        return ESP_FAIL;
    }
    lm_barcode_t item = { 0 };
    snprintf(item.code, sizeof(item.code), "%s", jc->valuestring);
    snprintf(item.bean, sizeof(item.bean), "%s", (cJSON_IsString(jb) && jb->valuestring[0]) ? jb->valuestring : "Coffee Bag");
    item.preset_idx = (cJSON_IsNumber(jp) && jp->valueint >= 0 && jp->valueint < LM_PRESET_META_MAX)
                          ? (uint8_t)jp->valueint : 0;
    cJSON_Delete(j);

    if (wifi_manager_upsert_lm_barcode(&item) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS save failed");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t http_lm_barcodes_delete(httpd_req_t *req)
{
    char body[128] = { 0 };
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }
    int r = httpd_req_recv(req, body, req->content_len);
    if (r <= 0) return ESP_FAIL;
    body[r] = '\0';
    cJSON *j = cJSON_Parse(body);
    if (!j) return ESP_FAIL;
    cJSON *jc = cJSON_GetObjectItem(j, "code");
    if (cJSON_IsString(jc) && jc->valuestring[0]) wifi_manager_delete_lm_barcode(jc->valuestring);
    cJSON_Delete(j);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t http_lm_scan_apply_post(httpd_req_t *req)
{
    char body[256] = { 0 };
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }
    int r = httpd_req_recv(req, body, req->content_len);
    if (r <= 0) return ESP_FAIL;
    body[r] = '\0';
    cJSON *j = cJSON_Parse(body);
    if (!j) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON"); return ESP_FAIL; }
    cJSON *jp = cJSON_GetObjectItem(j, "preset");
    cJSON *jb = cJSON_GetObjectItem(j, "bean");
    cJSON *jc = cJSON_GetObjectItem(j, "code");
    uint8_t idx = (cJSON_IsNumber(jp) && jp->valueint >= 0 && jp->valueint < LM_PRESET_META_MAX)
                      ? (uint8_t)jp->valueint : 0;
    if (s_mux) xSemaphoreTake(s_mux, portMAX_DELAY);
    s_lm_scan_preset = idx;
    snprintf(s_lm_scan_bean, sizeof(s_lm_scan_bean), "%s",
             (cJSON_IsString(jb) && jb->valuestring[0]) ? jb->valuestring : s_lm_pmeta[idx].name);
    snprintf(s_lm_scan_code, sizeof(s_lm_scan_code), "%s",
             (cJSON_IsString(jc) && jc->valuestring[0]) ? jc->valuestring : "");
    s_lm_scan_pending = true;
    if (s_mux) xSemaphoreGive(s_mux);
    cJSON_Delete(j);
    httpd_resp_sendstr(req, "Applied preset on ESP32-P4!");
    return ESP_OK;
}

/* -------------------- Embedded WebDAV Server (/dav -> Windows Explorer Z:\) -------------------- */

static void url_encode_path(const char *in, char *out, size_t out_len)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j + 4 < out_len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            out[j++] = (char)c;
        } else {
            out[j++] = '%';
            out[j++] = HEX[c >> 4];
            out[j++] = HEX[c & 0x0F];
        }
    }
    out[j] = '\0';
}

static void xml_escape(const char *in, char *out, size_t out_len)
{
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j + 6 < out_len; i++) {
        char c = in[i];
        if (c == '&') { memcpy(&out[j], "&amp;", 5); j += 5; }
        else if (c == '<') { memcpy(&out[j], "&lt;", 4); j += 4; }
        else if (c == '>') { memcpy(&out[j], "&gt;", 4); j += 4; }
        else if (c == '"') { memcpy(&out[j], "&quot;", 6); j += 6; }
        else out[j++] = c;
    }
    out[j] = '\0';
}

static bool dav_uri_to_paths(const char *uri, char *out_rel, size_t rel_len, char *out_abs, size_t abs_len)
{
    if (!uri) return false;
    const char *p = uri;
    if (strncmp(p, "/dav", 4) == 0) p += 4;
    char raw[256] = { 0 };
    size_t i = 0;
    while (p[i] != '\0' && p[i] != '?' && i + 1 < sizeof(raw)) { raw[i] = p[i]; i++; }
    raw[i] = '\0';

    char dec[256] = { 0 };
    url_decode(dec, raw, sizeof(dec));
    size_t dlen = strlen(dec);
    while (dlen > 1 && dec[dlen - 1] == '/') dec[--dlen] = '\0';
    if (dec[0] == '\0') snprintf(dec, sizeof(dec), "/");

    snprintf(out_rel, rel_len, "%s", dec);
    return resolve_sd_rel_path(dec, out_abs, abs_len);
}

static esp_err_t dav_options_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "DAV", "1, 2");
    httpd_resp_set_hdr(req, "MS-Author-Via", "DAV");
    httpd_resp_set_hdr(req, "Allow", "OPTIONS, GET, HEAD, PUT, DELETE, PROPFIND, PROPPATCH, MKCOL, MOVE, LOCK, UNLOCK");
    httpd_resp_set_status(req, "200 OK");
    return httpd_resp_send(req, NULL, 0);
}

static void dav_send_prop_entry(httpd_req_t *req, const char *rel_path, const char *disp_name, bool is_dir, uint32_t size)
{
    char href_raw[320];
    if (strcmp(rel_path, "/") == 0) {
        snprintf(href_raw, sizeof(href_raw), "/dav/");
    } else {
        snprintf(href_raw, sizeof(href_raw), "/dav%s%s", rel_path, is_dir ? "/" : "");
    }
    char href_enc[440];
    url_encode_path(href_raw, href_enc, sizeof(href_enc));
    char dname_xml[192];
    xml_escape(disp_name, dname_xml, sizeof(dname_xml));

    char chunk[768];
    int n = snprintf(chunk, sizeof(chunk),
                     "<D:response><D:href>%s</D:href><D:propstat><D:prop>"
                     "<D:displayname>%s</D:displayname>"
                     "<D:resourcetype>%s</D:resourcetype>"
                     "<D:getcontentlength>%u</D:getcontentlength>"
                     "<D:getlastmodified>Tue, 29 Dec 2026 12:00:00 GMT</D:getlastmodified>"
                     "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>",
                     href_enc, dname_xml, is_dir ? "<D:collection/>" : "", (unsigned)(is_dir ? 0 : size));
    if (n > 0) httpd_resp_send_chunk(req, chunk, (ssize_t)n);
}

static esp_err_t dav_propfind_handler(httpd_req_t *req)
{
    /* Drain optional XML request body */
    if (req->content_len > 0) {
        char drain[256];
        size_t rem = req->content_len;
        while (rem > 0) {
            int r = httpd_req_recv(req, drain, rem > sizeof(drain) ? sizeof(drain) : rem);
            if (r <= 0) break;
            rem -= (size_t)r;
        }
    }

    if (!sd_storage_is_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD not mounted");
        return ESP_FAIL;
    }

    char rel[256], abs_p[SD_PATH_MAX];
    if (!dav_uri_to_paths(req->uri, rel, sizeof(rel), abs_p, sizeof(abs_p))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
        return ESP_FAIL;
    }

    bool is_root = (strcmp(rel, "/") == 0);
    struct stat st = { 0 };
    bool is_dir = is_root;
    uint32_t fsize = 0;
    if (!is_root) {
        if (stat(abs_p, &st) != 0) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
            return ESP_FAIL;
        }
        is_dir = S_ISDIR(st.st_mode);
        fsize = is_dir ? 0 : (uint32_t)st.st_size;
    }

    char depth_hdr[16] = "1";
    httpd_req_get_hdr_value_str(req, "Depth", depth_hdr, sizeof(depth_hdr));
    bool depth_zero = (depth_hdr[0] == '0');

    httpd_resp_set_status(req, "207 Multi-Status");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_set_hdr(req, "DAV", "1, 2");

    static const char *XML_HDR = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">";
    httpd_resp_send_chunk(req, XML_HDR, HTTPD_RESP_USE_STRLEN);

    const char *base_name = is_root ? "KO2_SD" : (strrchr(rel, '/') ? strrchr(rel, '/') + 1 : rel);
    dav_send_prop_entry(req, rel, base_name, is_dir, fsize);

    if (is_dir && !depth_zero) {
        sd_file_entry_t *ents = heap_caps_calloc(256, sizeof(sd_file_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ents) {
            size_t n = sd_storage_list_dir(abs_p, ents, 256);
            for (size_t i = 0; i < n; i++) {
                char child_rel[320];
                if (is_root) snprintf(child_rel, sizeof(child_rel), "/%s", ents[i].name);
                else snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, ents[i].name);
                dav_send_prop_entry(req, child_rel, ents[i].name, ents[i].is_dir, ents[i].size_bytes);
            }
            free(ents);
        }
    }

    httpd_resp_send_chunk(req, "</D:multistatus>", HTTPD_RESP_USE_STRLEN);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t dav_get_head_handler(httpd_req_t *req)
{
    if (!sd_storage_is_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD not mounted");
        return ESP_FAIL;
    }
    char rel[256], abs_p[SD_PATH_MAX];
    if (!dav_uri_to_paths(req->uri, rel, sizeof(rel), abs_p, sizeof(abs_p))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
        return ESP_FAIL;
    }
    struct stat st = { 0 };
    if (stat(abs_p, &st) != 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_FAIL;
    }
    if (S_ISDIR(st.st_mode)) {
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "KO2 Studio P4 WebDAV Directory (mount in Windows Explorer via http://<IP>/dav)");
    }

    char clen[24];
    snprintf(clen, sizeof(clen), "%u", (unsigned)st.st_size);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Length", clen);
    if (req->method == HTTP_HEAD) {
        return httpd_resp_send(req, NULL, 0);
    }

    FILE *f = fopen(abs_p, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Open failed");
        return ESP_FAIL;
    }
    size_t bcap = 32768;
    uint8_t *buf = heap_caps_malloc(bcap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) { bcap = 4096; buf = malloc(bcap); }
    if (!buf) { fclose(f); return ESP_FAIL; }

    size_t n;
    while ((n = fread(buf, 1, bcap, f)) > 0) {
        if (httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)n) != ESP_OK) {
            free(buf);
            fclose(f);
            return ESP_FAIL;
        }
    }
    free(buf);
    fclose(f);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t dav_put_handler(httpd_req_t *req)
{
    if (!sd_storage_is_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD not mounted");
        return ESP_FAIL;
    }
    char rel[256], abs_p[SD_PATH_MAX];
    if (!dav_uri_to_paths(req->uri, rel, sizeof(rel), abs_p, sizeof(abs_p)) || strcmp(rel, "/") == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
        return ESP_FAIL;
    }

    char parent[SD_PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", abs_p);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) { *slash = '\0'; sd_storage_mkdir_p(parent); }

    FILE *f = fopen(abs_p, "wb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Create failed");
        return ESP_FAIL;
    }
    size_t bcap = 32768;
    uint8_t *buf = heap_caps_malloc(bcap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) { bcap = 4096; buf = malloc(bcap); }
    if (!buf) { fclose(f); return ESP_FAIL; }

    size_t rem = req->content_len;
    bool ok = true;
    while (rem > 0) {
        int r = httpd_req_recv(req, (char *)buf, rem > bcap ? bcap : rem);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ok = false; break;
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) { ok = false; break; }
        rem -= (size_t)r;
    }
    free(buf);
    fclose(f);

    if (!ok) {
        unlink(abs_p);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "WebDAV PUT: %s (%u B)", rel, (unsigned)req->content_len);
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_mkcol_handler(httpd_req_t *req)
{
    char rel[256], abs_p[SD_PATH_MAX];
    if (!sd_storage_is_mounted() || !dav_uri_to_paths(req->uri, rel, sizeof(rel), abs_p, sizeof(abs_p))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
        return ESP_FAIL;
    }
    sd_storage_mkdir_p(abs_p);
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_delete_handler(httpd_req_t *req)
{
    char rel[256], abs_p[SD_PATH_MAX];
    if (!sd_storage_is_mounted() || !dav_uri_to_paths(req->uri, rel, sizeof(rel), abs_p, sizeof(abs_p)) || strcmp(rel, "/") == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
        return ESP_FAIL;
    }
    sd_storage_delete(abs_p);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_move_handler(httpd_req_t *req)
{
    char src_rel[256], src_abs[SD_PATH_MAX];
    if (!sd_storage_is_mounted() || !dav_uri_to_paths(req->uri, src_rel, sizeof(src_rel), src_abs, sizeof(src_abs))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad src");
        return ESP_FAIL;
    }
    char dest_hdr[320] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Destination", dest_hdr, sizeof(dest_hdr)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing Destination");
        return ESP_FAIL;
    }
    const char *dav_pos = strstr(dest_hdr, "/dav");
    if (!dav_pos) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid Destination");
        return ESP_FAIL;
    }
    char dst_rel[256], dst_abs[SD_PATH_MAX];
    if (!dav_uri_to_paths(dav_pos, dst_rel, sizeof(dst_rel), dst_abs, sizeof(dst_abs))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad dst");
        return ESP_FAIL;
    }
    if (rename(src_abs, dst_abs) != 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Rename failed");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_lock_handler(httpd_req_t *req)
{
    if (req->content_len > 0) {
        char drain[256];
        size_t rem = req->content_len;
        while (rem > 0) {
            int r = httpd_req_recv(req, drain, rem > sizeof(drain) ? sizeof(drain) : rem);
            if (r <= 0) break;
            rem -= (size_t)r;
        }
    }
    static const char *LOCK_XML =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
        "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope>"
        "<D:depth>0</D:depth><D:timeout>Second-600</D:timeout>"
        "<D:locktoken><D:href>opaquelocktoken:ko2-studio-p4</D:href></D:locktoken>"
        "</D:activelock></D:lockdiscovery></D:prop>";
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_set_hdr(req, "Lock-Token", "<opaquelocktoken:ko2-studio-p4>");
    return httpd_resp_send(req, LOCK_XML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t dav_unlock_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t dav_proppatch_handler(httpd_req_t *req)
{
    if (req->content_len > 0) {
        char drain[256];
        size_t rem = req->content_len;
        while (rem > 0) {
            int r = httpd_req_recv(req, drain, rem > sizeof(drain) ? sizeof(drain) : rem);
            if (r <= 0) break;
            rem -= (size_t)r;
        }
    }
    httpd_resp_set_status(req, "207 Multi-Status");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    return httpd_resp_sendstr(req,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">"
        "<D:response><D:href>/dav/</D:href><D:propstat><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>");
}

static void start_http_server(void)
{
    if (s_httpd != NULL) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 40;
    cfg.stack_size = 10240;
    cfg.recv_wait_timeout = 25;
    cfg.send_wait_timeout = 25;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to start Web Studio HTTP server");
        return;
    }

    static const httpd_uri_t u_root      = { .uri = "/",                  .method = HTTP_GET,       .handler = http_root_get };
    static const httpd_uri_t u_root_opt  = { .uri = "/",                  .method = HTTP_OPTIONS,   .handler = dav_options_handler };
    static const httpd_uri_t u_ls        = { .uri = "/api/ls",            .method = HTTP_GET,       .handler = http_ls_get };
    static const httpd_uri_t u_mkdir     = { .uri = "/api/mkdir",         .method = HTTP_POST,      .handler = http_mkdir_post };
    static const httpd_uri_t u_up        = { .uri = "/api/upload",        .method = HTTP_POST,      .handler = http_upload_post };
    static const httpd_uri_t u_del       = { .uri = "/api/file",          .method = HTTP_DELETE,    .handler = http_file_delete };
    static const httpd_uri_t u_sync      = { .uri = "/api/sync-synology", .method = HTTP_POST,      .handler = http_sync_synology_post };
    static const httpd_uri_t u_fmt       = { .uri = "/api/format-sd",     .method = HTTP_POST,      .handler = http_format_sd_post };
    static const httpd_uri_t u_aikey     = { .uri = "/api/ai-key",        .method = HTTP_POST,      .handler = http_ai_key_post };
    static const httpd_uri_t u_jf_get    = { .uri = "/api/jellyfin-cfg",  .method = HTTP_GET,       .handler = http_jellyfin_cfg_get };
    static const httpd_uri_t u_jf_post   = { .uri = "/api/jellyfin-cfg",  .method = HTTP_POST,      .handler = http_jellyfin_cfg_post };
    static const httpd_uri_t u_lm_get    = { .uri = "/api/lm-cfg",        .method = HTTP_GET,       .handler = http_lm_cfg_get };
    static const httpd_uri_t u_lm_post   = { .uri = "/api/lm-cfg",        .method = HTTP_POST,      .handler = http_lm_cfg_post };
    static const httpd_uri_t u_cscan     = { .uri = "/coffee-scan",       .method = HTTP_GET,       .handler = http_coffee_scan_get };
    static const httpd_uri_t u_lmbc_get  = { .uri = "/api/lm-barcodes",   .method = HTTP_GET,       .handler = http_lm_barcodes_get };
    static const httpd_uri_t u_lmbc_post = { .uri = "/api/lm-barcodes",   .method = HTTP_POST,      .handler = http_lm_barcodes_post };
    static const httpd_uri_t u_lmbc_del  = { .uri = "/api/lm-barcodes",   .method = HTTP_DELETE,    .handler = http_lm_barcodes_delete };
    static const httpd_uri_t u_lmscan    = { .uri = "/api/lm-scan-apply", .method = HTTP_POST,      .handler = http_lm_scan_apply_post };

    /* WebDAV endpoints for native Windows File Explorer drive mapping (http://<IP>/dav) */
    static const httpd_uri_t u_dav_opt   = { .uri = "/dav*", .method = HTTP_OPTIONS,   .handler = dav_options_handler };
    static const httpd_uri_t u_dav_pf    = { .uri = "/dav*", .method = HTTP_PROPFIND,  .handler = dav_propfind_handler };
    static const httpd_uri_t u_dav_pp    = { .uri = "/dav*", .method = HTTP_PROPPATCH, .handler = dav_proppatch_handler };
    static const httpd_uri_t u_dav_get   = { .uri = "/dav*", .method = HTTP_GET,       .handler = dav_get_head_handler };
    static const httpd_uri_t u_dav_head  = { .uri = "/dav*", .method = HTTP_HEAD,      .handler = dav_get_head_handler };
    static const httpd_uri_t u_dav_put   = { .uri = "/dav*", .method = HTTP_PUT,       .handler = dav_put_handler };
    static const httpd_uri_t u_dav_mkcol = { .uri = "/dav*", .method = HTTP_MKCOL,     .handler = dav_mkcol_handler };
    static const httpd_uri_t u_dav_del   = { .uri = "/dav*", .method = HTTP_DELETE,    .handler = dav_delete_handler };
    static const httpd_uri_t u_dav_move  = { .uri = "/dav*", .method = HTTP_MOVE,      .handler = dav_move_handler };
    static const httpd_uri_t u_dav_lock  = { .uri = "/dav*", .method = HTTP_LOCK,      .handler = dav_lock_handler };
    static const httpd_uri_t u_dav_unlk  = { .uri = "/dav*", .method = HTTP_UNLOCK,    .handler = dav_unlock_handler };

    httpd_register_uri_handler(s_httpd, &u_root);
    httpd_register_uri_handler(s_httpd, &u_root_opt);
    httpd_register_uri_handler(s_httpd, &u_ls);
    httpd_register_uri_handler(s_httpd, &u_mkdir);
    httpd_register_uri_handler(s_httpd, &u_up);
    httpd_register_uri_handler(s_httpd, &u_del);
    httpd_register_uri_handler(s_httpd, &u_sync);
    httpd_register_uri_handler(s_httpd, &u_fmt);
    httpd_register_uri_handler(s_httpd, &u_aikey);
    httpd_register_uri_handler(s_httpd, &u_jf_get);
    httpd_register_uri_handler(s_httpd, &u_jf_post);
    httpd_register_uri_handler(s_httpd, &u_lm_get);
    httpd_register_uri_handler(s_httpd, &u_lm_post);
    httpd_register_uri_handler(s_httpd, &u_cscan);
    httpd_register_uri_handler(s_httpd, &u_lmbc_get);
    httpd_register_uri_handler(s_httpd, &u_lmbc_post);
    httpd_register_uri_handler(s_httpd, &u_lmbc_del);
    httpd_register_uri_handler(s_httpd, &u_lmscan);

    httpd_register_uri_handler(s_httpd, &u_dav_opt);
    httpd_register_uri_handler(s_httpd, &u_dav_pf);
    httpd_register_uri_handler(s_httpd, &u_dav_pp);
    httpd_register_uri_handler(s_httpd, &u_dav_get);
    httpd_register_uri_handler(s_httpd, &u_dav_head);
    httpd_register_uri_handler(s_httpd, &u_dav_put);
    httpd_register_uri_handler(s_httpd, &u_dav_mkcol);
    httpd_register_uri_handler(s_httpd, &u_dav_del);
    httpd_register_uri_handler(s_httpd, &u_dav_move);
    httpd_register_uri_handler(s_httpd, &u_dav_lock);
    httpd_register_uri_handler(s_httpd, &u_dav_unlk);

    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_status.http_running = true;
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "LAN Web Studio (http://%s/) & WebDAV Drive (http://%s/dav) ready!", s_status.ip_str, s_status.ip_str);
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
        if (!s_sntp_started) {
            s_sntp_started = true;
            setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
            tzset();
            esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "pool.ntp.org");
            esp_sntp_init();
        }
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

void wifi_manager_get_jellyfin_cfg(jellyfin_cfg_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    snprintf(out->url, sizeof(out->url), "%s", DEFAULT_JELLYFIN);

    nvs_handle_t h;
    if (nvs_open(NVS_NS_JELLYFIN, NVS_READONLY, &h) == ESP_OK) {
        size_t l = sizeof(out->url);
        if (nvs_get_str(h, "url", out->url, &l) != ESP_OK || !out->url[0]) {
            snprintf(out->url, sizeof(out->url), "%s", DEFAULT_JELLYFIN);
        }
        l = sizeof(out->user);    nvs_get_str(h, "user", out->user, &l);
        l = sizeof(out->token);   nvs_get_str(h, "token", out->token, &l);
        l = sizeof(out->user_id); nvs_get_str(h, "uid", out->user_id, &l);
        nvs_close(h);
    }
}

esp_err_t wifi_manager_set_jellyfin_cfg(const jellyfin_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_JELLYFIN, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str(h, "url", cfg->url);
    nvs_set_str(h, "user", cfg->user);
    nvs_set_str(h, "token", cfg->token);
    nvs_set_str(h, "uid", cfg->user_id);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void wifi_manager_get_lm_cfg(lm_cfg_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->mode = 0;
    snprintf(out->url, sizeof(out->url), "%s", DEFAULT_LM_URL);
    snprintf(out->ha_prefix, sizeof(out->ha_prefix), "linea_micra");

    nvs_handle_t h;
    if (nvs_open(NVS_NS_LM, NVS_READONLY, &h) == ESP_OK) {
        uint8_t m = 0;
        if (nvs_get_u8(h, "mode", &m) == ESP_OK && m <= 2) out->mode = m;
        size_t l = sizeof(out->url);
        if (nvs_get_str(h, "url", out->url, &l) != ESP_OK || !out->url[0]) {
            snprintf(out->url, sizeof(out->url), "%s", DEFAULT_LM_URL);
        }
        l = sizeof(out->token);     nvs_get_str(h, "token", out->token, &l);
        l = sizeof(out->ha_prefix);
        if (nvs_get_str(h, "ha_pfx", out->ha_prefix, &l) != ESP_OK || !out->ha_prefix[0]) {
            snprintf(out->ha_prefix, sizeof(out->ha_prefix), "linea_micra");
        }
        nvs_close(h);
    }
}

esp_err_t wifi_manager_set_lm_cfg(const lm_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_LM, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_u8(h, "mode", cfg->mode);
    nvs_set_str(h, "url", cfg->url);
    nvs_set_str(h, "token", cfg->token);
    nvs_set_str(h, "ha_pfx", cfg->ha_prefix);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void wifi_manager_get_lm_hue_cfg(lm_hue_cfg_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled = false;
    snprintf(out->bridge_ip, sizeof(out->bridge_ip), "192.168.178.50");
    out->light_id = 1;
    snprintf(out->light_name, sizeof(out->light_name), "Light 1");
    out->curve = 0;
    out->min_bri = 18;
    out->max_bri = 235;
    out->off_on_standby = true;
    out->guide_enabled = true;

    nvs_handle_t h;
    if (nvs_open("ko2_lm_ext", NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(lm_hue_cfg_t);
        if (nvs_get_blob(h, "hue", out, &sz) == ESP_OK) {
            if (out->min_bri == 0) out->min_bri = 10;
            if (out->max_bri < out->min_bri) out->max_bri = 235;
            if (out->light_id == 0) out->light_id = 1;
            if (out->curve > 2) out->curve = 0;
        }
        nvs_close(h);
    }
}

esp_err_t wifi_manager_set_lm_hue_cfg(const lm_hue_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open("ko2_lm_ext", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_blob(h, "hue", cfg, sizeof(lm_hue_cfg_t));
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

size_t wifi_manager_get_lm_barcodes(lm_barcode_t *out, size_t max_items)
{
    if (!out || max_items == 0) return 0;
    lm_barcode_t tmp[LM_MAX_BARCODES];
    memset(tmp, 0, sizeof(tmp));
    size_t cnt = 0;
    nvs_handle_t h;
    if (nvs_open("ko2_lm_bc", NVS_READONLY, &h) == ESP_OK) {
        uint8_t n = 0;
        if (nvs_get_u8(h, "cnt", &n) == ESP_OK && n > 0) {
            if (n > LM_MAX_BARCODES) n = LM_MAX_BARCODES;
            size_t sz = (size_t)n * sizeof(lm_barcode_t);
            if (nvs_get_blob(h, "list", tmp, &sz) == ESP_OK) {
                cnt = n;
            }
        }
        nvs_close(h);
    }
    if (cnt > max_items) cnt = max_items;
    if (cnt > 0) memcpy(out, tmp, cnt * sizeof(lm_barcode_t));
    return cnt;
}

static esp_err_t save_lm_barcodes_list(const lm_barcode_t *list, size_t cnt)
{
    if (cnt > LM_MAX_BARCODES) cnt = LM_MAX_BARCODES;
    nvs_handle_t h;
    esp_err_t err = nvs_open("ko2_lm_bc", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_u8(h, "cnt", (uint8_t)cnt);
    if (cnt > 0) nvs_set_blob(h, "list", list, cnt * sizeof(lm_barcode_t));
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t wifi_manager_upsert_lm_barcode(const lm_barcode_t *item)
{
    if (!item || !item->code[0]) return ESP_ERR_INVALID_ARG;
    lm_barcode_t list[LM_MAX_BARCODES];
    size_t cnt = wifi_manager_get_lm_barcodes(list, LM_MAX_BARCODES);
    for (size_t i = 0; i < cnt; i++) {
        if (strcmp(list[i].code, item->code) == 0) {
            list[i] = *item;
            return save_lm_barcodes_list(list, cnt);
        }
    }
    if (cnt >= LM_MAX_BARCODES) {
        memmove(&list[0], &list[1], (LM_MAX_BARCODES - 1) * sizeof(lm_barcode_t));
        cnt = LM_MAX_BARCODES - 1;
    }
    list[cnt++] = *item;
    return save_lm_barcodes_list(list, cnt);
}

esp_err_t wifi_manager_delete_lm_barcode(const char *code)
{
    if (!code || !code[0]) return ESP_ERR_INVALID_ARG;
    lm_barcode_t list[LM_MAX_BARCODES];
    size_t cnt = wifi_manager_get_lm_barcodes(list, LM_MAX_BARCODES);
    for (size_t i = 0; i < cnt; i++) {
        if (strcmp(list[i].code, code) == 0) {
            memmove(&list[i], &list[i + 1], (cnt - i - 1) * sizeof(lm_barcode_t));
            cnt--;
            return save_lm_barcodes_list(list, cnt);
        }
    }
    return ESP_OK;
}

void wifi_manager_set_lm_presets_meta(const lm_preset_meta_t *meta, size_t count)
{
    if (!meta || count == 0) return;
    if (count > LM_PRESET_META_MAX) count = LM_PRESET_META_MAX;
    if (s_mux) xSemaphoreTake(s_mux, portMAX_DELAY);
    memcpy(s_lm_pmeta, meta, count * sizeof(lm_preset_meta_t));
    s_lm_pmeta_cnt = count;
    if (s_mux) xSemaphoreGive(s_mux);
}

bool wifi_manager_pop_lm_scan(uint8_t *out_preset_idx, char *out_bean, size_t bean_len, char *out_code, size_t code_len)
{
    bool hit = false;
    if (s_mux) xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_lm_scan_pending) {
        s_lm_scan_pending = false;
        hit = true;
        if (out_preset_idx) *out_preset_idx = s_lm_scan_preset;
        if (out_bean && bean_len) snprintf(out_bean, bean_len, "%s", s_lm_scan_bean);
        if (out_code && code_len) snprintf(out_code, code_len, "%s", s_lm_scan_code);
    }
    if (s_mux) xSemaphoreGive(s_mux);
    return hit;
}
