#include <inttypes.h>
#include <stdio.h>

#include "esp_chip_info.h"
#include "esp_err.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "lcd7b_lvgl.h"
#include "app_manager.h"
#include "core/sd_storage.h"
#include "core/usb_midi_host.h"
#include "core/ko2_sequencer.h"
#include "core/wifi_manager.h"
#include "core/usb_sd_sync.h"

static const char *TAG = "ko2_studio_p4";

static void print_boot_diagnostics(void)
{
    esp_chip_info_t chip_info;
    uint32_t flash_size = 0;

    esp_chip_info(&chip_info);

    printf("\n");
    printf("============================================\n");
    printf(" KO2 Studio P4 // LIVE MIDI + VJ + WI-FI 6\n");
    printf(" Waveshare ESP32-P4-WIFI6-Touch-LCD-7B\n");
    printf("============================================\n");
    printf("IDF target: %s\n", CONFIG_IDF_TARGET);
    printf("CPU cores: %d\n", chip_info.cores);
    printf("Silicon revision: v%d.%d\n", chip_info.revision / 100, chip_info.revision % 100);

    if (esp_flash_get_size(NULL, &flash_size) == ESP_OK) {
        printf("Flash size: %" PRIu32 " MB\n", flash_size / (1024U * 1024U));
    }

    if (esp_psram_is_initialized()) {
        printf("PSRAM: initialized (free: %u bytes)\n",
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    } else {
        printf("PSRAM: NOT initialized\n");
    }

    printf("Internal heap free: %u bytes\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    printf("============================================\n\n");
}

void app_main(void)
{
    print_boot_diagnostics();

    /* 1. Mount microSD card (/sdcard/ko2/packs & /sdcard/ko2/vj) */
    sd_storage_init();

    /* 2. Start USB Host MIDI driver on USB-A port (EP-133 K.O. II) */
    if (usb_midi_host_init() != ESP_OK) {
        ESP_LOGW(TAG, "USB Host MIDI init failed — continuing without USB MIDI");
    }

    /* 3. Initialize 96 PPQN Live Sequencer & load SD .ppak/.pak setlist */
    ko2_seq_init();

    /* 4. Bring up MIPI-DSI 1024x600 display, GT911 touch & LVGL launcher */
    lv_display_t *display = lcd7b_start_lvgl(
        ESP_LV_ADAPTER_ROTATE_0,
        ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL,
        3);
    ESP_ERROR_CHECK(display != NULL ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(lcd7b_backlight_on());

    ESP_ERROR_CHECK(esp_lv_adapter_lock(-1));
    app_manager_init();
    esp_lv_adapter_unlock();

    /* 5. Bring up ESP32-C6 Wi-Fi 6 + LAN Web Uploader asynchronously */
    wifi_manager_init();

    /* 6. Start USB-Serial/JTAG (COM3) high-speed SD file transfer receiver */
    usb_sd_sync_init();

    ESP_LOGI(TAG, "KO2 Studio P4 ready (%dx%d)", LCD7B_WIDTH, LCD7B_HEIGHT);
}
