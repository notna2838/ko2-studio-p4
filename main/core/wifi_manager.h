#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_SCAN_MAX_APS 16

typedef enum {
    WIFI_STATE_IDLE = 0,
    WIFI_STATE_INITIALIZING,
    WIFI_STATE_DISCONNECTED,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_ERROR,
} wifi_mgr_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t authmode;
} wifi_ap_item_t;

typedef struct {
    wifi_mgr_state_t state;
    char ssid[33];
    char ip_str[20];
    int8_t rssi;
    bool http_running;
    char synology_url[96];
    char last_sync_msg[96];
} wifi_mgr_status_t;

esp_err_t wifi_manager_init(void);
void wifi_manager_get_status(wifi_mgr_status_t *out_status);
bool wifi_manager_is_connected(void);

esp_err_t wifi_manager_scan(wifi_ap_item_t *out_aps, size_t max_aps, size_t *out_count);
esp_err_t wifi_manager_connect(const char *ssid, const char *password, bool save_nvs);
esp_err_t wifi_manager_disconnect(void);

esp_err_t wifi_manager_set_synology_url(const char *url);
esp_err_t wifi_manager_sync_synology_packs(void);

typedef struct {
    char url[128];
    char user[48];
    char token[96];
    char user_id[48];
} jellyfin_cfg_t;

void wifi_manager_get_jellyfin_cfg(jellyfin_cfg_t *out);
esp_err_t wifi_manager_set_jellyfin_cfg(const jellyfin_cfg_t *cfg);

typedef struct {
    uint8_t mode;          /* 0 = NAS Bridge, 1 = Home Assistant, 2 = Local Demo */
    char url[128];         /* e.g. http://192.168.178.193:8144 or :8123 */
    char token[192];       /* Optional NAS token or Home Assistant Long-Lived Token */
    char ha_prefix[48];    /* e.g. linea_micra or linea_mini */
} lm_cfg_t;

void wifi_manager_get_lm_cfg(lm_cfg_t *out);
esp_err_t wifi_manager_set_lm_cfg(const lm_cfg_t *cfg);

#define LM_MAX_BARCODES     24
#define LM_PRESET_META_MAX  6

typedef struct {
    bool enabled;
    char bridge_ip[40];       /* Philips Hue Bridge IP, e.g. 192.168.178.50 */
    char api_user[64];        /* Paired Hue API username */
    uint8_t light_id;         /* Hue light number (1..64) */
    char light_name[32];      /* Friendly light name */
    uint8_t curve;            /* 0=Espresso Dawn, 1=Fiery Hearth, 2=Warm White CT */
    uint8_t min_bri;          /* 1..254 */
    uint8_t max_bri;          /* 1..254 */
    bool off_on_standby;      /* Turn light off when machine is in Standby */
    bool guide_enabled;       /* Show/hide illustrated Barista Workflow Guide tab */
} lm_hue_cfg_t;

typedef struct {
    char code[24];
    char bean[28];
    uint8_t preset_idx;       /* 0..5 */
} lm_barcode_t;

typedef struct {
    char name[28];
    float coffee_target_c;
    uint8_t steam_level;
} lm_preset_meta_t;

void wifi_manager_get_lm_hue_cfg(lm_hue_cfg_t *out);
esp_err_t wifi_manager_set_lm_hue_cfg(const lm_hue_cfg_t *cfg);
size_t wifi_manager_get_lm_barcodes(lm_barcode_t *out, size_t max_items);
esp_err_t wifi_manager_upsert_lm_barcode(const lm_barcode_t *item);
esp_err_t wifi_manager_delete_lm_barcode(const char *code);
void wifi_manager_set_lm_presets_meta(const lm_preset_meta_t *meta, size_t count);
bool wifi_manager_pop_lm_scan(uint8_t *out_preset_idx, char *out_bean, size_t bean_len, char *out_code, size_t code_len);

#ifdef __cplusplus
}
#endif
