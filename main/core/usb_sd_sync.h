#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start the high-speed USB-Serial/JTAG (COM3) binary SD file receiver task.
 * Listens for the 8-byte magic header "KO2SDSYN" so normal console traffic is unaffected.
 */
esp_err_t usb_sd_sync_init(void);

#ifdef __cplusplus
}
#endif
