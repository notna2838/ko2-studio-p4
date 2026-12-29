# KO2 Studio P4 — Startscreen Firmware (Step 1)

Starter **ESP-IDF v6.1.1 + LVGL 9.5** firmware for the **Waveshare ESP32-P4-WIFI6-Touch-LCD-7B** (`1024×600` MIPI-DSI IPS, GT911 5-point capacitive touch, ESP32-C6 Wi-Fi 6 co-processor).

This Step 1 build gives you a clean, modular dark-studio **Startscreen App Launcher** with 6 tiles and a live **Board Setup & Touch Diagnostics** app:

| App | Status | Purpose |
| :--- | :--- | :--- |
| **VJ Clips (KO2)** | `STEP 2` (roadmap) | Pre-rendered MJPEG clips triggered by EP-133 K.O. II USB MIDI |
| **Fuzzy Techno** | `STEP 4` (roadmap) | Fuzzy logic generative techno MIDI output to K.O. II |
| **Photo Frame** | `STEP 3` (roadmap) | Hardware-decoded photo slideshow from microSD & Wi-Fi |
| **Wave Sim** | `STEP 4` (roadmap) | Audio & MIDI reactive wave visualizer |
| **Jellyfin** | `STEP 5` (roadmap) | Stream LAN music & video from your Jellyfin server |
| **Board Setup** | **LIVE** | Real chip revision, flash/PSRAM/SRAM stats, and interactive GT911 touch test pad |

---

## 1. Prerequisites

1. **ESP-IDF v6.1.1** (matches Waveshare's current `ESP32-P4-WIFI6-Touch-LCD-7B` examples & `esp_lvgl_adapter`).
   - Windows/macOS/Linux: install via the **ESP-IDF Installation Manager (EIM)** and tick **Install driver** on Windows.
   - Recommended IDE: **VS Code** with the official **Espressif IDF** extension.
2. **Board connection**: plug a USB-C data cable into the board's **`USB TO UART`** Type-C port.

---

## 2. Check Your Silicon Revision

Waveshare ships ESP32-P4 boards with either **Rev 3.x** (default) or **Rev 1.3** silicon. Do **not** flash Rev 3.x firmware onto a pre-v3 chip.

| Profile | File | When to use |
| :--- | :--- | :--- |
| `rev3_x` (default) | `config/esp32p4_rev3_x.defaults` | ESP32-P4 Rev 3.x silicon |
| `rev1_3` | `config/esp32p4_rev1_3.defaults` | ESP32-P4 Rev 1.3 / pre-v3 silicon |

The serial boot log prints `Silicon revision: vX.Y` on startup.

---

## 3. Build, Flash & Monitor

Open an **ESP-IDF v6.1.1** terminal inside `ko2-studio-p4/`:

```bash
python -m pip install --upgrade esp-bmgr-assist
idf.py bmgr -b esp32_p4_wifi6_touch_lcd_7b
idf.py set-target esp32p4
idf.py build flash monitor
```

For **Rev 1.3** silicon, start from a fresh directory (or remove `build/` and `sdkconfig`) and pass the Rev 1.3 defaults:

```bash
idf.py bmgr -b esp32_p4_wifi6_touch_lcd_7b
SDKCONFIG_DEFAULTS="sdkconfig.defaults;config/esp32p4_rev1_3.defaults" idf.py set-target esp32p4 build
idf.py -p PORT flash monitor
```

Replace `PORT` with your serial port (e.g. `COM5` on Windows, `/dev/ttyACM0` or `/dev/ttyUSB0` on Linux, `/dev/cu.usbmodem*` on macOS).

---

## 4. Flashing a Single Merged Binary (CI Build)

If you push this repo to GitHub, `.github/workflows/build.yml` builds both `rev3_x` and `rev1_3` firmware automatically inside `espressif/idf:v6.1.1` and uploads merged binaries you can flash with `esptool`:

```bash
python -m pip install esptool
esptool --chip esp32p4 -p PORT write-flash 0x0 ko2_studio_p4_rev3_x_merged.bin
```

---

## 5. Project Structure

```text
ko2-studio-p4/
├── CMakeLists.txt
├── partitions.csv                # Standalone 7B layout (table at 0x8000, 8 MB factory app)
├── sdkconfig.defaults            # ESP32-P4 Rev3.x, 32 MB QIO Flash, 200 MHz PSRAM, LVGL 9.5
├── config/
│   ├── board.cmake               # Waveshare Board Manager integration
│   ├── esp32p4_rev3_x.defaults
│   └── esp32p4_rev1_3.defaults
├── components/lcd7b/             # Waveshare 7B panel, I2C, I2S, SD helper
├── main/
│   ├── idf_component.yml         # Pinned esp_lvgl_adapter, lvgl 9.5.0, waveshare_boards 0.3.9
│   ├── lcd7b_lvgl.{h,c}          # MIPI-DSI + GT911 touch bring-up
│   ├── ui_theme.h                # Dark studio palette & layout constants
│   ├── app_manager.{h,c}         # Persistent top bar + 3x2 launcher grid + router
│   ├── main.c                    # Boot diagnostics + LVGL launcher startup
│   └── apps/
│       ├── app_registry.h
│       ├── app_board_setup.c     # LIVE: Chip/PSRAM/SRAM info + interactive touch test pad
│       ├── app_vj_clips.c        # Step 2 placeholder
│       ├── app_photo_frame.c     # Step 3 placeholder
│       ├── app_fuzzy_techno.c    # Step 4 placeholder
│       ├── app_wave_sim.c        # Step 4 placeholder
│       └── app_jellyfin.c        # Step 5 placeholder
└── .github/workflows/build.yml   # Automated CI builds for rev3_x & rev1_3
```

---

## 6. Next Steps

1. Flash this startscreen and open **Board Setup** to verify your chip revision, `32 MB` flash, PSRAM init, and GT911 touch accuracy.
2. **Step 2**: Add microSD MJPEG video playback (hardware JPEG + PPA) and EP-133 K.O. II USB Host MIDI IN trigger support inside `main/apps/app_vj_clips.c`.
