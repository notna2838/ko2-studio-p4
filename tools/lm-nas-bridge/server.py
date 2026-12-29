"""
KO2 Studio P4 // La Marzocco Synology NAS Bridge (Port 8144)
Exposes a simple local LAN JSON API backed by official `pylamarzocco` so the
Waveshare ESP32-P4 La Marzocco app can poll live status and push settings,
presets, schedules, power, steam, and backflush with zero cloud complexity.
"""
import asyncio
import logging
import os
import time
from typing import Any

from aiohttp import ClientSession, web

logging.basicConfig(level=logging.INFO, format="%(asctime)s [%(levelname)s] %(message)s")
log = logging.getLogger("lm-bridge")

LM_EMAIL = os.environ.get("LM_EMAIL", "").strip()
LM_PASSWORD = os.environ.get("LM_PASSWORD", "").strip()
LM_SERIAL = os.environ.get("LM_SERIAL", "").strip()
BRIDGE_TOKEN = os.environ.get("BRIDGE_TOKEN", "").strip()
PORT = int(os.environ.get("PORT", "8144"))


class LaMarzoccoBridge:
    def __init__(self) -> None:
        self.cloud = None
        self.device = None
        self.session: ClientSession | None = None
        self.last_refresh = 0.0
        self.lock = asyncio.Lock()
        self.schedule = {
            "enabled": True,
            "wake_min": 420,
            "sleep_min": 840,
            "days_mask": 0x1F,
            "smart_standby_min": 30,
        }

    async def start(self) -> None:
        self.session = ClientSession()
        if not LM_EMAIL or not LM_PASSWORD:
            log.warning("LM_EMAIL / LM_PASSWORD not set — bridge will serve fallback status until configured.")
            return
        try:
            from pylamarzocco import LaMarzoccoCloudClient, LaMarzoccoDevice
            self.cloud = LaMarzoccoCloudClient(username=LM_EMAIL, password=LM_PASSWORD, client=self.session)
            things = await self.cloud.list_things()
            if not things:
                log.error("No La Marzocco machines found on this account.")
                return
            chosen = next((t for t in things if LM_SERIAL and t.serial_number == LM_SERIAL), things[0])
            log.info("Connected to La Marzocco %s (S/N %s)", chosen.model_name, chosen.serial_number)
            self.device = LaMarzoccoDevice(chosen.serial_number, self.cloud)
            await self.refresh(force=True)
        except Exception as exc:
            log.exception("Failed connecting to La Marzocco Cloud: %s", exc)

    async def stop(self) -> None:
        if self.session:
            await self.session.close()

    async def refresh(self, force: bool = False) -> None:
        if not self.device:
            return
        now = time.monotonic()
        if not force and (now - self.last_refresh) < 2.5:
            return
        async with self.lock:
            try:
                await self.device.get_dashboard()
                self.last_refresh = time.monotonic()
            except Exception as exc:
                log.warning("Dashboard refresh error: %s", exc)

    def build_status(self) -> dict[str, Any]:
        if not self.device or not getattr(self.device, "dashboard", None):
            return {
                "connected": False,
                "model": "LINEA MICRA",
                "power": False,
                "brewing": False,
                "water_ok": True,
                "coffee_temp_c": 24.0,
                "coffee_target_c": 93.5,
                "steam_on": False,
                "steam_temp_c": 24.0,
                "steam_level": 2,
                "prebrew_mode": "off",
                "prebrew_on_s": 0.0,
                "prebrew_off_s": 0.0,
                "smart_standby_min": self.schedule["smart_standby_min"],
                "total_coffees": 0,
                "total_flushes": 0,
                "shot_timer_s": 0.0,
                "schedule": self.schedule,
            }

        d = self.device.dashboard
        cfg = getattr(d, "config", {}) or {}
        st_obj = cfg.get("CMMachineStatus")
        cb = cfg.get("CMCoffeeBoiler")
        sb = cfg.get("CMSteamBoilerLevel") or cfg.get("CMSteamBoilerTemperature")
        pb = cfg.get("CMPreBrewing")
        water = cfg.get("CMWaterTank")

        power_on = str(getattr(st_obj, "status", "")).lower() not in ("standby", "off", "poweredoff", "")
        brewing = bool(getattr(st_obj, "brewing_start_time", None))
        coffee_target = float(getattr(cb, "target_temperature", 93.5) or 93.5)
        coffee_temp = float(getattr(cb, "current_temperature", coffee_target) or coffee_target)
        steam_on = bool(getattr(sb, "enabled", True))
        steam_level = int(getattr(sb, "target_level", 2) or 2)
        steam_temp = float(getattr(sb, "current_temperature", 120.0 + steam_level * 3.0) or (120.0 + steam_level * 3.0))
        water_ok = not bool(getattr(water, "tank_empty", False)) if water else True

        pb_mode = str(getattr(pb, "mode", "off") or "off").lower()
        pb_on = float(getattr(pb, "on_time", 0.0) or 0.0)
        pb_off = float(getattr(pb, "off_time", 0.0) or 0.0)

        return {
            "connected": True,
            "model": str(getattr(self.device, "model_name", "LA MARZOCCO")).upper(),
            "power": power_on,
            "brewing": brewing,
            "water_ok": water_ok,
            "coffee_temp_c": round(coffee_temp, 1),
            "coffee_target_c": round(coffee_target, 1),
            "steam_on": steam_on,
            "steam_temp_c": round(steam_temp, 1),
            "steam_level": max(1, min(3, steam_level)),
            "prebrew_mode": pb_mode,
            "prebrew_on_s": round(pb_on, 1),
            "prebrew_off_s": round(pb_off, 1),
            "smart_standby_min": self.schedule["smart_standby_min"],
            "total_coffees": int(getattr(d, "total_coffees", 0) or 0),
            "total_flushes": int(getattr(d, "total_flushes", 0) or 0),
            "shot_timer_s": 0.0,
            "schedule": self.schedule,
        }


bridge = LaMarzoccoBridge()


def check_auth(req: web.Request) -> bool:
    if not BRIDGE_TOKEN:
        return True
    return req.headers.get("Authorization", "") == f"Bearer {BRIDGE_TOKEN}"


async def handle_status(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401, text="Unauthorized")
    await bridge.refresh()
    return web.json_response(bridge.build_status())


async def handle_power(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    data = await req.json()
    on = bool(data.get("on", True))
    if bridge.device:
        await bridge.device.set_power(on)
        await bridge.refresh(force=True)
    return web.json_response({"ok": True, "power": on})


async def handle_steam(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    data = await req.json()
    on = bool(data.get("on", True))
    lvl = int(data.get("level", 2))
    if bridge.device:
        await bridge.device.set_steam(on)
        if on and hasattr(bridge.device, "set_steam_level"):
            from pylamarzocco.const import SteamTargetLevel
            lvl_map = {1: SteamTargetLevel.LEVEL_1, 2: SteamTargetLevel.LEVEL_2, 3: SteamTargetLevel.LEVEL_3}
            await bridge.device.set_steam_level(lvl_map.get(lvl, SteamTargetLevel.LEVEL_2))
        await bridge.refresh(force=True)
    return web.json_response({"ok": True})


async def handle_settings(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    data = await req.json()
    if bridge.device:
        if "coffee_target_c" in data:
            await bridge.device.set_coffee_target_temperature(float(data["coffee_target_c"]))
        if "steam_on" in data:
            await bridge.device.set_steam(bool(data["steam_on"]))
        if "steam_level" in data and data.get("steam_on", True) and hasattr(bridge.device, "set_steam_level"):
            from pylamarzocco.const import SteamTargetLevel
            lvl_map = {1: SteamTargetLevel.LEVEL_1, 2: SteamTargetLevel.LEVEL_2, 3: SteamTargetLevel.LEVEL_3}
            await bridge.device.set_steam_level(lvl_map.get(int(data["steam_level"]), SteamTargetLevel.LEVEL_2))
        if "prebrew_on_s" in data and "prebrew_off_s" in data and hasattr(bridge.device, "set_pre_brew_time"):
            await bridge.device.set_pre_brew_time(float(data["prebrew_on_s"]), float(data["prebrew_off_s"]))
        if "smart_standby_min" in data:
            bridge.schedule["smart_standby_min"] = int(data["smart_standby_min"])
        await bridge.refresh(force=True)
    return web.json_response({"ok": True})


async def handle_schedule(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    data = await req.json()
    bridge.schedule.update({
        "enabled": bool(data.get("enabled", True)),
        "wake_min": int(data.get("wake_min", 420)),
        "sleep_min": int(data.get("sleep_min", 840)),
        "days_mask": int(data.get("days_mask", 0x1F)),
        "smart_standby_min": int(data.get("smart_standby_min", 30)),
    })
    return web.json_response({"ok": True, "schedule": bridge.schedule})


async def handle_backflush(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    if bridge.device and hasattr(bridge.device, "start_backflush"):
        await bridge.device.start_backflush()
    return web.json_response({"ok": True})


async def on_startup(app: web.Application) -> None:
    await bridge.start()


async def on_cleanup(app: web.Application) -> None:
    await bridge.stop()


def main() -> None:
    app = web.Application()
    app.on_startup.append(on_startup)
    app.on_cleanup.append(on_cleanup)
    app.router.add_get("/api/status", handle_status)
    app.router.add_post("/api/power", handle_power)
    app.router.add_post("/api/steam", handle_steam)
    app.router.add_post("/api/settings", handle_settings)
    app.router.add_post("/api/schedule", handle_schedule)
    app.router.add_post("/api/backflush", handle_backflush)
    log.info("La Marzocco NAS Bridge listening on 0.0.0.0:%d", PORT)
    web.run_app(app, host="0.0.0.0", port=PORT)


if __name__ == "__main__":
    main()
