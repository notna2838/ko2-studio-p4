# KO2 Studio P4 — La Marzocco Synology NAS Bridge (v2.0)

Lightweight Docker bridge for Synology NAS (Port `8144`) using official `pylamarzocco` v2.x so your Waveshare ESP32-P4 displays real-time La Marzocco status and pushes presets, temperatures, steam levels, schedules, and backflush over your local LAN.

## Can I keep the official La Marzocco phone app connected?
**Yes!** This bridge registers its own persistent `InstallationKey` (`/data/installation_key.json`) with La Marzocco Cloud and uses Cloud REST + WebSocket (never Bluetooth). Your phone app and the ESP32 stay synced side-by-side without kicking each other out.

## Rebuild / Deploy on Synology NAS
```bash
cd /volume1/docker/lm-nas-bridge
# Ensure .env contains:
#   LM_EMAIL=your@email.com
#   LM_PASSWORD=your_password
#   LM_SERIAL=          # optional; auto-selects your first coffee machine
docker compose up -d --build
```

## Verify & Diagnostics
- Live status: `http://<NAS-IP>:8144/api/status` (`"connected": true` when cloud auth succeeded)
- Full diagnostics dump: `http://<NAS-IP>:8144/api/debug`
- Retry cloud login without restarting: `POST http://<NAS-IP>:8144/api/reconnect`
- Container logs: `docker logs ko2-lamarzocco-bridge --tail 50`
