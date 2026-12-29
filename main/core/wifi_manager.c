#include "wifi_manager.h"
#include "sd_storage.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_event.h"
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
        if (c == '/' || c == '\\') {
            j = 0; /* strip directory components */
            continue;
        }
        if ((unsigned char)c >= 0x20 && c != ':' && c != '*' && c != '?' && c != '"' && c != '<' && c != '>' && c != '|') {
            out[j++] = c;
        }
    }
    out[j] = '\0';
    return j > 0 && out[0] != '.';
}

/* -------------------- Embedded LAN Web Studio HTTP Server -------------------- */

static const char *WEB_STUDIO_HTML =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>KO2 Studio P4 // SD Uploader</title>"
    "<style>"
    "body{margin:0;padding:24px;background:#0E1015;color:#F3F5F9;font-family:system-ui,sans-serif;max-width:860px;margin:auto}"
    "h1{margin:0 0 6px;font-size:22px;letter-spacing:1px} .sub{color:#95A0B8;margin-bottom:20px;font-size:13px}"
    ".card{background:#171B24;border:1px solid #2A3244;border-radius:14px;padding:18px;margin-bottom:16px}"
    ".row{display:flex;gap:10px;flex-wrap:wrap;align-items:center}"
    "button,select,input[type=file]{background:#1F2533;color:#F3F5F9;border:1px solid #2A3244;border-radius:8px;padding:10px 14px;font-size:14px}"
    "button.pri{background:#FF5722;border-color:#FF5722;font-weight:700;cursor:pointer}"
    "button.sec{border-color:#00E5FF;color:#00E5FF;cursor:pointer}"
    "ul{list-style:none;padding:0;margin:10px 0 0} li{display:flex;justify-content:space-between;padding:8px 10px;border-bottom:1px solid #232A3A;font-size:13px}"
    "#st{margin-top:10px;color:#00E676;font-family:monospace;font-size:13px}"
    "</style></head><body>"
    "<h1>KO2 STUDIO // P4 WEB UPLOADER</h1>"
    "<div class='sub'>Upload .ppak / .pak songs and .mjpeg VJ clips directly onto the ESP32-P4 microSD card.</div>"
    "<div class='card'><div class='row'>"
    "<select id='dir'><option value='packs'>KO2 Songs (/ko2/packs)</option><option value='vj'>VJ Clips (/ko2/vj)</option></select>"
    "<input id='file' type='file' multiple>"
    "<button class='pri' onclick='up()'>UPLOAD TO SD</button>"
    "<button class='sec' onclick='syncNas()'>SYNC SYNOLOGY PACKS</button>"
    "</div><div id='st'>Ready.</div></div>"
    "<div class='card'><strong>KO2 Packs (/ko2/packs)</strong><ul id='packs'></ul></div>"
    "<div class='card'><strong>VJ Clips (/ko2/vj)</strong><ul id='vj'></ul></div>"
    "<script>"
    "async function list(){"
    "  const r=await fetch('/api/files'); const d=await r.json();"
    "  for(const k of ['packs','vj']){"
    "    const ul=document.getElementById(k); ul.innerHTML='';"
    "    (d[k]||[]).forEach(f=>{"
    "      const li=document.createElement('li');"
    "      li.innerHTML=`<span>${f.name} (${(f.size/1024).toFixed(1)} KB)</span><button onclick=\"del('${k}','${encodeURIComponent(f.name)}')\">DEL</button>`;"
    "      ul.appendChild(li);"
    "    });"
    "  }"
    "}"
    "async function up(){"
    "  const dir=document.getElementById('dir').value; const files=document.getElementById('file').files;"
    "  const st=document.getElementById('st');"
    "  for(const f of files){"
    "    st.textContent='Uploading '+f.name+'...';"
    "    const r=await fetch('/api/upload?dir='+dir+'&name='+encodeURIComponent(f.name),{method:'POST',body:f});"
    "    st.textContent=r.ok?('Uploaded '+f.name):('Error '+r.status);"
    "  } list();"
    "}"
    "async function del(dir,name){ await fetch('/api/file?dir='+dir+'&name='+name,{method:'DELETE'}); list(); }"
    "async function syncNas(){ document.getElementById('st').textContent='Syncing from Synology...'; const r=await fetch('/api/sync-synology',{method:'POST'}); document.getElementById('st').textContent=await r.text(); setTimeout(list,3000); }"
    "list();"
    "</script></body></html>";

static esp_err_t http_root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, WEB_STUDIO_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_files_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "sd_mounted", sd_storage_is_mounted());

    sd_file_entry_t *entries = calloc(32, sizeof(sd_file_entry_t));
    if (entries) {
        static const char *const pack_exts[] = { ".ppak", ".pak" };
        size_t n = sd_storage_scan_dir(sd_storage_packs_dir(), pack_exts, 2, entries, 32);
        cJSON *arr_p = cJSON_AddArrayToObject(root, "packs");
        for (size_t i = 0; i < n; i++) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", entries[i].name);
            cJSON_AddNumberToObject(o, "size", entries[i].size_bytes);
            cJSON_AddItemToArray(arr_p, o);
        }

        static const char *const vj_exts[] = { ".mjpeg", ".mjpg", ".avi", ".jpg", ".jpeg" };
        n = sd_storage_scan_dir(sd_storage_vj_dir(), vj_exts, 5, entries, 32);
        cJSON *arr_v = cJSON_AddArrayToObject(root, "vj");
        for (size_t i = 0; i < n; i++) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", entries[i].name);
            cJSON_AddNumberToObject(o, "size", entries[i].size_bytes);
            cJSON_AddItemToArray(arr_v, o);
        }
        free(entries);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json ? json : "{}", HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

static bool resolve_target_path(httpd_req_t *req, char *out_path, size_t out_len)
{
    char query[256] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    char dir_q[16] = "packs";
    char name_enc[160] = { 0 };
    char name_dec[128] = { 0 };
    char safe_name[128] = { 0 };
    httpd_query_key_value(query, "dir", dir_q, sizeof(dir_q));
    if (httpd_query_key_value(query, "name", name_enc, sizeof(name_enc)) != ESP_OK) {
        return false;
    }
    url_decode(name_dec, name_enc, sizeof(name_dec));
    if (!sanitize_filename(name_dec, safe_name, sizeof(safe_name))) {
        return false;
    }
    const char *base_dir = (strcmp(dir_q, "vj") == 0) ? sd_storage_vj_dir() : sd_storage_packs_dir();
    int n = snprintf(out_path, out_len, "%s/%s", base_dir, safe_name);
    return (n > 0 && (size_t)n < out_len);
}

static esp_err_t http_upload_post(httpd_req_t *req)
{
    if (!sd_storage_is_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD card not mounted");
        return ESP_FAIL;
    }
    char path[SD_PATH_MAX];
    if (!resolve_target_path(req, path, sizeof(path))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing dir or name");
        return ESP_FAIL;
    }

    FILE *f = fopen(path, "wb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to open file on SD");
        return ESP_FAIL;
    }

    uint8_t *buf = malloc(8192);
    if (!buf) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    size_t remaining = req->content_len;
    bool ok = true;
    while (remaining > 0) {
        size_t chunk = (remaining > 8192) ? 8192 : remaining;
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
    if (!resolve_target_path(req, path, sizeof(path))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }
    unlink(path);
    httpd_resp_sendstr(req, "DELETED");
    return ESP_OK;
}

static esp_err_t http_sync_synology_post(httpd_req_t *req)
{
    esp_err_t err = wifi_manager_sync_synology_packs();
    if (err == ESP_OK) {
        httpd_resp_sendstr(req, "Synology pack sync started...");
    } else {
        httpd_resp_sendstr(req, "Sync busy or Wi-Fi/SD unavailable");
    }
    return ESP_OK;
}

static void start_http_server(void)
{
    if (s_httpd != NULL) {
        return;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 8;
    cfg.stack_size = 6144;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to start Web Studio HTTP server");
        return;
    }

    static const httpd_uri_t u_root = { .uri = "/", .method = HTTP_GET, .handler = http_root_get };
    static const httpd_uri_t u_files = { .uri = "/api/files", .method = HTTP_GET, .handler = http_files_get };
    static const httpd_uri_t u_up = { .uri = "/api/upload", .method = HTTP_POST, .handler = http_upload_post };
    static const httpd_uri_t u_del = { .uri = "/api/file", .method = HTTP_DELETE, .handler = http_file_delete };
    static const httpd_uri_t u_sync = { .uri = "/api/sync-synology", .method = HTTP_POST, .handler = http_sync_synology_post };

    httpd_register_uri_handler(s_httpd, &u_root);
    httpd_register_uri_handler(s_httpd, &u_files);
    httpd_register_uri_handler(s_httpd, &u_up);
    httpd_register_uri_handler(s_httpd, &u_del);
    httpd_register_uri_handler(s_httpd, &u_sync);

    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_status.http_running = true;
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "LAN Web Studio running at http://%s/", s_status.ip_str);
}

/* -------------------- Synology KO2 // LIVE Pack Sync -------------------- */

static bool download_url_to_file(const char *url, const char *dst_path)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 12000,
        .buffer_size = 4096,
    };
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
                    if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
                        ok = false;
                        break;
                    }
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

    esp_http_client_config_t cfg = {
        .url = list_url,
        .timeout_ms = 6000,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    int synced = 0;

    if (cli && esp_http_client_open(cli, 0) == ESP_OK) {
        esp_http_client_fetch_headers(cli);
        int code = esp_http_client_get_status_code(cli);
        if (code == 200) {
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
                        char dl_url[280];
                        char dst[SD_PATH_MAX];
                        snprintf(dl_url, sizeof(dl_url), "%s/packs/%s", base_url, safe);
                        snprintf(dst, sizeof(dst), "%s/%s", sd_storage_packs_dir(), safe);
                        if (download_url_to_file(dl_url, dst)) {
                            synced++;
                        }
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
    if (synced > 0) {
        snprintf(s_status.last_sync_msg, sizeof(s_status.last_sync_msg), "Synced %d packs to SD!", synced);
    } else {
        snprintf(s_status.last_sync_msg, sizeof(s_status.last_sync_msg), "Sync: 0 packs (check URL)");
    }
    xSemaphoreGive(s_mux);

    s_sync_busy = false;
    vTaskDelete(NULL);
}

esp_err_t wifi_manager_sync_synology_packs(void)
{
    if (!wifi_manager_is_connected() || !sd_storage_is_mounted() || s_sync_busy) {
        return ESP_ERR_INVALID_STATE;
    }
    s_sync_busy = true;
    if (xTaskCreate(synology_sync_task, "ko2_sync", 8192, NULL, 3, NULL) != pdTRUE) {
        s_sync_busy = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* -------------------- ESP-WiFi (via ESP32-C6 ESP-Hosted) -------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_status.state = WIFI_STATE_DISCONNECTED;
        s_status.ip_str[0] = '\0';
        s_status.rssi = 0;
        xSemaphoreGive(s_mux);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        wifi_ap_record_t ap = { 0 };
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
        }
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
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        goto fail;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
        goto fail;
    }

    (void)esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_init (ESP32-C6) failed: %s", esp_err_to_name(err));
        goto fail;
    }

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        goto fail;
    }

    s_wifi_started = true;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_status.state = WIFI_STATE_DISCONNECTED;
    xSemaphoreGive(s_mux);

    ESP_LOGI(TAG, "ESP32-C6 Wi-Fi 6 ready");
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
    if (s_mux != NULL) {
        return ESP_OK;
    }
    s_mux = xSemaphoreCreateMutex();
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = WIFI_STATE_INITIALIZING;
    snprintf(s_status.synology_url, sizeof(s_status.synology_url), "%s", DEFAULT_SYNOLOGY);

    /* Bring up ESP-Hosted / C6 asynchronously so display boots immediately */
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
    if (!s_wifi_started || !out_aps || max_aps == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_scan_config_t scan_cfg = { 0 };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        return err;
    }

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
    if (!s_wifi_started || !ssid || !ssid[0]) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_config_t cfg = { 0 };
    snprintf((char *)cfg.sta.ssid, sizeof(cfg.sta.ssid), "%s", ssid);
    if (password && password[0]) {
        snprintf((char *)cfg.sta.password, sizeof(cfg.sta.password), "%s", password);
    }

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
