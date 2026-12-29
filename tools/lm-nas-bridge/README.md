# La Marzocco Synology NAS Bridge (Port 8144)

Tiny Docker container that connects to your La Marzocco espresso machine via official `pylamarzocco` and serves a clean local LAN JSON API for the **KO2 Studio P4** touchscreen app.

## Quick Setup on Synology NAS (Container Manager / SSH)
1. Copy this `lm-nas-bridge/` folder onto your Synology NAS (e.g. `/volume1/docker/lm-nas-bridge`).
2. Create a `.env` file next to `docker-compose.yml`:
   ```env
   LM_EMAIL=your@email.com
   LM_PASSWORD=your_lamarzocco_password
   # Optional if you have multiple machines:
   # LM_SERIAL=LM012345
   ```
3. Run:
   ```bash
   docker compose up -d --build
   ```
4. On your ESP32-P4, open **La Marzocco -> SETUP** (or visit `http://<ESP-IP>/` from your PC) and set:
   - Mode: `SYNOLOGY NAS BRIDGE`
   - URL: `http://192.168.178.193:8144`

## Already using Home Assistant?
You don't even need this container! Just switch Mode to **HOME ASSISTANT** (`http://<HA-IP>:8123`), paste your Long-Lived Access Token, and set your entity prefix (e.g. `linea_micra` or `linea_mini`).
