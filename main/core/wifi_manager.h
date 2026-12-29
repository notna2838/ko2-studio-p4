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

#ifdef __cplusplus
}
#endif
