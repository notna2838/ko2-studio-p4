"""
KO2 Studio P4 // La Marzocco Synology NAS Bridge (Port 8144)

Exposes a simple local LAN JSON API backed by official `pylamarzocco` v2.x so the
Waveshare ESP32-P4 La Marzocco app can poll live status, push settings, presets,
schedules, power, steam, and backflush, and inspect live diagnostics.

Compatible with keeping the official La Marzocco smartphone app signed in:
this bridge registers its own persistent InstallationKey with La Marzocco Cloud
and communicates via Cloud REST + WebSocket (never holding your machine's BLE).
"""

from __future__ import annotations

import asyncio
import importlib.metadata
import logging
import os
import time
import uuid
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from aiohttp import ClientSession, web

logging.basicConfig(level=logging.INFO, format="%(asctime)s [%(levelname)s] %(message)s")
log = logging.getLogger("lm-bridge")

# Capture recent pylamarzocco debug/warning lines (redacted) so /api/debug shows the EXACT
# 401/403 response body from La Marzocco Cloud instead of only generic "Access forbidden."
_PYLM_LOG_RING: list[str] = []


class _RingHandler(logging.Handler):
    def emit(self, record: logging.LogRecord) -> None:
        msg = self.format(record)
        for secret in (os.environ.get("LM_PASSWORD", ""), os.environ.get("BRIDGE_TOKEN", "")):
            if secret and len(secret) >= 3:
                msg = msg.replace(secret, "***")
        if "accessToken" in msg or "refreshToken" in msg or "bleAuthToken" in msg:
            msg = msg[:160] + "... [redacted]"
        _PYLM_LOG_RING.append(msg[:400])
        if len(_PYLM_LOG_RING) > 25:
            del _PYLM_LOG_RING[:-25]


_pylm_logger = logging.getLogger("pylamarzocco")
_pylm_logger.setLevel(logging.DEBUG)
_rh = _RingHandler()
_rh.setFormatter(logging.Formatter("%(asctime)s [%(levelname)s] %(message)s"))
_pylm_logger.addHandler(_rh)

LM_EMAIL = os.environ.get("LM_EMAIL", "").strip()
LM_PASSWORD = os.environ.get("LM_PASSWORD", "").strip()
LM_SERIAL = os.environ.get("LM_SERIAL", "").strip()
BRIDGE_TOKEN = os.environ.get("BRIDGE_TOKEN", "").strip()
PORT = int(os.environ.get("PORT", "8144"))
KEY_FILE = Path(os.environ.get("KEY_FILE", "/data/installation_key.json"))

STEAM_LEVEL_TEMP_C = {1: 126.0, 2: 128.0, 3: 131.0}


def _get_pylm_version() -> str:
    try:
        return importlib.metadata.version("pylamarzocco")
    except Exception:
        return "unknown"


def _resolve_key_path() -> Path:
    try:
        KEY_FILE.parent.mkdir(parents=True, exist_ok=True)
        probe = KEY_FILE.parent / ".write_test"
        probe.write_text("ok", encoding="utf-8")
        probe.unlink(missing_ok=True)
        return KEY_FILE
    except Exception:
        fallback = Path("/tmp/lm_installation_key.json")
        log.warning("Cannot write to %s; falling back to %s", KEY_FILE, fallback)
        return fallback


class LaMarzoccoBridge:
    def __init__(self) -> None:
        self.cloud = None
        self.machine = None
        self.session: ClientSession | None = None
        self.ws_task: asyncio.Task | None = None
        self.retry_task: asyncio.Task | None = None
        self.lock = asyncio.Lock()

        self.connected = False
        self.ws_connected = False
        self.auth_halted = False
        self.last_error = "Initializing..."
        self.last_refresh = 0.0
        self.last_stats_refresh = 0.0
        self.last_ws_ts = 0.0
        self.serial_number = LM_SERIAL
        self.model_name = "LA MARZOCCO"
        self.key_path = _resolve_key_path()

        self.schedule = {
            "enabled": True,
            "wake_min": 420,
            "sleep_min": 840,
            "days_mask": 0x1F,
            "smart_standby_min": 30,
        }
        self._primary_sched_id: str | None = None

    async def start(self) -> None:
        self.session = ClientSession()
        await self.connect()
        self.retry_task = asyncio.create_task(self._background_loop())

    async def stop(self) -> None:
        if self.retry_task:
            self.retry_task.cancel()
        if self.ws_task:
            self.ws_task.cancel()
        if self.machine and getattr(self.machine, "websocket", None):
            try:
                await self.machine.websocket.disconnect()
            except Exception:
                pass
        if self.session:
            await self.session.close()

    async def _background_loop(self) -> None:
        while True:
            try:
                await asyncio.sleep(60)
                if not self.connected:
                    if self.auth_halted:
                        continue  # Do not hammer /auth/signin on 401/403 (triggers Cloud lockouts!)
                    log.info("Retrying La Marzocco Cloud connection...")
                    await self.connect()
                else:
                    await self.refresh(force=False, include_extras=True)
            except asyncio.CancelledError:
                return
            except Exception as exc:
                log.warning("Background loop error: %s", exc)

    async def connect(self) -> bool:
        if not LM_EMAIL or not LM_PASSWORD:
            self.connected = False
            self.last_error = "LM_EMAIL / LM_PASSWORD env vars are empty — configure docker-compose.yml"
            log.warning(self.last_error)
            return False

        try:
            from pylamarzocco import LaMarzoccoCloudClient, LaMarzoccoMachine
            from pylamarzocco.const import DeviceType
            from pylamarzocco.exceptions import AuthFail
            from pylamarzocco.util import InstallationKey, generate_installation_key
            try:
                from pylamarzocco.exceptions import PolicyAcceptanceRequired
            except ImportError:
                class PolicyAcceptanceRequired(Exception):  # type: ignore[no-redef]
                    pass
        except Exception as exc:
            self.connected = False
            self.last_error = f"pylamarzocco import error: {exc}"
            log.exception(self.last_error)
            return False

        async with self.lock:
            try:
                registration_required = False
                if self.key_path.exists():
                    installation_key = InstallationKey.from_json(self.key_path.read_text(encoding="utf-8"))
                    log.info("Loaded InstallationKey from %s", self.key_path)
                else:
                    installation_key = generate_installation_key(str(uuid.uuid4()).lower())
                    registration_required = True
                    log.info("Generated new InstallationKey (will register with La Marzocco Cloud)")

                self.cloud = LaMarzoccoCloudClient(
                    username=LM_EMAIL,
                    password=LM_PASSWORD,
                    installation_key=installation_key,
                    client=self.session,
                )

                if registration_required:
                    await self.cloud.async_register_client()
                    self.key_path.write_text(installation_key.to_json(), encoding="utf-8")
                    log.info("Registered & saved InstallationKey to %s", self.key_path)

                try:
                    things = await self.cloud.list_things()
                except PolicyAcceptanceRequired:
                    self.connected = False
                    self.auth_halted = True
                    self.last_error = "Open the official La Marzocco phone app once and accept the latest privacy policy (or POST /api/accept-policy)"
                    log.error(self.last_error)
                    return False
                except AuthFail as exc:
                    self.connected = False
                    self.auth_halted = True
                    detail = next((m for m in reversed(_PYLM_LOG_RING) if "forbidden" in m.lower() or "auth" in m.lower()), "")
                    self.last_error = f"Authentication failed ({exc}) — {detail[-180:] if detail else 'check LM_EMAIL/LM_PASSWORD & accept T&C in LM app'}"
                    log.error(self.last_error)
                    return False

                if not things:
                    self.connected = False
                    self.last_error = "No La Marzocco machines found on this account"
                    log.error(self.last_error)
                    return False

                machines = [t for t in things if getattr(t, "type", None) == DeviceType.MACHINE] or things
                chosen = next((t for t in machines if LM_SERIAL and t.serial_number == LM_SERIAL), machines[0])
                self.serial_number = chosen.serial_number
                self.model_name = str(getattr(chosen, "model_name", None) or getattr(chosen, "name", "LA MARZOCCO")).upper()
                log.info("Connected to La Marzocco %s (S/N %s)", self.model_name, self.serial_number)

                self.machine = LaMarzoccoMachine(chosen.serial_number, self.cloud)
                await self.machine.get_dashboard()
                await self._refresh_extras_unlocked()

                self.connected = True
                self.auth_halted = False
                self.last_error = ""
                self.last_refresh = time.monotonic()

                if self.ws_task:
                    self.ws_task.cancel()
                self.ws_task = asyncio.create_task(self._run_websocket())
                return True
            except Exception as exc:
                self.connected = False
                self.last_error = f"Cloud connect error: {type(exc).__name__}: {exc}"
                log.exception("Failed connecting to La Marzocco Cloud: %s", exc)
                return False

    async def _run_websocket(self) -> None:
        if not self.machine:
            return
        try:
            def _on_update(_cfg: Any) -> None:
                self.ws_connected = True
                self.last_ws_ts = time.time()
                self.last_refresh = time.monotonic()

            def _on_conn() -> None:
                self.ws_connected = True
                log.info("La Marzocco Cloud WebSocket connected")

            def _on_disc() -> None:
                self.ws_connected = False
                log.warning("La Marzocco Cloud WebSocket disconnected (auto-reconnect enabled)")

            await self.machine.connect_dashboard_websocket(
                update_callback=_on_update,
                connect_callback=_on_conn,
                disconnect_callback=_on_disc,
                auto_reconnect=True,
            )
        except asyncio.CancelledError:
            return
        except Exception as exc:
            self.ws_connected = False
            log.warning("Dashboard WebSocket stopped: %s", exc)

    async def _refresh_extras_unlocked(self) -> None:
        if not self.machine:
            return
        try:
            await self.machine.get_schedule()
            self._sync_schedule_from_machine()
        except Exception as exc:
            log.debug("Schedule fetch skipped/failed: %s", exc)
        try:
            await self.machine.get_coffee_and_flush_counter()
        except Exception as exc:
            log.debug("Counter fetch skipped/failed: %s", exc)
        self.last_stats_refresh = time.monotonic()

    def _sync_schedule_from_machine(self) -> None:
        if not self.machine or not getattr(self.machine, "schedule", None):
            return
        from pylamarzocco.const import WeekDay

        day_order = [
            WeekDay.MONDAY, WeekDay.TUESDAY, WeekDay.WEDNESDAY,
            WeekDay.THURSDAY, WeekDay.FRIDAY, WeekDay.SATURDAY, WeekDay.SUNDAY,
        ]
        sws = getattr(self.machine.schedule, "smart_wake_up_sleep", None)
        if sws:
            if getattr(sws, "smart_stand_by_enabled", False) and getattr(sws, "smart_stand_by_minutes", 0) > 0:
                self.schedule["smart_standby_min"] = int(sws.smart_stand_by_minutes)
            elif getattr(sws, "smart_stand_by_enabled", None) is False:
                self.schedule["smart_standby_min"] = 0

            scheds = getattr(sws, "schedules", None) or []
            if scheds:
                s0 = next((s for s in scheds if s.enabled), scheds[0])
                self._primary_sched_id = s0.identifier
                mask = 0
                for idx, wd in enumerate(day_order):
                    if wd in (s0.days or []):
                        mask |= (1 << idx)
                self.schedule.update({
                    "enabled": bool(s0.enabled),
                    "wake_min": int(s0.on_time_minutes),
                    "sleep_min": int(s0.off_time_minutes),
                    "days_mask": mask,
                })
                return

        ss = getattr(self.machine.schedule, "smart_stand_by", None)
        if ss is not None:
            self.schedule["smart_standby_min"] = int(ss.minutes) if ss.enabled else 0

    async def refresh(self, force: bool = False, include_extras: bool = False) -> None:
        if not self.machine:
            return
        now = time.monotonic()
        # Faster polling when brewing so shot end is detected promptly!
        is_brewing = False
        try:
            from pylamarzocco.const import MachineState, WidgetType
            st_obj = (getattr(self.machine.dashboard, "config", {}) or {}).get(WidgetType.CM_MACHINE_STATUS)
            is_brewing = (getattr(st_obj, "status", None) == MachineState.BREWING) or bool(getattr(st_obj, "brewing_start_time", None))
        except Exception:
            pass
        min_gap = 0.8 if is_brewing else (12.0 if self.ws_connected else 4.0)
        if not force and (now - self.last_refresh) < min_gap:
            return
        async with self.lock:
            try:
                await self.machine.get_dashboard()
                self.connected = True
                self.auth_halted = False
                self.last_error = ""
                self.last_refresh = time.monotonic()
                if include_extras or (now - self.last_stats_refresh) >= 60.0:
                    await self._refresh_extras_unlocked()
            except Exception as exc:
                self.last_error = f"Refresh error: {type(exc).__name__}: {exc}"
                log.warning(self.last_error)

    def build_status(self) -> dict[str, Any]:
        if not self.connected or not self.machine or not getattr(self.machine, "dashboard", None):
            return {
                "connected": False,
                "ws_connected": False,
                "error": self.last_error or "Not connected to La Marzocco Cloud",
                "model": self.model_name,
                "serial_number": self.serial_number,
                "power": False,
                "brewing": False,
                "water_ok": True,
                "boiler_status": "Offline",
                "coffee_temp_c": 0.0,
                "coffee_target_c": 93.5,
                "temp_is_estimated": True,
                "steam_on": False,
                "steam_temp_c": 0.0,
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

        from pylamarzocco.const import BoilerStatus, MachineState, PreExtractionMode, SteamTargetLevel, WidgetType

        d = self.machine.dashboard
        cfg = getattr(d, "config", {}) or {}

        st_obj = cfg.get(WidgetType.CM_MACHINE_STATUS)
        cb = cfg.get(WidgetType.CM_COFFEE_BOILER)
        sb_lvl = cfg.get(WidgetType.CM_STEAM_BOILER_LEVEL)
        sb_tmp = cfg.get(WidgetType.CM_STEAM_BOILER_TEMPERATURE)
        pb = cfg.get(WidgetType.CM_PRE_BREWING) or cfg.get(WidgetType.CM_PRE_EXTRACTION)
        no_water = cfg.get(WidgetType.CM_NO_WATER)

        m_state = getattr(st_obj, "status", None)
        power_on = m_state in (MachineState.POWERED_ON, MachineState.BREWING, MachineState.ECO_MODE)
        brew_start = getattr(st_obj, "brewing_start_time", None)
        brewing = (m_state == MachineState.BREWING) or bool(brew_start)

        shot_timer_s = 0.0
        if brewing and isinstance(brew_start, datetime):
            now_dt = datetime.now(tz=brew_start.tzinfo or timezone.utc)
            shot_timer_s = max(0.0, min(120.0, (now_dt - brew_start).total_seconds()))

        coffee_target = float(getattr(cb, "target_temperature", 93.5) or 93.5)
        cb_status = getattr(cb, "status", None)
        boiler_status_str = str(cb_status.value if hasattr(cb_status, "value") else (cb_status or ("Ready" if power_on else "StandBy")))

        # La Marzocco Cloud v2 API exposes target_temperature + BoilerStatus (Ready/HeatingUp/StandBy/Off)
        # rather than a live raw probe float over cloud. Map cleanly so UI is accurate!
        live_temp = getattr(cb, "current_temperature", None)
        if live_temp is not None:
            coffee_temp = float(live_temp)
            temp_estimated = False
        else:
            temp_estimated = True
            if cb_status == BoilerStatus.READY:
                coffee_temp = coffee_target
            elif cb_status == BoilerStatus.HEATING:
                coffee_temp = max(25.0, coffee_target - 5.0)
            elif cb_status == BoilerStatus.ECO_MODE:
                coffee_temp = max(25.0, coffee_target - 15.0)
            else:
                coffee_temp = 25.0

        steam_on = False
        steam_level = 2
        steam_temp = 0.0
        if sb_lvl is not None:
            steam_on = bool(getattr(sb_lvl, "enabled", False))
            tl = getattr(sb_lvl, "target_level", SteamTargetLevel.LEVEL_2)
            lvl_num_map = {
                SteamTargetLevel.LEVEL_1: 1,
                SteamTargetLevel.LEVEL_2: 2,
                SteamTargetLevel.LEVEL_3: 3,
            }
            steam_level = lvl_num_map.get(tl, 2)
            sb_st = getattr(sb_lvl, "status", None)
            steam_temp = STEAM_LEVEL_TEMP_C[steam_level] if (steam_on and power_on and sb_st != BoilerStatus.STAND_BY) else 25.0
        elif sb_tmp is not None:
            steam_on = bool(getattr(sb_tmp, "enabled", False))
            steam_temp = float(getattr(sb_tmp, "target_temperature", 126.0) or 126.0)
            steam_level = 1 if steam_temp < 128.0 else (2 if steam_temp <= 130.0 else 3)

        water_ok = True
        if no_water is not None and bool(getattr(no_water, "allarm", False)):
            water_ok = False
        if cb_status == BoilerStatus.NO_WATER:
            water_ok = False

        pb_mode = "off"
        pb_on = 0.0
        pb_off = 0.0
        if pb is not None:
            m = getattr(pb, "mode", PreExtractionMode.DISABLED)
            if m == PreExtractionMode.PREINFUSION:
                pb_mode = "preinfusion"
            elif m == PreExtractionMode.PREBREWING:
                pb_mode = "prebrew"
            else:
                pb_mode = "off"

            times = getattr(pb, "times", None)
            if times is not None:
                if hasattr(times, "pre_brewing") or hasattr(times, "pre_infusion"):
                    lst = times.pre_infusion if pb_mode == "preinfusion" else times.pre_brewing
                    if not lst:
                        lst = times.pre_brewing or times.pre_infusion
                    if lst:
                        sec = getattr(lst[0], "seconds", None)
                        if sec is not None:
                            pb_on = float(getattr(sec, "seconds_in", 0.0) or 0.0)
                            pb_off = float(getattr(sec, "seconds_out", 0.0) or 0.0)
                elif hasattr(times, "time_in") and hasattr(times, "time_out"):
                    pb_on = float(getattr(times.time_in, "seconds", 0.0) or 0.0)
                    pb_off = float(getattr(times.time_out, "seconds", 0.0) or 0.0)

        total_coffees = 0
        total_flushes = 0
        stats = getattr(self.machine, "statistics", None)
        if stats and getattr(stats, "widgets", None):
            ctr = stats.widgets.get(WidgetType.COFFEE_AND_FLUSH_COUNTER)
            if ctr is not None:
                total_coffees = int(getattr(ctr, "total_coffee", 0) or 0)
                total_flushes = int(getattr(ctr, "total_flush", 0) or 0)

        model_disp = str(getattr(d, "model_name", None) or self.model_name).upper()

        return {
            "connected": True,
            "ws_connected": self.ws_connected,
            "error": self.last_error,
            "model": model_disp,
            "serial_number": self.serial_number,
            "power": power_on,
            "brewing": brewing,
            "water_ok": water_ok,
            "boiler_status": boiler_status_str,
            "coffee_temp_c": round(coffee_temp, 1),
            "coffee_target_c": round(coffee_target, 1),
            "temp_is_estimated": temp_estimated,
            "steam_on": steam_on,
            "steam_temp_c": round(steam_temp, 1),
            "steam_level": max(1, min(3, steam_level)),
            "prebrew_mode": pb_mode,
            "prebrew_on_s": round(pb_on, 1),
            "prebrew_off_s": round(pb_off, 1),
            "smart_standby_min": self.schedule["smart_standby_min"],
            "total_coffees": total_coffees,
            "total_flushes": total_flushes,
            "shot_timer_s": round(shot_timer_s, 2),
            "schedule": self.schedule,
        }

    def build_debug(self) -> dict[str, Any]:
        raw: dict[str, Any] = {}
        if self.machine:
            try:
                raw = self.machine.to_dict()
            except Exception as exc:
                raw = {"serialize_error": str(exc)}
        return {
            "bridge_version": "2.0",
            "pylamarzocco_version": _get_pylm_version(),
            "connected": self.connected,
            "ws_connected": self.ws_connected,
            "last_error": self.last_error,
            "email_configured": bool(LM_EMAIL),
            "password_configured": bool(LM_PASSWORD),
            "serial_configured": LM_SERIAL or "(auto)",
            "active_serial": self.serial_number,
            "active_model": self.model_name,
            "key_file": str(self.key_path),
            "key_exists": self.key_path.exists(),
            "auth_halted": self.auth_halted,
            "recent_cloud_logs": list(_PYLM_LOG_RING[-12:]),
            "status": self.build_status(),
            "raw_machine": raw,
        }


bridge = LaMarzoccoBridge()


def check_auth(req: web.Request) -> bool:
    if not BRIDGE_TOKEN:
        return True
    return req.headers.get("Authorization", "") == f"Bearer {BRIDGE_TOKEN}"


def _not_connected_resp() -> web.Response:
    return web.json_response(
        {"ok": False, "error": bridge.last_error or "Bridge not connected to La Marzocco Cloud"},
        status=503,
    )


async def handle_status(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401, text="Unauthorized")
    force = req.query.get("force", "0") == "1"
    await bridge.refresh(force=force)
    return web.json_response(bridge.build_status())


async def handle_debug(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401, text="Unauthorized")
    return web.json_response(bridge.build_debug())


async def handle_reconnect(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401, text="Unauthorized")
    bridge.auth_halted = False
    ok = await bridge.connect()
    return web.json_response({"ok": ok, "error": bridge.last_error, "status": bridge.build_status()}, status=200 if ok else 503)


async def handle_reset_key(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401, text="Unauthorized")
    bridge.auth_halted = False
    try:
        bridge.key_path.unlink(missing_ok=True)
    except Exception:
        pass
    ok = await bridge.connect()
    return web.json_response({"ok": ok, "error": bridge.last_error, "status": bridge.build_status()}, status=200 if ok else 503)


async def handle_accept_policy(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401, text="Unauthorized")
    if not bridge.cloud:
        return web.json_response({"ok": False, "error": "Cloud client not initialized"}, status=503)
    try:
        await bridge.cloud.accept_privacy_policy()
        bridge.auth_halted = False
        ok = await bridge.connect()
        return web.json_response({"ok": ok, "error": bridge.last_error, "status": bridge.build_status()}, status=200 if ok else 503)
    except Exception as exc:
        return web.json_response({"ok": False, "error": str(exc)}, status=502)


async def handle_power(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    if not bridge.connected or not bridge.machine:
        return _not_connected_resp()
    data = await req.json()
    on = bool(data.get("on", True))
    try:
        ok = await bridge.machine.set_power(on)
        await bridge.refresh(force=True)
        return web.json_response({"ok": bool(ok), "power": on, "status": bridge.build_status()}, status=200 if ok else 502)
    except Exception as exc:
        log.exception("set_power failed: %s", exc)
        return web.json_response({"ok": False, "error": f"set_power: {exc}"}, status=502)


async def handle_steam(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    if not bridge.connected or not bridge.machine:
        return _not_connected_resp()
    data = await req.json()
    on = bool(data.get("on", True))
    lvl = max(1, min(3, int(data.get("level", 2))))
    try:
        from pylamarzocco.const import ModelCode, SteamTargetLevel

        steam_level_models = (ModelCode.LINEA_MICRA, ModelCode.LINEA_MINI_R)
        ok = await bridge.machine.set_steam(on)
        if on:
            mc = getattr(bridge.machine.dashboard, "model_code", None)
            if mc in steam_level_models:
                lvl_map = {1: SteamTargetLevel.LEVEL_1, 2: SteamTargetLevel.LEVEL_2, 3: SteamTargetLevel.LEVEL_3}
                await bridge.machine.set_steam_level(lvl_map[lvl])
            else:
                try:
                    await bridge.machine.set_steam_target_temperature(STEAM_LEVEL_TEMP_C[lvl])
                except Exception as sub_exc:
                    log.debug("set_steam_target_temperature skipped: %s", sub_exc)
        await bridge.refresh(force=True)
        return web.json_response({"ok": bool(ok), "status": bridge.build_status()}, status=200 if ok else 502)
    except Exception as exc:
        log.exception("set_steam failed: %s", exc)
        return web.json_response({"ok": False, "error": f"set_steam: {exc}"}, status=502)


async def handle_settings(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    if not bridge.connected or not bridge.machine:
        return _not_connected_resp()

    data = await req.json()
    errors: list[str] = []

    from pylamarzocco.const import ModelCode, PreExtractionMode, SmartStandByType, SteamTargetLevel

    steam_level_models = (ModelCode.LINEA_MICRA, ModelCode.LINEA_MINI_R)

    if "coffee_target_c" in data:
        try:
            ok = await bridge.machine.set_coffee_target_temperature(float(data["coffee_target_c"]))
            if not ok:
                errors.append("coffee_target_c rejected")
        except Exception as exc:
            errors.append(f"coffee_target_c: {exc}")

    if "steam_on" in data:
        try:
            await bridge.machine.set_steam(bool(data["steam_on"]))
        except Exception as exc:
            errors.append(f"steam_on: {exc}")

    if "steam_level" in data and data.get("steam_on", True):
        lvl = max(1, min(3, int(data["steam_level"])))
        try:
            mc = getattr(bridge.machine.dashboard, "model_code", None)
            if mc in steam_level_models:
                lvl_map = {1: SteamTargetLevel.LEVEL_1, 2: SteamTargetLevel.LEVEL_2, 3: SteamTargetLevel.LEVEL_3}
                await bridge.machine.set_steam_level(lvl_map[lvl])
            else:
                await bridge.machine.set_steam_target_temperature(STEAM_LEVEL_TEMP_C[lvl])
        except Exception as exc:
            log.debug("steam_level skipped/error: %s", exc)

    if "prebrew_mode" in data:
        pm_raw = str(data["prebrew_mode"]).lower()
        pm_map = {
            "preinfusion": PreExtractionMode.PREINFUSION,
            "prebrew": PreExtractionMode.PREBREWING,
            "off": PreExtractionMode.DISABLED,
        }
        try:
            await bridge.machine.set_pre_extraction_mode(pm_map.get(pm_raw, PreExtractionMode.DISABLED))
        except Exception as exc:
            log.debug("prebrew_mode skipped/error: %s", exc)

    if "prebrew_on_s" in data and "prebrew_off_s" in data and str(data.get("prebrew_mode", "off")).lower() != "off":
        try:
            on_s = max(0.0, float(data["prebrew_on_s"]))
            off_s = max(0.0, float(data["prebrew_off_s"]))
            await bridge.machine.set_pre_extraction_times(on_s, off_s)
        except Exception as exc:
            log.debug("prebrew_times skipped/error: %s", exc)

    if "smart_standby_min" in data:
        mins = max(0, int(data["smart_standby_min"]))
        bridge.schedule["smart_standby_min"] = mins
        try:
            await bridge.machine.set_smart_standby(mins > 0, mins if mins > 0 else 30, SmartStandByType.POWER_ON)
        except Exception as exc:
            log.debug("smart_standby skipped/error: %s", exc)

    await bridge.refresh(force=True)
    if errors:
        log.warning("Settings partial errors: %s", errors)
        return web.json_response({"ok": False, "error": "; ".join(errors), "status": bridge.build_status()}, status=502)
    return web.json_response({"ok": True, "status": bridge.build_status()})


async def handle_schedule(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    if not bridge.connected or not bridge.machine:
        return _not_connected_resp()

    data = await req.json()
    enabled = bool(data.get("enabled", True))
    wake_min = int(data.get("wake_min", 420)) % 1440
    sleep_min = int(data.get("sleep_min", 840)) % 1440
    days_mask = int(data.get("days_mask", 0x1F)) & 0x7F
    stby_min = max(0, int(data.get("smart_standby_min", 30)))

    bridge.schedule.update({
        "enabled": enabled,
        "wake_min": wake_min,
        "sleep_min": sleep_min,
        "days_mask": days_mask,
        "smart_standby_min": stby_min,
    })

    errors: list[str] = []
    try:
        from pylamarzocco.const import SmartStandByType, WeekDay
        from pylamarzocco.models import WakeUpScheduleSettings

        day_order = [
            WeekDay.MONDAY, WeekDay.TUESDAY, WeekDay.WEDNESDAY,
            WeekDay.THURSDAY, WeekDay.FRIDAY, WeekDay.SATURDAY, WeekDay.SUNDAY,
        ]
        days = [wd for idx, wd in enumerate(day_order) if days_mask & (1 << idx)]
        sched_obj = WakeUpScheduleSettings(
            identifier=bridge._primary_sched_id,
            enabled=enabled,
            on_time_minutes=wake_min,
            off_time_minutes=sleep_min,
            steam_boiler=True,
            days=days,
        )
        await bridge.machine.set_wakeup_schedule(sched_obj)
    except Exception as exc:
        errors.append(f"wakeup_schedule: {exc}")

    try:
        from pylamarzocco.const import SmartStandByType
        await bridge.machine.set_smart_standby(stby_min > 0, stby_min if stby_min > 0 else 30, SmartStandByType.POWER_ON)
    except Exception as exc:
        log.debug("smart_standby skipped/error: %s", exc)

    await bridge.refresh(force=True, include_extras=True)
    if errors:
        return web.json_response({"ok": False, "error": "; ".join(errors), "schedule": bridge.schedule}, status=502)
    return web.json_response({"ok": True, "schedule": bridge.schedule, "status": bridge.build_status()})


async def handle_backflush(req: web.Request) -> web.Response:
    if not check_auth(req):
        return web.Response(status=401)
    if not bridge.connected or not bridge.machine:
        return _not_connected_resp()
    try:
        ok = await bridge.machine.start_backflush()
        return web.json_response({"ok": bool(ok)}, status=200 if ok else 502)
    except Exception as exc:
        return web.json_response({"ok": False, "error": f"backflush: {exc}"}, status=502)


async def on_startup(app: web.Application) -> None:
    await bridge.start()


async def on_cleanup(app: web.Application) -> None:
    await bridge.stop()


def main() -> None:
    app = web.Application()
    app.on_startup.append(on_startup)
    app.on_cleanup.append(on_cleanup)
    app.router.add_get("/api/status", handle_status)
    app.router.add_get("/api/debug", handle_debug)
    app.router.add_post("/api/reconnect", handle_reconnect)
    app.router.add_post("/api/reset-key", handle_reset_key)
    app.router.add_post("/api/accept-policy", handle_accept_policy)
    app.router.add_post("/api/power", handle_power)
    app.router.add_post("/api/steam", handle_steam)
    app.router.add_post("/api/settings", handle_settings)
    app.router.add_post("/api/schedule", handle_schedule)
    app.router.add_post("/api/backflush", handle_backflush)
    log.info("La Marzocco NAS Bridge v2.0 (pylamarzocco %s) listening on 0.0.0.0:%d", _get_pylm_version(), PORT)
    web.run_app(app, host="0.0.0.0", port=PORT)


if __name__ == "__main__":
    main()
