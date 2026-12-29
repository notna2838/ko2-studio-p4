#include "usb_midi_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_midi_host";

#define MAX_MIDI_DEVS     2
#define MAX_RX_CALLBACKS  6
#define TX_QUEUE_LEN      256
#define USB_MIDI_PKT_SIZE 4
#define SYSEX_RX_MAX      1024
#define GET_PAGE_BYTES    324U

typedef struct {
    bool in_use;
    uint8_t dev_addr;
    usb_device_handle_t dev_hdl;
    uint8_t intf_num;
    uint8_t alt_setting;
    uint8_t ep_in;
    uint8_t ep_out;
    uint16_t ep_in_mps;
    uint16_t ep_out_mps;
    uint16_t vid;
    uint16_t pid;
    char product_name[48];
    usb_transfer_t *in_xfer;
    usb_transfer_t *out_xfer;
    volatile bool out_busy;
    /* Per-device SysEx RX reassembly */
    uint8_t sysex_buf[SYSEX_RX_MAX];
    size_t sysex_len;
    bool sysex_active;
} midi_dev_t;

typedef struct {
    usb_midi_rx_cb_t cb;
    void *ctx;
} rx_cb_slot_t;

typedef struct {
    uint8_t pkt[USB_MIDI_PKT_SIZE];
} tx_pkt_t;

static usb_host_client_handle_t s_client_hdl = NULL;
static midi_dev_t s_devs[MAX_MIDI_DEVS];
static SemaphoreHandle_t s_dev_mux = NULL;
static SemaphoreHandle_t s_cb_mux = NULL;
static QueueHandle_t s_tx_queue = NULL;
static rx_cb_slot_t s_rx_cbs[MAX_RX_CALLBACKS];

/* Bidirectional TE-FS SysEx request/response synchronization
 * IMPORTANT: s_sysex_sess_sem MUST be a Binary Semaphore (NOT a Mutex!),
 * because LVGL acquires the session and a worker task (ko2_sysex / ko2_flash / ko2_backup)
 * releases it. Giving a FreeRTOS Mutex from another task triggers configASSERT -> PANIC!
 */
static SemaphoreHandle_t s_sysex_sess_sem = NULL;
static SemaphoreHandle_t s_sysex_resp_sem = NULL;
static portMUX_TYPE s_sysex_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_sysex_busy = false;
static volatile uint8_t s_pending_proj_switch = 0;
static volatile bool s_sysex_waiting = false;
static volatile uint16_t s_sysex_wait_req_id = 0;
static volatile int s_sysex_resp_status = -1;
static uint8_t s_sysex_rx_staging[512];
static volatile size_t s_sysex_resp_len = 0;
static uint16_t s_sysex_req_id = 0x300;

static volatile uint32_t s_rx_packets = 0;
static volatile uint32_t s_tx_packets = 0;
static volatile uint32_t s_tx_errors = 0;
static volatile uint8_t s_last_rx_ch = 0;
static volatile uint8_t s_last_note = 0;
static volatile uint8_t s_last_vel = 0;
static volatile uint8_t s_last_cc = 0;
static volatile uint8_t s_last_cc_val = 0;
static volatile uint32_t s_last_act_ms = 0;
static bool s_initialized = false;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static inline uint16_t rd_u16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t rd_u32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline void wr_u16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFF);
    p[1] = (uint8_t)(v & 0xFF);
}

static inline void wr_u32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static size_t te_pack7(const uint8_t *raw, size_t raw_len, uint8_t *out, size_t out_max)
{
    size_t o = 0;
    for (size_t off = 0; off < raw_len; off += 7) {
        size_t chunk = (raw_len - off < 7) ? (raw_len - off) : 7;
        if (o + 1 + chunk > out_max) break;
        uint8_t flags = 0;
        for (size_t bit = 0; bit < chunk; bit++) {
            if (raw[off + bit] & 0x80) flags |= (uint8_t)(1U << bit);
        }
        out[o++] = flags;
        for (size_t bit = 0; bit < chunk; bit++) {
            out[o++] = raw[off + bit] & 0x7F;
        }
    }
    return o;
}

static size_t te_unpack7(const uint8_t *enc, size_t enc_len, uint8_t *out, size_t out_max)
{
    size_t i = 0, o = 0;
    while (i < enc_len && o < out_max) {
        uint8_t flags = enc[i++];
        for (size_t bit = 0; bit < 7 && i < enc_len && o < out_max; bit++) {
            uint8_t b = enc[i++];
            out[o++] = (flags & (1U << bit)) ? (uint8_t)(b | 0x80U) : b;
        }
    }
    return o;
}

static void dispatch_rx_event(const usb_midi_event_t *evt)
{
    if (evt->type == MIDI_EVT_NOTE_ON) {
        s_last_note = evt->data1;
        s_last_vel = evt->data2;
        s_last_act_ms = evt->timestamp_ms;
    } else if (evt->type == MIDI_EVT_CC) {
        s_last_cc = evt->data1;
        s_last_cc_val = evt->data2;
        s_last_act_ms = evt->timestamp_ms;
    }

    rx_cb_slot_t snap[MAX_RX_CALLBACKS];
    if (s_cb_mux && xSemaphoreTake(s_cb_mux, pdMS_TO_TICKS(5)) == pdTRUE) {
        memcpy(snap, s_rx_cbs, sizeof(snap));
        xSemaphoreGive(s_cb_mux);
    } else {
        return;
    }

    for (int i = 0; i < MAX_RX_CALLBACKS; i++) {
        if (snap[i].cb != NULL) {
            snap[i].cb(evt, snap[i].ctx);
        }
    }
}

void usb_midi_emit_internal_event(const usb_midi_event_t *evt)
{
    if (evt == NULL) return;
    usb_midi_event_t copy = *evt;
    if (copy.timestamp_ms == 0) copy.timestamp_ms = now_ms();
    dispatch_rx_event(&copy);
}

static void handle_complete_sysex(const uint8_t *frame, size_t len)
{
    /* frame includes leading 0xF0 and trailing 0xF7 */
    if (len < 8 || frame[0] != 0xF0 || frame[len - 1] != 0xF7) return;
    const uint8_t *body = &frame[1];
    size_t blen = len - 2;
    if (blen < 5) return;
    if (body[0] != 0x00 || body[1] != 0x20 || body[2] != 0x76) return; /* TE MFR */

    if (body[4] == 0x33) {
        /* EP-133 debug frame */
        char msg[96] = { 0 };
        size_t cp = (blen > 5) ? ((blen - 5 < sizeof(msg) - 1) ? (blen - 5) : (sizeof(msg) - 1)) : 0;
        if (cp > 0) memcpy(msg, &body[5], cp);
        ESP_LOGW(TAG, "EP-133 debug frame: %s", msg);
        bool wake = false;
        portENTER_CRITICAL(&s_sysex_lock);
        if (s_sysex_waiting) {
            s_sysex_waiting = false;
            s_sysex_resp_status = -2;
            s_sysex_resp_len = 0;
            wake = true;
        }
        portEXIT_CRITICAL(&s_sysex_lock);
        if (wake && s_sysex_resp_sem) xSemaphoreGive(s_sysex_resp_sem);
        return;
    }

    if (blen < 9 || body[4] != 0x40 || body[7] != 0x05) return;

    bool matched = false;
    portENTER_CRITICAL(&s_sysex_lock);
    if (s_sysex_waiting) {
        uint16_t expected_id = s_sysex_wait_req_id & 0x0FFFU;
        if (body[5] == (uint8_t)(0x20U | (expected_id >> 7)) && body[6] == (uint8_t)(expected_id & 0x7FU)) {
            uint8_t status = body[8];
            size_t ulen = 0;
            if (blen > 9) {
                ulen = te_unpack7(&body[9], blen - 9, s_sysex_rx_staging, sizeof(s_sysex_rx_staging));
            }
            s_sysex_resp_status = (int)status;
            s_sysex_resp_len = ulen;
            s_sysex_waiting = false;
            matched = true;
        }
    }
    portEXIT_CRITICAL(&s_sysex_lock);
    if (matched && s_sysex_resp_sem) xSemaphoreGive(s_sysex_resp_sem);
}

static void feed_sysex_bytes(midi_dev_t *dev, const uint8_t *bytes, size_t count, bool is_end)
{
    for (size_t i = 0; i < count; i++) {
        uint8_t b = bytes[i];
        if (b == 0xF0) {
            dev->sysex_len = 0;
            dev->sysex_active = true;
            dev->sysex_buf[dev->sysex_len++] = b;
        } else if (dev->sysex_active) {
            if (dev->sysex_len < SYSEX_RX_MAX) {
                dev->sysex_buf[dev->sysex_len++] = b;
            }
            if (b == 0xF7) {
                dev->sysex_active = false;
                handle_complete_sysex(dev->sysex_buf, dev->sysex_len);
                dev->sysex_len = 0;
            }
        }
    }
    if (is_end && dev->sysex_active) {
        dev->sysex_active = false;
        dev->sysex_len = 0;
    }
}

static void parse_usb_midi_packet(midi_dev_t *dev, uint8_t port_idx, const uint8_t pkt[4])
{
    uint8_t cin = pkt[0] & 0x0F;
    uint8_t status = pkt[1];
    uint8_t d1 = pkt[2];
    uint8_t d2 = pkt[3];

    if (cin == 0) return;
    s_rx_packets++;

    /* SysEx reassembly */
    if (cin == 0x04) { feed_sysex_bytes(dev, &pkt[1], 3, false); s_last_act_ms = now_ms(); return; }
    if (cin == 0x05) { feed_sysex_bytes(dev, &pkt[1], 1, true);  s_last_act_ms = now_ms(); return; }
    if (cin == 0x06) { feed_sysex_bytes(dev, &pkt[1], 2, true);  s_last_act_ms = now_ms(); return; }
    if (cin == 0x07) { feed_sysex_bytes(dev, &pkt[1], 3, true);  s_last_act_ms = now_ms(); return; }

    usb_midi_event_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.port_idx = port_idx;
    evt.channel = status & 0x0F;
    evt.data1 = d1 & 0x7F;
    evt.data2 = d2 & 0x7F;
    evt.timestamp_ms = now_ms();

    switch (cin) {
    case 0x08:
        evt.type = MIDI_EVT_NOTE_OFF;
        evt.data2 = 0;
        dispatch_rx_event(&evt);
        break;
    case 0x09:
        evt.type = (evt.data2 > 0) ? MIDI_EVT_NOTE_ON : MIDI_EVT_NOTE_OFF;
        if (evt.type == MIDI_EVT_NOTE_ON) {
            s_last_rx_ch = evt.channel;
            ESP_LOGI(TAG, "USB-MIDI RX [%02X %02X %02X %02X] NoteOn ch=%u note=%u vel=%u",
                     pkt[0], pkt[1], pkt[2], pkt[3],
                     (unsigned)(evt.channel + 1), (unsigned)evt.data1, (unsigned)evt.data2);
        }
        dispatch_rx_event(&evt);
        break;
    case 0x0B:
        evt.type = MIDI_EVT_CC;
        dispatch_rx_event(&evt);
        break;
    case 0x0E:
        evt.type = MIDI_EVT_PITCH_BEND;
        evt.pitch_bend = (int16_t)(((int)(d2 & 0x7F) << 7) | (d1 & 0x7F)) - 8192;
        dispatch_rx_event(&evt);
        break;
    case 0x0F:
        if (status == 0xF8) { evt.type = MIDI_EVT_CLOCK; dispatch_rx_event(&evt); }
        else if (status == 0xFA) { evt.type = MIDI_EVT_START; dispatch_rx_event(&evt); }
        else if (status == 0xFB) { evt.type = MIDI_EVT_CONTINUE; dispatch_rx_event(&evt); }
        else if (status == 0xFC) { evt.type = MIDI_EVT_STOP; dispatch_rx_event(&evt); }
        break;
    default:
        s_last_act_ms = evt.timestamp_ms;
        break;
    }
}

static void in_xfer_cb(usb_transfer_t *xfer)
{
    midi_dev_t *dev = (midi_dev_t *)xfer->context;
    if (dev == NULL || !dev->in_use) return;

    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        uint8_t port_idx = (uint8_t)(dev - s_devs);
        int len = xfer->actual_num_bytes;
        for (int off = 0; off + 4 <= len; off += 4) {
            parse_usb_midi_packet(dev, port_idx, &xfer->data_buffer[off]);
        }
    }

    if (dev->in_use && xfer->status != USB_TRANSFER_STATUS_NO_DEVICE &&
        xfer->status != USB_TRANSFER_STATUS_CANCELED) {
        usb_host_transfer_submit(xfer);
    }
}

static void out_xfer_cb(usb_transfer_t *xfer)
{
    midi_dev_t *dev = (midi_dev_t *)xfer->context;
    if (xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        s_tx_errors++;
        if (s_tx_errors <= 10 || (s_tx_errors % 50) == 0) {
            ESP_LOGW(TAG, "USB-MIDI OUT xfer failed: status=%d (err#=%u)",
                     (int)xfer->status, (unsigned)s_tx_errors);
        }
    }
    if (dev != NULL) dev->out_busy = false;
}

static void read_product_string(usb_device_handle_t dev_hdl, const usb_device_desc_t *dev_desc, char *out, size_t out_len)
{
    snprintf(out, out_len, "USB MIDI (%04X:%04X)", dev_desc->idVendor, dev_desc->idProduct);
    if (dev_desc->idVendor == 0x2367) {
        snprintf(out, out_len, "EP-133 K.O. II");
    }

    usb_device_info_t info;
    if (usb_host_device_info(dev_hdl, &info) == ESP_OK && info.str_desc_product != NULL) {
        const usb_str_desc_t *sd = info.str_desc_product;
        int chars = (sd->bLength >= 2) ? (sd->bLength - 2) / 2 : 0;
        if (chars > 0) {
            size_t j = 0;
            for (int i = 0; i < chars && j + 1 < out_len; i++) {
                uint16_t ch = sd->wData[i];
                out[j++] = (ch >= 0x20 && ch <= 0x7E) ? (char)ch : ' ';
            }
            out[j] = '\0';
        }
    }
}

static bool find_midi_endpoints(const usb_config_desc_t *cfg_desc,
                                uint8_t *out_intf, uint8_t *out_alt,
                                uint8_t *out_ep_in, uint16_t *out_in_mps,
                                uint8_t *out_ep_out, uint16_t *out_out_mps)
{
    int offset = 0;
    const usb_standard_desc_t *desc = (const usb_standard_desc_t *)cfg_desc;
    bool in_midi_intf = false;
    uint8_t cur_intf = 0, cur_alt = 0, ep_in = 0, ep_out = 0;
    uint16_t in_mps = 64, out_mps = 64;

    while (desc != NULL) {
        if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t *intf = (const usb_intf_desc_t *)desc;
            if (in_midi_intf && (ep_in != 0 || ep_out != 0)) break;
            if (intf->bInterfaceClass == 0x01 && intf->bInterfaceSubClass == 0x03) {
                in_midi_intf = true;
                cur_intf = intf->bInterfaceNumber;
                cur_alt = intf->bAlternateSetting;
                ep_in = ep_out = 0;
            } else {
                in_midi_intf = false;
            }
        } else if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && in_midi_intf) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)desc;
            uint8_t xfer_type = ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK;
            if (xfer_type == USB_BM_ATTRIBUTES_XFER_BULK || xfer_type == USB_BM_ATTRIBUTES_XFER_INT) {
                if (ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
                    if (ep_in == 0) { ep_in = ep->bEndpointAddress; in_mps = ep->wMaxPacketSize; }
                } else {
                    if (ep_out == 0) { ep_out = ep->bEndpointAddress; out_mps = ep->wMaxPacketSize; }
                }
            }
        }
        desc = usb_parse_next_descriptor(desc, cfg_desc->wTotalLength, &offset);
    }

    if (ep_in == 0 && ep_out == 0) return false;
    *out_intf = cur_intf;
    *out_alt = cur_alt;
    *out_ep_in = ep_in;
    *out_in_mps = (in_mps > 0 && in_mps <= 512) ? in_mps : 64;
    *out_ep_out = ep_out;
    *out_out_mps = (out_mps > 0 && out_mps <= 512) ? out_mps : 64;
    return true;
}

static void attach_device(uint8_t dev_addr)
{
    usb_device_handle_t dev_hdl = NULL;
    if (usb_host_device_open(s_client_hdl, dev_addr, &dev_hdl) != ESP_OK) return;

    const usb_device_desc_t *dev_desc = NULL;
    const usb_config_desc_t *cfg_desc = NULL;
    if (usb_host_get_device_descriptor(dev_hdl, &dev_desc) != ESP_OK ||
        usb_host_get_active_config_descriptor(dev_hdl, &cfg_desc) != ESP_OK) {
        usb_host_device_close(s_client_hdl, dev_hdl);
        return;
    }

    uint8_t intf = 0, alt = 0, ep_in = 0, ep_out = 0;
    uint16_t in_mps = 64, out_mps = 64;
    if (!find_midi_endpoints(cfg_desc, &intf, &alt, &ep_in, &in_mps, &ep_out, &out_mps)) {
        usb_host_device_close(s_client_hdl, dev_hdl);
        return;
    }

    if (usb_host_interface_claim(s_client_hdl, dev_hdl, intf, alt) != ESP_OK) {
        usb_host_device_close(s_client_hdl, dev_hdl);
        return;
    }

    xSemaphoreTake(s_dev_mux, portMAX_DELAY);
    midi_dev_t *slot = NULL;
    for (int i = 0; i < MAX_MIDI_DEVS; i++) {
        if (!s_devs[i].in_use) { slot = &s_devs[i]; break; }
    }
    if (slot == NULL) {
        xSemaphoreGive(s_dev_mux);
        usb_host_interface_release(s_client_hdl, dev_hdl, intf);
        usb_host_device_close(s_client_hdl, dev_hdl);
        return;
    }

    memset(slot, 0, sizeof(*slot));
    slot->in_use = true;
    slot->dev_addr = dev_addr;
    slot->dev_hdl = dev_hdl;
    slot->intf_num = intf;
    slot->alt_setting = alt;
    slot->ep_in = ep_in;
    slot->ep_out = ep_out;
    slot->ep_in_mps = in_mps;
    slot->ep_out_mps = out_mps;
    slot->vid = dev_desc->idVendor;
    slot->pid = dev_desc->idProduct;
    read_product_string(dev_hdl, dev_desc, slot->product_name, sizeof(slot->product_name));

    if (ep_in != 0 && usb_host_transfer_alloc(in_mps, 0, &slot->in_xfer) == ESP_OK) {
        slot->in_xfer->device_handle = dev_hdl;
        slot->in_xfer->bEndpointAddress = ep_in;
        slot->in_xfer->num_bytes = in_mps;
        slot->in_xfer->callback = in_xfer_cb;
        slot->in_xfer->context = slot;
        usb_host_transfer_submit(slot->in_xfer);
    }

    if (ep_out != 0 && usb_host_transfer_alloc(out_mps, 0, &slot->out_xfer) == ESP_OK) {
        slot->out_xfer->device_handle = dev_hdl;
        slot->out_xfer->bEndpointAddress = ep_out;
        slot->out_xfer->timeout_ms = 120;
        slot->out_xfer->callback = out_xfer_cb;
        slot->out_xfer->context = slot;
    }
    xSemaphoreGive(s_dev_mux);

    ESP_LOGI(TAG, "USB MIDI Connected: %s (VID=%04X PID=%04X, intf=%u, IN=0x%02X/%u, OUT=0x%02X/%u)",
             slot->product_name, slot->vid, slot->pid, intf, ep_in, in_mps, ep_out, out_mps);
}

static void detach_device(usb_device_handle_t dev_hdl)
{
    xSemaphoreTake(s_dev_mux, portMAX_DELAY);
    for (int i = 0; i < MAX_MIDI_DEVS; i++) {
        if (s_devs[i].in_use && s_devs[i].dev_hdl == dev_hdl) {
            midi_dev_t *slot = &s_devs[i];
            ESP_LOGI(TAG, "USB MIDI Disconnected: %s", slot->product_name);
            slot->in_use = false;
            if (slot->ep_in != 0) { usb_host_endpoint_halt(dev_hdl, slot->ep_in); usb_host_endpoint_flush(dev_hdl, slot->ep_in); }
            if (slot->ep_out != 0) { usb_host_endpoint_halt(dev_hdl, slot->ep_out); usb_host_endpoint_flush(dev_hdl, slot->ep_out); }
            if (slot->in_xfer) { usb_host_transfer_free(slot->in_xfer); slot->in_xfer = NULL; }
            if (slot->out_xfer) { usb_host_transfer_free(slot->out_xfer); slot->out_xfer = NULL; }
            usb_host_interface_release(s_client_hdl, dev_hdl, slot->intf_num);
            usb_host_device_close(s_client_hdl, dev_hdl);
            memset(slot, 0, sizeof(*slot));
            break;
        }
    }
    xSemaphoreGive(s_dev_mux);
}

static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    (void)arg;
    if (event_msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) attach_device(event_msg->new_dev.address);
    else if (event_msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) detach_device(event_msg->dev_gone.dev_hdl);
}

static void usb_lib_task(void *arg)
{
    (void)arg;
    while (1) { uint32_t f = 0; usb_host_lib_handle_events(portMAX_DELAY, &f); }
}

static void usb_client_task(void *arg)
{
    (void)arg;
    while (1) { usb_host_client_handle_events(s_client_hdl, pdMS_TO_TICKS(50)); }
}

/* Fixed TX task: splits any coalesced batch into <= ep_out_mps chunks (e.g. 32B on EP-133) — NEVER drops SysEx tail! */
static void usb_tx_task(void *arg)
{
    (void)arg;
    tx_pkt_t first;
    uint8_t batch[64];

    while (1) {
        if (xQueueReceive(s_tx_queue, &first, portMAX_DELAY) != pdTRUE) continue;

        size_t batch_len = 0;
        memcpy(&batch[batch_len], first.pkt, USB_MIDI_PKT_SIZE);
        batch_len += USB_MIDI_PKT_SIZE;

        tx_pkt_t next;
        while (batch_len + USB_MIDI_PKT_SIZE <= sizeof(batch) &&
               xQueueReceive(s_tx_queue, &next, 0) == pdTRUE) {
            memcpy(&batch[batch_len], next.pkt, USB_MIDI_PKT_SIZE);
            batch_len += USB_MIDI_PKT_SIZE;
        }

        if (xSemaphoreTake(s_dev_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
            for (int i = 0; i < MAX_MIDI_DEVS; i++) {
                midi_dev_t *dev = &s_devs[i];
                if (!dev->in_use || dev->out_xfer == NULL || dev->ep_out_mps < 4) continue;

                size_t mps = (size_t)(dev->ep_out_mps & ~3U);
                if (mps < 4) mps = 4;

                size_t off = 0;
                while (off < batch_len && dev->in_use) {
                    int wait_ms = 0;
                    while (dev->out_busy && wait_ms < 60) {
                        vTaskDelay(pdMS_TO_TICKS(1));
                        wait_ms++;
                    }
                    if (dev->out_busy || !dev->in_use) {
                        s_tx_errors++;
                        break;
                    }

                    size_t chunk = batch_len - off;
                    if (chunk > mps) chunk = mps;

                    memcpy(dev->out_xfer->data_buffer, &batch[off], chunk);
                    dev->out_xfer->num_bytes = (int)chunk;
                    dev->out_xfer->timeout_ms = 120;
                    dev->out_busy = true;
                    esp_err_t serr = usb_host_transfer_submit(dev->out_xfer);
                    if (serr == ESP_OK) {
                        s_tx_packets += (uint32_t)(chunk / 4);
                        s_last_act_ms = now_ms();
                    } else {
                        dev->out_busy = false;
                        s_tx_errors++;
                        ESP_LOGW(TAG, "USB-MIDI OUT submit err: %s", esp_err_to_name(serr));
                        break;
                    }
                    off += chunk;
                }
            }
            xSemaphoreGive(s_dev_mux);
        }
    }
}

esp_err_t usb_midi_host_init(void)
{
    if (s_initialized) return ESP_OK;

    s_dev_mux = xSemaphoreCreateMutex();
    s_cb_mux = xSemaphoreCreateMutex();
    s_sysex_sess_sem = xSemaphoreCreateBinary();
    s_sysex_resp_sem = xSemaphoreCreateBinary();
    s_tx_queue = xQueueCreate(TX_QUEUE_LEN, sizeof(tx_pkt_t));
    if (!s_dev_mux || !s_cb_mux || !s_sysex_sess_sem || !s_sysex_resp_sem || !s_tx_queue) {
        return ESP_ERR_NO_MEM;
    }
    /* Binary semaphore starts empty; make the single SysEx session token available */
    xSemaphoreGive(s_sysex_sess_sem);

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        return err;
    }

    const usb_host_client_config_t client_cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    err = usb_host_client_register(&client_cfg, &s_client_hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_client_register failed: %s", esp_err_to_name(err));
        return err;
    }

    xTaskCreate(usb_lib_task, "usb_lib", 4096, NULL, 6, NULL);
    xTaskCreate(usb_client_task, "usb_midi_cli", 4096, NULL, 5, NULL);
    xTaskCreate(usb_tx_task, "usb_midi_tx", 3072, NULL, 5, NULL);

    s_initialized = true;
    ESP_LOGI(TAG, "USB Host MIDI ready (bidirectional SysEx + multi-packet MPS chunking)");
    return ESP_OK;
}

int usb_midi_register_rx_callback(usb_midi_rx_cb_t cb, void *user_ctx)
{
    if (!cb || !s_cb_mux) return -1;
    int found = -1;
    xSemaphoreTake(s_cb_mux, portMAX_DELAY);
    for (int i = 0; i < MAX_RX_CALLBACKS; i++) {
        if (s_rx_cbs[i].cb == NULL) {
            s_rx_cbs[i].cb = cb;
            s_rx_cbs[i].ctx = user_ctx;
            found = i;
            break;
        }
    }
    xSemaphoreGive(s_cb_mux);
    return found;
}

void usb_midi_unregister_rx_callback(int slot)
{
    if (slot < 0 || slot >= MAX_RX_CALLBACKS || !s_cb_mux) return;
    xSemaphoreTake(s_cb_mux, portMAX_DELAY);
    s_rx_cbs[slot].cb = NULL;
    s_rx_cbs[slot].ctx = NULL;
    xSemaphoreGive(s_cb_mux);
}

void usb_midi_get_status(usb_midi_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (s_dev_mux && xSemaphoreTake(s_dev_mux, pdMS_TO_TICKS(10)) == pdTRUE) {
        for (int i = 0; i < MAX_MIDI_DEVS; i++) {
            if (s_devs[i].in_use) {
                if (!out->connected) {
                    out->connected = true;
                    out->vid = s_devs[i].vid;
                    out->pid = s_devs[i].pid;
                    snprintf(out->product_name, sizeof(out->product_name), "%s", s_devs[i].product_name);
                }
                out->device_count++;
            }
        }
        xSemaphoreGive(s_dev_mux);
    }
    out->rx_packets = s_rx_packets;
    out->tx_packets = s_tx_packets;
    out->tx_errors = s_tx_errors;
    out->last_rx_ch = s_last_rx_ch;
    out->last_note = s_last_note;
    out->last_velocity = s_last_vel;
    out->last_cc = s_last_cc;
    out->last_cc_val = s_last_cc_val;
    out->last_activity_ms = s_last_act_ms;
}

bool usb_midi_is_connected(void)
{
    usb_midi_status_t st = { 0 };
    usb_midi_get_status(&st);
    return st.connected;
}

uint8_t usb_midi_get_target_channel(void)
{
    return s_last_rx_ch & 0x0F;
}

static esp_err_t enqueue_pkt(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3)
{
    if (!s_initialized || !s_tx_queue) return ESP_ERR_INVALID_STATE;
    tx_pkt_t p = { .pkt = { b0, b1, b2, b3 } };
    return (xQueueSend(s_tx_queue, &p, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t usb_midi_send_note_on(uint8_t channel, uint8_t note, uint8_t velocity)
{
    uint8_t v = (velocity == 0) ? 1 : (velocity & 0x7F);
    return enqueue_pkt(0x09, (uint8_t)(0x90 | (channel & 0x0F)), note & 0x7F, v);
}

esp_err_t usb_midi_send_note_off(uint8_t channel, uint8_t note)
{
    return enqueue_pkt(0x08, (uint8_t)(0x80 | (channel & 0x0F)), note & 0x7F, 0);
}

esp_err_t usb_midi_send_cc(uint8_t channel, uint8_t cc, uint8_t value)
{
    return enqueue_pkt(0x0B, (uint8_t)(0xB0 | (channel & 0x0F)), cc & 0x7F, value & 0x7F);
}

esp_err_t usb_midi_send_clock(void) { return enqueue_pkt(0x0F, 0xF8, 0, 0); }
esp_err_t usb_midi_send_start(void) { return enqueue_pkt(0x0F, 0xFA, 0, 0); }
esp_err_t usb_midi_send_stop(void)  { return enqueue_pkt(0x0F, 0xFC, 0, 0); }

esp_err_t usb_midi_send_all_notes_off(void)
{
    for (uint8_t ch = 0; ch < 16; ch++) usb_midi_send_cc(ch, 123, 0);
    return usb_midi_send_stop();
}

esp_err_t usb_midi_send_sysex(const uint8_t *data, size_t len)
{
    if (!s_initialized || !s_tx_queue || !data || len < 2) return ESP_ERR_INVALID_ARG;
    size_t i = 0;
    while (i < len) {
        size_t rem = len - i;
        tx_pkt_t p = { .pkt = { 0, 0, 0, 0 } };
        if (rem > 3) {
            p.pkt[0] = 0x04;
            p.pkt[1] = data[i]; p.pkt[2] = data[i + 1]; p.pkt[3] = data[i + 2];
            i += 3;
        } else if (rem == 3) {
            p.pkt[0] = 0x07;
            p.pkt[1] = data[i]; p.pkt[2] = data[i + 1]; p.pkt[3] = data[i + 2];
            i += 3;
        } else if (rem == 2) {
            p.pkt[0] = 0x06;
            p.pkt[1] = data[i]; p.pkt[2] = data[i + 1];
            i += 2;
        } else {
            p.pkt[0] = 0x05;
            p.pkt[1] = data[i];
            i += 1;
        }
        if (xQueueSend(s_tx_queue, &p, pdMS_TO_TICKS(200)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

/* ==================== Bidirectional EP-133 OS 2.5.1 TE-FS Engine ==================== */

bool usb_midi_ep133_is_busy(void) { return s_sysex_busy; }

bool usb_midi_ep133_acquire_session(void)
{
    if (!s_sysex_sess_sem) return false;
    if (xSemaphoreTake(s_sysex_sess_sem, 0) != pdTRUE) return false;
    s_sysex_busy = true;
    return true;
}

void usb_midi_ep133_release_session(void)
{
    s_sysex_busy = false;
    if (s_sysex_sess_sem) xSemaphoreGive(s_sysex_sess_sem);
}

static esp_err_t te_file_request(const uint8_t *payload, size_t payload_len,
                                 uint8_t *resp_out, size_t resp_cap, size_t *resp_len,
                                 uint32_t timeout_ms)
{
    if (!usb_midi_is_connected()) return ESP_ERR_INVALID_STATE;
    if (payload_len > 540) return ESP_ERR_INVALID_ARG;

    uint8_t *frame = (uint8_t *)heap_caps_malloc(768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame) frame = malloc(768);
    if (!frame) return ESP_ERR_NO_MEM;

    uint16_t req_id = s_sysex_req_id++ & 0x0FFFU;
    size_t pos = 0;
    frame[pos++] = 0xF0;
    frame[pos++] = 0x00;
    frame[pos++] = 0x20;
    frame[pos++] = 0x76;
    frame[pos++] = 0x33;
    frame[pos++] = 0x40;
    frame[pos++] = (uint8_t)(0x40U | 0x20U | ((req_id >> 7) & 0x1FU));
    frame[pos++] = (uint8_t)(req_id & 0x7FU);
    frame[pos++] = 0x05;
    pos += te_pack7(payload, payload_len, &frame[pos], 768 - pos - 1);
    frame[pos++] = 0xF7;

    /* Drain stale semaphore and arm staging receiver under critical section */
    xSemaphoreTake(s_sysex_resp_sem, 0);
    portENTER_CRITICAL(&s_sysex_lock);
    s_sysex_resp_len = 0;
    s_sysex_resp_status = -1;
    s_sysex_wait_req_id = req_id;
    s_sysex_waiting = true;
    portEXIT_CRITICAL(&s_sysex_lock);

    esp_err_t err = usb_midi_send_sysex(frame, pos);
    free(frame);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_sysex_lock);
        s_sysex_waiting = false;
        portEXIT_CRITICAL(&s_sysex_lock);
        return err;
    }

    if (xSemaphoreTake(s_sysex_resp_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        portENTER_CRITICAL(&s_sysex_lock);
        s_sysex_waiting = false;
        portEXIT_CRITICAL(&s_sysex_lock);
        ESP_LOGW(TAG, "EP-133 SysEx req 0x%03X timed out (%u ms)", req_id, (unsigned)timeout_ms);
        return ESP_ERR_TIMEOUT;
    }

    size_t rlen = 0;
    int rstatus = -1;
    portENTER_CRITICAL(&s_sysex_lock);
    rlen = s_sysex_resp_len;
    rstatus = s_sysex_resp_status;
    if (resp_out && resp_cap > 0 && rlen > 0) {
        size_t cp = (rlen <= resp_cap) ? rlen : resp_cap;
        memcpy(resp_out, s_sysex_rx_staging, cp);
        rlen = cp;
    }
    portEXIT_CRITICAL(&s_sysex_lock);

    if (resp_len) *resp_len = rlen;
    if (rstatus != 0) {
        ESP_LOGW(TAG, "EP-133 SysEx req 0x%03X rejected (status=%d)", req_id, rstatus);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t usb_midi_ep133_init_session(uint32_t *out_chunk_size)
{
    uint8_t req[6] = { 0x01, 0x01, 0x00, 0x40, 0x00, 0x00 };
    uint8_t resp[64] = { 0 };
    size_t rlen = 0;
    esp_err_t err = te_file_request(req, sizeof(req), resp, sizeof(resp), &rlen, 3500);
    if (err != ESP_OK) return err;
    uint32_t cs = 512;
    if (rlen >= 5) {
        uint32_t v = rd_u32be(&resp[1]);
        if (v >= 64 && v <= 1024) cs = v;
    }
    if (out_chunk_size) *out_chunk_size = cs;
    return ESP_OK;
}

esp_err_t usb_midi_ep133_get_meta(uint16_t node, char *json_out, size_t json_cap)
{
    if (!json_out || json_cap < 4) return ESP_ERR_INVALID_ARG;
    json_out[0] = '\0';
    size_t pos = 0;
    uint8_t resp[400];

    for (uint16_t page = 0; page < 16; page++) {
        uint8_t req[6] = { 0x07, 0x02, 0, 0, 0, 0 };
        wr_u16be(&req[2], node);
        wr_u16be(&req[4], page);
        size_t rlen = 0;
        esp_err_t err = te_file_request(req, sizeof(req), resp, sizeof(resp), &rlen, 3500);
        if (err != ESP_OK) return err;
        if (rlen <= 2) break;
        if (rd_u16be(resp) != page) return ESP_ERR_INVALID_RESPONSE;

        size_t slice_end = rlen;
        bool has_zero = false;
        for (size_t i = 2; i < rlen; i++) {
            if (resp[i] == 0) { slice_end = i; has_zero = true; break; }
        }
        size_t copy_n = slice_end - 2;
        if (pos + copy_n >= json_cap) copy_n = json_cap - 1 - pos;
        if (copy_n > 0) {
            memcpy(&json_out[pos], &resp[2], copy_n);
            pos += copy_n;
            json_out[pos] = '\0';
        }
        if (has_zero || resp[rlen - 1] == 0) break;
    }
    return ESP_OK;
}

esp_err_t usb_midi_ep133_set_meta(uint16_t node, const char *json_str)
{
    if (!json_str) return ESP_ERR_INVALID_ARG;
    size_t jlen = strlen(json_str);
    if (jlen > 240) return ESP_ERR_INVALID_ARG;
    uint8_t req[256];
    req[0] = 0x07;
    req[1] = 0x01;
    wr_u16be(&req[2], node);
    memcpy(&req[4], json_str, jlen);
    req[4 + jlen] = 0x00;

    uint8_t resp[32];
    size_t rlen = 0;
    return te_file_request(req, 5 + jlen, resp, sizeof(resp), &rlen, 4000);
}

esp_err_t usb_midi_ep133_list_nodes(uint16_t parent_node, ep133_node_t *out, size_t max_nodes,
                                    size_t *out_count, volatile bool *cancel_flag)
{
    if (out_count) *out_count = 0;
    if (!out || max_nodes == 0) return ESP_ERR_INVALID_ARG;

    uint8_t *resp = (uint8_t *)heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp) resp = malloc(512);
    if (!resp) return ESP_ERR_NO_MEM;

    size_t count = 0;
    esp_err_t err = ESP_OK;

    for (uint16_t page = 0; page < 256 && count < max_nodes; page++) {
        if (cancel_flag && *cancel_flag) { err = ESP_ERR_INVALID_STATE; break; }
        uint8_t req[5] = { 0x04, 0, 0, 0, 0 };
        wr_u16be(&req[1], page);
        wr_u16be(&req[3], parent_node);
        size_t rlen = 0;
        err = te_file_request(req, sizeof(req), resp, 512, &rlen, 4000);
        if (err != ESP_OK) break;
        if (rlen <= 2) break;
        if (rd_u16be(resp) != page) { err = ESP_ERR_INVALID_RESPONSE; break; }

        size_t off = 2;
        while (off + 7 <= rlen && count < max_nodes) {
            ep133_node_t *n = &out[count++];
            memset(n, 0, sizeof(*n));
            n->id = rd_u16be(&resp[off]);
            n->flags = resp[off + 2];
            n->size = rd_u32be(&resp[off + 3]);
            size_t nend = off + 7;
            while (nend < rlen && resp[nend] != 0) nend++;
            size_t nlen = nend - (off + 7);
            if (nlen >= sizeof(n->name)) nlen = sizeof(n->name) - 1;
            if (nlen > 0) memcpy(n->name, &resp[off + 7], nlen);
            n->name[nlen] = '\0';
            off = nend + 1;
        }
    }

    free(resp);
    if (out_count) *out_count = count;
    return err;
}

esp_err_t usb_midi_ep133_file_read(uint16_t fid, ep133_read_chunk_cb_t cb, void *ctx,
                                   uint32_t *out_size, volatile bool *cancel_flag)
{
    if (!cb) return ESP_ERR_INVALID_ARG;
    uint8_t *resp = (uint8_t *)heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp) resp = malloc(512);
    if (!resp) return ESP_ERR_NO_MEM;

    uint8_t open_req[8] = { 0x03, 0x00, 0, 0, 0, 0, 0, 0 };
    wr_u16be(&open_req[2], fid);
    size_t rlen = 0;
    esp_err_t err = te_file_request(open_req, sizeof(open_req), resp, 512, &rlen, 5000);
    if (err != ESP_OK || rlen < 7) {
        free(resp);
        return (err == ESP_OK) ? ESP_ERR_INVALID_RESPONSE : err;
    }

    uint32_t total_size = rd_u32be(&resp[3]);
    if (out_size) *out_size = total_size;

    uint32_t page_count = (total_size + GET_PAGE_BYTES - 1U) / GET_PAGE_BYTES;
    uint32_t written = 0;

    for (uint32_t page = 0; page < page_count; page++) {
        if (cancel_flag && *cancel_flag) { err = ESP_ERR_INVALID_STATE; break; }
        uint8_t pg_req[4] = { 0x03, 0x01, (uint8_t)((page >> 8) & 0xFF), (uint8_t)(page & 0xFF) };
        rlen = 0;
        err = te_file_request(pg_req, sizeof(pg_req), resp, 512, &rlen, 5000);
        if (err != ESP_OK || rlen < 2 || rd_u16be(resp) != (uint16_t)page) {
            err = (err == ESP_OK) ? ESP_ERR_INVALID_RESPONSE : err;
            break;
        }
        size_t take = rlen - 2;
        if (written + take > total_size) take = total_size - written;
        if (take > 0 && !cb(&resp[2], take, written, total_size, ctx)) {
            err = ESP_FAIL;
            break;
        }
        written += (uint32_t)take;
        if (written >= total_size) break;
        vTaskDelay(pdMS_TO_TICKS(4));
    }

    free(resp);
    return err;
}

static size_t calc_put_payload_bytes(uint32_t device_chunk_size)
{
    if (device_chunk_size < 64) return 433;
    int max_packed = (int)device_chunk_size - 6;
    const int overhead = 11;
    if (max_packed <= overhead) return 433;
    int avail = max_packed - 1 - overhead;
    int res = avail - (avail / 8);
    if (res < 32) res = 32;
    if (res > 433) res = 433;
    return (size_t)res;
}

esp_err_t usb_midi_ep133_file_write(uint16_t fid, const uint8_t *data, size_t len,
                                    uint16_t parent_id, const char *name, uint8_t flags,
                                    ep133_prog_cb_t prog_cb, void *ctx, volatile bool *cancel_flag)
{
    if (!data && len > 0) return ESP_ERR_INVALID_ARG;

    uint32_t chunk_size = 512;
    esp_err_t err = usb_midi_ep133_init_session(&chunk_size);
    if (err != ESP_OK) return err;

    size_t payload_max = calc_put_payload_bytes(chunk_size);
    uint8_t *req = (uint8_t *)heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!req) req = malloc(512);
    if (!req) return ESP_ERR_NO_MEM;

    /* 1. PUT OPEN */
    char clean_name[33] = { 0 };
    snprintf(clean_name, sizeof(clean_name), "%s", (name && name[0]) ? name : "01");
    size_t nlen = strlen(clean_name);
    req[0] = 0x02;
    req[1] = 0x00;
    req[2] = flags;
    wr_u16be(&req[3], fid);
    wr_u16be(&req[5], parent_id);
    wr_u32be(&req[7], (uint32_t)len);
    memcpy(&req[11], clean_name, nlen);
    req[11 + nlen] = 0x00;

    uint8_t resp[32];
    size_t rlen = 0;
    err = te_file_request(req, 12 + nlen, resp, sizeof(resp), &rlen, 15000);
    if (err != ESP_OK) { free(req); return err; }

    /* 2. PUT DATA PAGES */
    uint16_t page = 0;
    size_t off = 0;
    while (off < len) {
        if (cancel_flag && *cancel_flag) { err = ESP_ERR_INVALID_STATE; break; }
        size_t take = len - off;
        if (take > payload_max) take = payload_max;
        req[0] = 0x02;
        req[1] = 0x01;
        wr_u16be(&req[2], page);
        memcpy(&req[4], &data[off], take);
        err = te_file_request(req, 4 + take, resp, sizeof(resp), &rlen, 15000);
        if (err != ESP_OK) break;
        off += take;
        page++;
        if (prog_cb) prog_cb((uint32_t)off, (uint32_t)len, ctx);
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    /* 3. PUT EOF (empty final page) + session re-init */
    if (err == ESP_OK) {
        uint8_t eof_req[4] = { 0x02, 0x01, 0, 0 };
        wr_u16be(&eof_req[2], page);
        err = te_file_request(eof_req, sizeof(eof_req), resp, sizeof(resp), &rlen, 15000);
        vTaskDelay(pdMS_TO_TICKS(50));
        if (err == ESP_OK) usb_midi_ep133_init_session(NULL);
    }

    free(req);
    return err;
}

esp_err_t usb_midi_ep133_file_delete(uint16_t fid)
{
    uint8_t req[3] = { 0x06, (uint8_t)((fid >> 8) & 0xFF), (uint8_t)(fid & 0xFF) };
    uint8_t resp[32];
    size_t rlen = 0;
    return te_file_request(req, sizeof(req), resp, sizeof(resp), &rlen, 10000);
}

esp_err_t usb_midi_ep133_reload_project(uint8_t project_num, bool cycle)
{
    if (project_num < 1 || project_num > 9) return ESP_ERR_INVALID_ARG;
    uint16_t target_node = (uint16_t)(EP133_NODE_FIRST_PROJECT + (uint16_t)(project_num - 1U) * EP133_NODES_PER_PROJECT);
    uint16_t group_root = (uint16_t)(target_node + 100U);
    uint16_t group_a = (uint16_t)(target_node + 200U);

    esp_err_t err = usb_midi_ep133_init_session(NULL);
    if (err != ESP_OK) return err;

    char jbuf[40];
    if (cycle) {
        ep133_node_t *projs = (ep133_node_t *)heap_caps_calloc(12, sizeof(ep133_node_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!projs) projs = calloc(12, sizeof(ep133_node_t));
        size_t pcnt = 0;
        if (projs && usb_midi_ep133_list_nodes(EP133_NODE_PROJECTS, projs, 12, &pcnt, NULL) == ESP_OK) {
            for (size_t i = 0; i < pcnt; i++) {
                if (projs[i].id != target_node && projs[i].id >= EP133_NODE_FIRST_PROJECT) {
                    snprintf(jbuf, sizeof(jbuf), "{\"active\":%u}", (unsigned)projs[i].id);
                    usb_midi_ep133_set_meta(EP133_NODE_PROJECTS, jbuf);
                    vTaskDelay(pdMS_TO_TICKS(220));
                    break;
                }
            }
        }
        free(projs);
    }

    snprintf(jbuf, sizeof(jbuf), "{\"active\":%u}", (unsigned)target_node);
    err = usb_midi_ep133_set_meta(EP133_NODE_PROJECTS, jbuf);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(320));

    snprintf(jbuf, sizeof(jbuf), "{\"active\":%u}", (unsigned)group_a);
    usb_midi_ep133_set_meta(group_root, jbuf);
    vTaskDelay(pdMS_TO_TICKS(100));

    snprintf(jbuf, sizeof(jbuf), "{\"active\":%u}", (unsigned)(group_a + 1U));
    usb_midi_ep133_set_meta(group_a, jbuf);
    return ESP_OK;
}

static void ep133_switch_task(void *arg)
{
    uint8_t project_num = (uint8_t)(uintptr_t)arg;

    for (;;) {
        while (project_num >= 1 && project_num <= 9) {
            s_pending_proj_switch = 0;
            uint16_t target_node = (uint16_t)(EP133_NODE_FIRST_PROJECT + (uint16_t)(project_num - 1U) * EP133_NODES_PER_PROJECT);
            ESP_LOGI(TAG, "EP-133 bidirectional SysEx switch -> Project P0%u (node %u)", project_num, target_node);
            esp_err_t err = usb_midi_ep133_reload_project(project_num, false);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "EP-133 ACKed switch to Project P0%u!", project_num);
            } else {
                ESP_LOGW(TAG, "EP-133 SysEx switch to P0%u failed: %s", project_num, esp_err_to_name(err));
            }
            /* If user tapped another song while switching, immediately honor the latest selection! */
            uint8_t next = s_pending_proj_switch;
            if (next >= 1 && next <= 9 && next != project_num) {
                project_num = next;
            } else {
                break;
            }
        }

        usb_midi_ep133_release_session();

        /* Catch any tap that landed right in the handoff window */
        uint8_t late = s_pending_proj_switch;
        if (late >= 1 && late <= 9 && usb_midi_is_connected() && usb_midi_ep133_acquire_session()) {
            project_num = late;
            continue;
        }
        break;
    }

    vTaskDelete(NULL);
}

esp_err_t usb_midi_ep133_open_project(uint8_t project_num)
{
    if (project_num < 1 || project_num > 9) return ESP_ERR_INVALID_ARG;
    if (!usb_midi_is_connected()) return ESP_ERR_INVALID_STATE;
    if (!usb_midi_ep133_acquire_session()) {
        /* Queue latest requested project so rapid song taps never get dropped */
        s_pending_proj_switch = project_num;
        return ESP_OK;
    }

    BaseType_t ok = xTaskCreate(ep133_switch_task, "ko2_sysex", 6144,
                                (void *)(uintptr_t)project_num, 4, NULL);
    if (ok != pdTRUE) {
        usb_midi_ep133_release_session();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
