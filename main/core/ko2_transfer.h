#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool active;
    bool finished;
    bool ok;
    uint8_t pct;
    char phase[36];
    char detail[96];
} ko2_transfer_status_t;

void ko2_transfer_get_status(ko2_transfer_status_t *out);
bool ko2_transfer_is_active(void);
void ko2_transfer_cancel(void);

/**
 * Pull full EP-133 K.O. II hardware backup (all active projects P01-P09 + all sound slots)
 * over USB-MIDI SysEx and write an official OS 2.5.1 .pak ZIP to /sdcard/KO2/backups/.
 */
esp_err_t ko2_transfer_start_backup(void);

/**
 * Flash a .pak backup or single .ppak song from SD card to the connected EP-133 K.O. II.
 * - target_slot_override: 1..9 to redirect a single-.ppak song to a specific EP-133 slot (0 = keep original).
 * - wipe_unused_sounds: if true on multi-project .pak backups, deletes unused old sound slots first.
 */
esp_err_t ko2_transfer_start_flash(const char *pak_path, uint8_t target_slot_override, bool wipe_unused_sounds);

#ifdef __cplusplus
}
#endif
