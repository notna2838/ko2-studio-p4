#include "usb_sd_sync.h"
#include "ko2_sequencer.h"
#include "sd_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "usb_sd_sync";

static const uint8_t MAGIC_REQ[8] = { 'K', 'O', '2', 'S', 'D', 'S', 'Y', 'N' };
static const uint8_t MAGIC_ACK[7] = { 'K', 'O', '2', 'A', 'C', 'K', '!' };

#define CMD_PING    0x01
#define CMD_STAT    0x02
#define CMD_OPEN    0x03
#define CMD_DATA    0x04
#define CMD_CLOSE   0x05
#define CMD_DONE    0x06

#define MAX_CHUNK_BYTES (16 * 1024)
#define WRITE_BUF_SIZE  (64 * 1024)

static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t crc32_buf(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(crc & 1U)));
        }
    }
    return ~crc;
}

static bool read_exact(uint8_t *dst, size_t len, uint32_t timeout_ms)
{
    size_t got = 0;
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (got < len) {
        TickType_t now = xTaskGetTickCount();
        if (now >= deadline) return false;
        TickType_t rem = deadline - now;
        if (rem > pdMS_TO_TICKS(100)) rem = pdMS_TO_TICKS(100);
        int n = usb_serial_jtag_read_bytes(dst + got, len - got, rem);
        if (n > 0) got += (size_t)n;
    }
    return true;
}

static void send_reply(uint8_t status, const uint8_t *body, uint32_t body_len)
{
    uint8_t hdr[12];
    memcpy(hdr, MAGIC_ACK, 7);
    hdr[7] = status;
    wr_u32le(&hdr[8], body_len);
    usb_serial_jtag_write_bytes(hdr, sizeof(hdr), pdMS_TO_TICKS(500));
    if (body && body_len > 0) {
        usb_serial_jtag_write_bytes(body, body_len, pdMS_TO_TICKS(500));
    }
}

static bool resolve_rel_path(const char *rel, char *out_abs, size_t out_len)
{
    if (!rel) return false;
    if (strstr(rel, "..") != NULL) return false;
    while (*rel == '/' || *rel == '\\') rel++;
    int n = snprintf(out_abs, out_len, "%s/%s", sd_storage_mount_point(), rel);
    return (n > 0 && (size_t)n < out_len);
}

static void usb_sd_sync_task(void *arg)
{
    (void)arg;
    uint8_t *rx_buf = heap_caps_malloc(MAX_CHUNK_BYTES + 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *wr_buf = heap_caps_malloc(WRITE_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rx_buf || !wr_buf) {
        ESP_LOGE(TAG, "Failed to allocate USB sync buffers");
        free(rx_buf);
        free(wr_buf);
        vTaskDelete(NULL);
        return;
    }

    FILE *cur_file = NULL;
    size_t wr_pos = 0;
    uint32_t cur_written = 0;
    int match = 0;

    while (1) {
        uint8_t b = 0;
        int r = usb_serial_jtag_read_bytes(&b, 1, pdMS_TO_TICKS(200));
        if (r <= 0) continue;

        if (b == MAGIC_REQ[match]) {
            match++;
            if (match < 8) continue;
            match = 0;
        } else {
            match = (b == MAGIC_REQ[0]) ? 1 : 0;
            continue;
        }

        /* Magic matched! Read 1B cmd + 4B payload_len */
        uint8_t cmd_hdr[5];
        if (!read_exact(cmd_hdr, 5, 2000)) continue;
        uint8_t cmd = cmd_hdr[0];
        uint32_t plen = rd_u32le(&cmd_hdr[1]);
        if (plen > MAX_CHUNK_BYTES) {
            send_reply(1, NULL, 0);
            continue;
        }

        if (plen > 0 && !read_exact(rx_buf, plen, 4000)) {
            send_reply(1, NULL, 0);
            continue;
        }
        uint8_t crc_bytes[4];
        if (!read_exact(crc_bytes, 4, 2000)) {
            send_reply(1, NULL, 0);
            continue;
        }
        uint32_t expected_crc = rd_u32le(crc_bytes);
        uint32_t actual_crc = crc32_buf(rx_buf, plen);
        if (expected_crc != actual_crc) {
            send_reply(2, NULL, 0); /* CRC mismatch */
            continue;
        }

        if (cmd == CMD_PING) {
            esp_log_level_set("*", ESP_LOG_NONE);
            uint32_t tot = 0, fre = 0;
            bool ok = sd_storage_is_mounted();
            if (ok) sd_storage_get_space_mb(&tot, &fre);
            uint8_t resp[9];
            resp[0] = ok ? 1 : 0;
            wr_u32le(&resp[1], fre);
            wr_u32le(&resp[5], tot);
            send_reply(0, resp, sizeof(resp));
        } else if (cmd == CMD_STAT) {
            rx_buf[plen] = '\0';
            char abs_p[SD_PATH_MAX];
            uint8_t resp[5] = { 0 };
            if (sd_storage_is_mounted() && resolve_rel_path((const char *)rx_buf, abs_p, sizeof(abs_p))) {
                struct stat st;
                if (stat(abs_p, &st) == 0 && !S_ISDIR(st.st_mode)) {
                    resp[0] = 1;
                    wr_u32le(&resp[1], (uint32_t)st.st_size);
                }
            }
            send_reply(0, resp, sizeof(resp));
        } else if (cmd == CMD_OPEN) {
            if (cur_file) {
                if (wr_pos > 0) fwrite(wr_buf, 1, wr_pos, cur_file);
                fclose(cur_file);
                cur_file = NULL;
                wr_pos = 0;
            }
            rx_buf[plen] = '\0';
            char abs_p[SD_PATH_MAX];
            if (!sd_storage_is_mounted() || !resolve_rel_path((const char *)rx_buf, abs_p, sizeof(abs_p))) {
                send_reply(1, NULL, 0);
                continue;
            }
            char parent[SD_PATH_MAX];
            snprintf(parent, sizeof(parent), "%s", abs_p);
            char *slash = strrchr(parent, '/');
            if (slash && slash != parent) {
                *slash = '\0';
                sd_storage_mkdir_p(parent);
            }
            cur_file = fopen(abs_p, "wb");
            wr_pos = 0;
            cur_written = 0;
            send_reply(cur_file ? 0 : 1, NULL, 0);
        } else if (cmd == CMD_DATA) {
            if (!cur_file) {
                send_reply(1, NULL, 0);
                continue;
            }
            bool ok = true;
            if (wr_pos + plen > WRITE_BUF_SIZE) {
                if (fwrite(wr_buf, 1, wr_pos, cur_file) != wr_pos) ok = false;
                wr_pos = 0;
            }
            if (ok && plen > 0) {
                memcpy(wr_buf + wr_pos, rx_buf, plen);
                wr_pos += plen;
                cur_written += plen;
            }
            send_reply(ok ? 0 : 1, NULL, 0);
        } else if (cmd == CMD_CLOSE) {
            bool ok = true;
            if (cur_file) {
                if (wr_pos > 0 && fwrite(wr_buf, 1, wr_pos, cur_file) != wr_pos) ok = false;
                if (fclose(cur_file) != 0) ok = false;
                cur_file = NULL;
                wr_pos = 0;
            }
            uint8_t resp[4];
            wr_u32le(resp, cur_written);
            send_reply(ok ? 0 : 1, resp, sizeof(resp));
        } else if (cmd == CMD_DONE) {
            if (cur_file) {
                if (wr_pos > 0) fwrite(wr_buf, 1, wr_pos, cur_file);
                fclose(cur_file);
                cur_file = NULL;
                wr_pos = 0;
            }
            ko2_seq_rescan_setlist();
            send_reply(0, NULL, 0);
            esp_log_level_set("*", ESP_LOG_INFO);
        } else {
            send_reply(1, NULL, 0);
        }
    }
}

esp_err_t usb_sd_sync_init(void)
{
    usb_serial_jtag_driver_config_t cfg = {
        .rx_buffer_size = 32768,
        .tx_buffer_size = 4096,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "usb_serial_jtag_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }
    xTaskCreate(usb_sd_sync_task, "usb_sd_sync", 6144, NULL, 5, NULL);
    ESP_LOGI(TAG, "USB COM3 SD File Sync ready (binary KO2SDSYN protocol)");
    return ESP_OK;
}
