#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MIDI_EVT_NOTE_ON = 0,
    MIDI_EVT_NOTE_OFF,
    MIDI_EVT_CC,
    MIDI_EVT_PITCH_BEND,
    MIDI_EVT_CLOCK,
    MIDI_EVT_START,
    MIDI_EVT_STOP,
    MIDI_EVT_CONTINUE,
} usb_midi_evt_type_t;

typedef struct {
    usb_midi_evt_type_t type;
    uint8_t port_idx;   /* 0 = Deck A / KO2 #1, 1 = Deck B / Sidekick */
    uint8_t channel;    /* 0..15 */
    uint8_t data1;      /* note or cc */
    uint8_t data2;      /* velocity or value */
    int16_t pitch_bend; /* -8192..8191 for pitch bend */
    uint32_t timestamp_ms;
} usb_midi_event_t;

typedef struct {
    bool connected;
    uint8_t device_count;
    uint16_t vid;
    uint16_t pid;
    char product_name[48];
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t tx_errors;
    uint8_t last_rx_ch;
    uint8_t last_note;
    uint8_t last_velocity;
    uint8_t last_cc;
    uint8_t last_cc_val;
    uint32_t last_activity_ms;
} usb_midi_status_t;

/* Teenage Engineering EP-133 OS 2.5.1 TE-FS node descriptor */
#define EP133_NODE_SOUNDS          1000U
#define EP133_NODE_PROJECTS        2000U
#define EP133_NODE_FIRST_PROJECT   3000U
#define EP133_NODES_PER_PROJECT    1000U
#define EP133_FLAG_SOUND_FILE      0x05U
#define EP133_FLAG_PROJECT_DIR     0x06U

typedef struct {
    uint16_t id;
    uint8_t flags;
    uint32_t size;
    char name[40];
} ep133_node_t;

typedef void (*usb_midi_rx_cb_t)(const usb_midi_event_t *evt, void *user_ctx);
typedef bool (*ep133_read_chunk_cb_t)(const uint8_t *chunk, size_t len, uint32_t offset, uint32_t total, void *ctx);
typedef void (*ep133_prog_cb_t)(uint32_t done, uint32_t total, void *ctx);

esp_err_t usb_midi_host_init(void);

int usb_midi_register_rx_callback(usb_midi_rx_cb_t cb, void *user_ctx);
void usb_midi_unregister_rx_callback(int slot);

void usb_midi_get_status(usb_midi_status_t *out_status);
bool usb_midi_is_connected(void);
uint8_t usb_midi_get_target_channel(void);

/* Real-time MIDI OUT (thread-safe, sends via USB-MIDI Bulk OUT) */
esp_err_t usb_midi_send_note_on(uint8_t channel, uint8_t note, uint8_t velocity);
esp_err_t usb_midi_send_note_off(uint8_t channel, uint8_t note);
esp_err_t usb_midi_send_cc(uint8_t channel, uint8_t cc, uint8_t value);
esp_err_t usb_midi_send_clock(void);
esp_err_t usb_midi_send_start(void);
esp_err_t usb_midi_send_stop(void);
esp_err_t usb_midi_send_all_notes_off(void);
esp_err_t usb_midi_send_sysex(const uint8_t *data, size_t len);

/* Inject a synthetic MIDI event (e.g. from internal sequencer or test pads) so VJ Clips reacts too */
void usb_midi_emit_internal_event(const usb_midi_event_t *evt);

/* --- Bidirectional Teenage Engineering EP-133 OS 2.5.1 SysEx FILE API --- */
bool usb_midi_ep133_is_busy(void);
bool usb_midi_ep133_acquire_session(void);
void usb_midi_ep133_release_session(void);

esp_err_t usb_midi_ep133_init_session(uint32_t *out_chunk_size);
esp_err_t usb_midi_ep133_list_nodes(uint16_t parent_node, ep133_node_t *out, size_t max_nodes, size_t *out_count, volatile bool *cancel_flag);
esp_err_t usb_midi_ep133_get_meta(uint16_t node, char *json_out, size_t json_cap);
esp_err_t usb_midi_ep133_set_meta(uint16_t node, const char *json_str);
esp_err_t usb_midi_ep133_file_read(uint16_t fid, ep133_read_chunk_cb_t cb, void *ctx, uint32_t *out_size, volatile bool *cancel_flag);
esp_err_t usb_midi_ep133_file_write(uint16_t fid, const uint8_t *data, size_t len,
                                    uint16_t parent_id, const char *name, uint8_t flags,
                                    ep133_prog_cb_t prog_cb, void *ctx, volatile bool *cancel_flag);
esp_err_t usb_midi_ep133_file_delete(uint16_t fid);
esp_err_t usb_midi_ep133_reload_project(uint8_t project_num, bool cycle);

/**
 * Teenage Engineering EP-133 K.O. II OS 2.5.1 SysEx Project Switcher (1..9).
 * Non-blocking: schedules the verified bidirectional SysEx switch on a worker task.
 */
esp_err_t usb_midi_ep133_open_project(uint8_t project_num);

#ifdef __cplusplus
}
#endif
