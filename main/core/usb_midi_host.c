#include "usb_midi_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
#define TX_QUEUE_LEN      128
#define USB_MIDI_PKT_SIZE 4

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

static volatile uint32_t s_rx_packets = 0;
static volatile uint32_t s_tx_packets = 0;
static volatile uint8_t s_last_note = 0;
static volatile uint8_t s_last_vel = 0;
static volatile uint8_t s_last_cc = 0;
static volatile uint8_t s_last_cc_val = 0;
static volatile uint32_t s_last_act_ms = 0;
static volatile bool s_sysex_busy = false;
static uint16_t s_sysex_req_id = 0x300;
static bool s_initialized = false;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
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
    if (copy.timestamp_ms == 0) {
        copy.timestamp_ms = now_ms();
    }
    dispatch_rx_event(&copy);
}

static void parse_usb_midi_packet(uint8_t port_idx, const uint8_t pkt[4])
{
    uint8_t cin = pkt[0] & 0x0F;
    uint8_t status = pkt[1];
    uint8_t d1 = pkt[2];
    uint8_t d2 = pkt[3];

    if (cin == 0) {
        return;
    }
    s_rx_packets++;

    usb_midi_event_t evt;
    memset(&evt, 0, sizeof(evt));
    evt.port_idx = port_idx;
    evt.channel = status & 0x0F;
    evt.data1 = d1 & 0x7F;
    evt.data2 = d2 & 0x7F;
    evt.timestamp_ms = now_ms();

    switch (cin) {
    case 0x08: /* Note Off */
        evt.type = MIDI_EVT_NOTE_OFF;
        evt.data2 = 0;
        dispatch_rx_event(&evt);
        break;
    case 0x09: /* Note On (vel 0 = Note Off) */
        evt.type = (evt.data2 > 0) ? MIDI_EVT_NOTE_ON : MIDI_EVT_NOTE_OFF;
        dispatch_rx_event(&evt);
        break;
    case 0x0B: /* Control Change */
        evt.type = MIDI_EVT_CC;
        dispatch_rx_event(&evt);
        break;
    case 0x0E: /* Pitch Bend */
        evt.type = MIDI_EVT_PITCH_BEND;
        evt.pitch_bend = (int16_t)(((int)(d2 & 0x7F) << 7) | (d1 & 0x7F)) - 8192;
        dispatch_rx_event(&evt);
        break;
    case 0x0F: /* Single-byte realtime */
        if (status == 0xF8) {
            evt.type = MIDI_EVT_CLOCK;
            dispatch_rx_event(&evt);
        } else if (status == 0xFA) {
            evt.type = MIDI_EVT_START;
            dispatch_rx_event(&evt);
        } else if (status == 0xFB) {
            evt.type = MIDI_EVT_CONTINUE;
            dispatch_rx_event(&evt);
        } else if (status == 0xFC) {
            evt.type = MIDI_EVT_STOP;
            dispatch_rx_event(&evt);
        }
        break;
    default:
        /* SysEx replies (0x04..0x07) & others: counted in s_rx_packets */
        s_last_act_ms = evt.timestamp_ms;
        break;
    }
}

static void in_xfer_cb(usb_transfer_t *xfer)
{
    midi_dev_t *dev = (midi_dev_t *)xfer->context;
    if (dev == NULL || !dev->in_use) {
        return;
    }

    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        uint8_t port_idx = (uint8_t)(dev - s_devs);
        int len = xfer->actual_num_bytes;
        for (int off = 0; off + 4 <= len; off += 4) {
            parse_usb_midi_packet(port_idx, &xfer->data_buffer[off]);
        }
    }

    /* Resubmit IN transfer while device stays attached */
    if (dev->in_use && xfer->status != USB_TRANSFER_STATUS_NO_DEVICE &&
        xfer->status != USB_TRANSFER_STATUS_CANCELED) {
        usb_host_transfer_submit(xfer);
    }
}

static void out_xfer_cb(usb_transfer_t *xfer)
{
    midi_dev_t *dev = (midi_dev_t *)xfer->context;
    if (dev != NULL) {
        dev->out_busy = false;
    }
}

static void read_product_string(usb_device_handle_t dev_hdl, const usb_device_desc_t *dev_desc, char *out, size_t out_len)
{
    snprintf(out, out_len, "USB MIDI (%04X:%04X)", dev_desc->idVendor, dev_desc->idProduct);

    if (dev_desc->idVendor == 0x2367) {
        if (dev_desc->idProduct == 0x0011 || dev_desc->idProduct == 0x0012 || dev_desc->idProduct == 0x0033) {
            snprintf(out, out_len, "EP-133 K.O. II");
        } else {
            snprintf(out, out_len, "Teenage Eng. (%04X)", dev_desc->idProduct);
        }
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
                                uint8_t *out_intf,
                                uint8_t *out_alt,
                                uint8_t *out_ep_in,
                                uint16_t *out_in_mps,
                                uint8_t *out_ep_out,
                                uint16_t *out_out_mps)
{
    int offset = 0;
    const usb_standard_desc_t *desc = (const usb_standard_desc_t *)cfg_desc;
    bool in_midi_intf = false;
    uint8_t cur_intf = 0;
    uint8_t cur_alt = 0;
    uint8_t ep_in = 0, ep_out = 0;
    uint16_t in_mps = 64, out_mps = 64;

    while (desc != NULL) {
        if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t *intf = (const usb_intf_desc_t *)desc;
            /* If we already found endpoints on a previous MIDI interface, stop */
            if (in_midi_intf && (ep_in != 0 || ep_out != 0)) {
                break;
            }
            /* USB Audio Class (0x01), MIDI Streaming SubClass (0x03) */
            if (intf->bInterfaceClass == 0x01 && intf->bInterfaceSubClass == 0x03) {
                in_midi_intf = true;
                cur_intf = intf->bInterfaceNumber;
                cur_alt = intf->bAlternateSetting;
                ep_in = 0;
                ep_out = 0;
            } else {
                in_midi_intf = false;
            }
        } else if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && in_midi_intf) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)desc;
            uint8_t xfer_type = ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK;
            if (xfer_type == USB_BM_ATTRIBUTES_XFER_BULK || xfer_type == USB_BM_ATTRIBUTES_XFER_INT) {
                if (ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
                    if (ep_in == 0) {
                        ep_in = ep->bEndpointAddress;
                        in_mps = ep->wMaxPacketSize;
                    }
                } else {
                    if (ep_out == 0) {
                        ep_out = ep->bEndpointAddress;
                        out_mps = ep->wMaxPacketSize;
                    }
                }
            }
        }
        desc = usb_parse_next_descriptor(desc, cfg_desc->wTotalLength, &offset);
    }

    if (ep_in == 0 && ep_out == 0) {
        return false;
    }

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
    if (usb_host_device_open(s_client_hdl, dev_addr, &dev_hdl) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open USB dev addr %u", dev_addr);
        return;
    }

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
        ESP_LOGI(TAG, "USB dev %04X:%04X has no MIDI Streaming interface (skipping)",
                 dev_desc->idVendor, dev_desc->idProduct);
        usb_host_device_close(s_client_hdl, dev_hdl);
        return;
    }

    if (usb_host_interface_claim(s_client_hdl, dev_hdl, intf, alt) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to claim MIDI interface %u", intf);
        usb_host_device_close(s_client_hdl, dev_hdl);
        return;
    }

    xSemaphoreTake(s_dev_mux, portMAX_DELAY);
    midi_dev_t *slot = NULL;
    for (int i = 0; i < MAX_MIDI_DEVS; i++) {
        if (!s_devs[i].in_use) {
            slot = &s_devs[i];
            break;
        }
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

            if (slot->ep_in != 0) {
                usb_host_endpoint_halt(dev_hdl, slot->ep_in);
                usb_host_endpoint_flush(dev_hdl, slot->ep_in);
            }
            if (slot->ep_out != 0) {
                usb_host_endpoint_halt(dev_hdl, slot->ep_out);
                usb_host_endpoint_flush(dev_hdl, slot->ep_out);
            }
            if (slot->in_xfer) {
                usb_host_transfer_free(slot->in_xfer);
                slot->in_xfer = NULL;
            }
            if (slot->out_xfer) {
                usb_host_transfer_free(slot->out_xfer);
                slot->out_xfer = NULL;
            }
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
    if (event_msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        attach_device(event_msg->new_dev.address);
    } else if (event_msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        detach_device(event_msg->dev_gone.dev_hdl);
    }
}

static void usb_lib_task(void *arg)
{
    (void)arg;
    while (1) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
    }
}

static void usb_client_task(void *arg)
{
    (void)arg;
    while (1) {
        usb_host_client_handle_events(s_client_hdl, pdMS_TO_TICKS(50));
    }
}

static void usb_tx_task(void *arg)
{
    (void)arg;
    tx_pkt_t first;
    uint8_t batch[64];

    while (1) {
        if (xQueueReceive(s_tx_queue, &first, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        size_t batch_len = 0;
        memcpy(&batch[batch_len], first.pkt, USB_MIDI_PKT_SIZE);
        batch_len += USB_MIDI_PKT_SIZE;

        /* Coalesce queued packets up to 64 bytes (standard Full-Speed Bulk MPS) */
        tx_pkt_t next;
        while (batch_len + USB_MIDI_PKT_SIZE <= sizeof(batch) &&
               xQueueReceive(s_tx_queue, &next, 0) == pdTRUE) {
            memcpy(&batch[batch_len], next.pkt, USB_MIDI_PKT_SIZE);
            batch_len += USB_MIDI_PKT_SIZE;
        }

        if (xSemaphoreTake(s_dev_mux, pdMS_TO_TICKS(20)) == pdTRUE) {
            for (int i = 0; i < MAX_MIDI_DEVS; i++) {
                midi_dev_t *dev = &s_devs[i];
                if (!dev->in_use || dev->out_xfer == NULL) {
                    continue;
                }
                int wait_ms = 0;
                while (dev->out_busy && wait_ms < 25) {
                    vTaskDelay(pdMS_TO_TICKS(1));
                    wait_ms++;
                }
                if (dev->out_busy || !dev->in_use) {
                    continue;
                }
                size_t send_len = (batch_len <= dev->ep_out_mps) ? batch_len : dev->ep_out_mps;
                memcpy(dev->out_xfer->data_buffer, batch, send_len);
                dev->out_xfer->num_bytes = (int)send_len;
                dev->out_busy = true;
                if (usb_host_transfer_submit(dev->out_xfer) == ESP_OK) {
                    s_tx_packets += (uint32_t)(send_len / 4);
                    s_last_act_ms = now_ms();
                } else {
                    dev->out_busy = false;
                }
            }
            xSemaphoreGive(s_dev_mux);
        }
    }
}

esp_err_t usb_midi_host_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    s_dev_mux = xSemaphoreCreateMutex();
    s_cb_mux = xSemaphoreCreateMutex();
    s_tx_queue = xQueueCreate(TX_QUEUE_LEN, sizeof(tx_pkt_t));
    if (!s_dev_mux || !s_cb_mux || !s_tx_queue) {
        return ESP_ERR_NO_MEM;
    }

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
    ESP_LOGI(TAG, "USB Host MIDI ready (plug EP-133 K.O. II into USB-A Host port)");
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
    out->last_note = s_last_note;
    out->last_velocity = s_last_vel;
    out->last_cc = s_last_cc;
    out->last_cc_val = s_last_cc_val;
    out->last_activity_ms = s_last_act_ms;
}

bool usb_midi_is_connected(void)
{
    usb_midi_status_t st;
    usb_midi_get_status(&st);
    return st.connected;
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

esp_err_t usb_midi_send_clock(void)
{
    return enqueue_pkt(0x0F, 0xF8, 0, 0);
}

esp_err_t usb_midi_send_start(void)
{
    return enqueue_pkt(0x0F, 0xFA, 0, 0);
}

esp_err_t usb_midi_send_stop(void)
{
    return enqueue_pkt(0x0F, 0xFC, 0, 0);
}

esp_err_t usb_midi_send_all_notes_off(void)
{
    for (uint8_t ch = 0; ch < 16; ch++) {
        usb_midi_send_cc(ch, 123, 0);
    }
    return usb_midi_send_stop();
}

esp_err_t usb_midi_send_sysex(const uint8_t *data, size_t len)
{
    if (!s_initialized || !s_tx_queue || !data || len < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t i = 0;
    while (i < len) {
        size_t rem = len - i;
        tx_pkt_t p = { .pkt = { 0, 0, 0, 0 } };
        if (rem > 3) {
            p.pkt[0] = 0x04; /* SysEx start or continue (3 bytes) */
            p.pkt[1] = data[i];
            p.pkt[2] = data[i + 1];
            p.pkt[3] = data[i + 2];
            i += 3;
        } else if (rem == 3) {
            p.pkt[0] = 0x07; /* SysEx ends with 3 bytes */
            p.pkt[1] = data[i];
            p.pkt[2] = data[i + 1];
            p.pkt[3] = data[i + 2];
            i += 3;
        } else if (rem == 2) {
            p.pkt[0] = 0x06; /* SysEx ends with 2 bytes */
            p.pkt[1] = data[i];
            p.pkt[2] = data[i + 1];
            i += 2;
        } else {
            p.pkt[0] = 0x05; /* SysEx ends with 1 byte */
            p.pkt[1] = data[i];
            i += 1;
        }
        if (xQueueSend(s_tx_queue, &p, pdMS_TO_TICKS(50)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

/* --- Teenage Engineering EP-133 OS 2.5.1 SysEx FILE Protocol Project Switch --- */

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

static void te_send_file_cmd(const uint8_t *payload, size_t payload_len)
{
    uint8_t frame[192];
    uint16_t req_id = s_sysex_req_id++ & 0x0FFF;
    size_t pos = 0;
    frame[pos++] = 0xF0;
    frame[pos++] = 0x00; /* TE MFR */
    frame[pos++] = 0x20;
    frame[pos++] = 0x76;
    frame[pos++] = 0x33; /* EP-133 product */
    frame[pos++] = 0x40; /* Protocol marker */
    frame[pos++] = (uint8_t)(0x40 | 0x20 | ((req_id >> 7) & 0x1F));
    frame[pos++] = (uint8_t)(req_id & 0x7F);
    frame[pos++] = 0x05; /* CMD_FILE */
    pos += te_pack7(payload, payload_len, &frame[pos], sizeof(frame) - pos - 1);
    frame[pos++] = 0xF7;
    usb_midi_send_sysex(frame, pos);
}

static void te_send_set_meta_active(uint16_t node_id, uint16_t active_val)
{
    uint8_t payload[64];
    char json[32];
    int jlen = snprintf(json, sizeof(json), "{\"active\":%u}", (unsigned)active_val);
    size_t p = 0;
    payload[p++] = 0x07; /* META */
    payload[p++] = 0x01; /* SET */
    payload[p++] = (uint8_t)((node_id >> 8) & 0xFF);
    payload[p++] = (uint8_t)(node_id & 0xFF);
    memcpy(&payload[p], json, (size_t)jlen);
    p += (size_t)jlen;
    payload[p++] = 0x00;
    te_send_file_cmd(payload, p);
}

static void ep133_switch_task(void *arg)
{
    uint8_t project_num = (uint8_t)(uintptr_t)arg;
    uint16_t target_node = (uint16_t)(3000U + (uint16_t)(project_num - 1U) * 1000U);
    uint16_t group_root = (uint16_t)(target_node + 100U);
    uint16_t group_a = (uint16_t)(target_node + 200U);

    ESP_LOGI(TAG, "EP-133 SysEx switching to Project P0%u (node %u)", project_num, target_node);

    /* 1. FILE INIT */
    const uint8_t init_cmd[6] = { 0x01, 0x01, 0x00, 0x40, 0x00, 0x00 };
    te_send_file_cmd(init_cmd, sizeof(init_cmd));
    vTaskDelay(pdMS_TO_TICKS(180));

    /* 2. SET ACTIVE PROJECT on PROJECTS_NODE (2000) */
    te_send_set_meta_active(2000, target_node);
    vTaskDelay(pdMS_TO_TICKS(350));

    /* 3. Activate Group A & Pattern 1 */
    te_send_set_meta_active(group_root, group_a);
    vTaskDelay(pdMS_TO_TICKS(120));
    te_send_set_meta_active(group_a, (uint16_t)(group_a + 1U));

    s_sysex_busy = false;
    vTaskDelete(NULL);
}

esp_err_t usb_midi_ep133_open_project(uint8_t project_num)
{
    if (project_num < 1 || project_num > 9) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!usb_midi_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_sysex_busy) {
        return ESP_ERR_INVALID_STATE;
    }
    s_sysex_busy = true;
    BaseType_t ok = xTaskCreate(ep133_switch_task, "ko2_sysex", 3072,
                                (void *)(uintptr_t)project_num, 4, NULL);
    if (ok != pdTRUE) {
        s_sysex_busy = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
