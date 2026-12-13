"""In-process Home Assistant Bluetooth sync coordinator for Note4 E-Ink.

Coexists cleanly with other Home Assistant BLE integrations (xiaomi_ble,
bthome, etc.) by:
  - Never starting a separate BleakScanner (uses passive habluetooth callback).
  - Always connecting through bleak_retry_connector + HA's BLEDevice lookup so
    habluetooth arbitrates adapter connection slots.
  - Using single-flight locking, post-sync cooldown, and exponential backoff on
    failures or un-enrolled peer rejection so the adapter is never saturated.
"""

from __future__ import annotations

import asyncio
from datetime import datetime, timezone
import hashlib
import logging
import secrets
import time
from typing import Any, Awaitable, Callable
import zlib

from .card_renderer import (
    RoomReading,
    render_climate_card_1bpp,
    render_image_file_1bpp,
)
from .const import (
    CONNECT_TIMEOUT_S,
    DEFAULT_ALERT_TTL_MINUTES,
    DEFAULT_ALERT_TTL_S,
    DEFAULT_CLOCK_SYNC_INTERVAL_S,
    DEFAULT_WEATHER_TTL_S,
    DOMAIN,
    GATT_FRAME_TIMEOUT_S,
    INITIAL_BACKOFF_S,
    MAX_BACKOFF_S,
    MIN_SYNC_COOLDOWN_S,
    STORAGE_VERSION,
)
from .protocol import (
    ALERT_MAX_BODY_BYTES,
    ALERT_MAX_TITLE_BYTES,
    ALERT_SEVERITY_ADVISORY,
    ALERT_SEVERITY_NONE,
    ALERT_SEVERITY_STORM,
    ALERT_SYNC_KEY,
    COMMAND_AUDIO_MUTE_MESSAGE_TYPE,
    COMMAND_PLAY_CHIME_MESSAGE_TYPE,
    HELLO_ACK_STATUS_OK,
    CARD_BITMAP_BYTES,
    MAX_AUDIO_STREAM_BYTES,
    MAX_CARD_STREAM_BYTES,
    N4HAB_BEACON_SERVICE_UUID,
    N4HAB_BEACON_SHORT_UUID,
    NOTE_TO_PHONE_UUID,
    PHONE_TO_NOTE_UUID,
    STATUS_PILL_SYNC_KEY,
    TODO_SYNC_KEY,
    VALID_WMO_CODES,
    WEATHER_MAX_TTL_SECONDS,
    WEATHER_SYNC_KEY,
    AlertSnapshot,
    ClockSample,
    FragmentReassembler,
    Frame,
    HelloAckTelemetry,
    N4HabBeacon,
    ProtocolError,
    StatusPillSnapshot,
    SyncCursor,
    SyncReply,
    TodoItem,
    TodoSnapshot,
    WeatherSnapshot,
    build_audio_mute_frame,
    build_audio_stream_begin_frame,
    build_audio_stream_chunk_frame,
    build_audio_stream_end_frame,
    build_card_stream_begin_frame,
    build_card_stream_chunk_frame,
    build_card_stream_end_frame,
    build_durable_state_put_frame,
    build_hello_frame,
    build_play_chime_frame,
    compute_hub_hmac,
    decode_alert_snapshot,
    decode_frame,
    decode_weather_snapshot,
    encode_alert_snapshot,
    encode_fragments,
    encode_ima_adpcm_8k,
    encode_packbits_rle,
    encode_status_pill_snapshot,
    encode_todo_snapshot,
    encode_weather_snapshot,
    ha_condition_to_wmo,
    parse_audio_stream_ack,
    parse_card_stream_ack,
    parse_command_status_reply,
    parse_durable_ack,
    parse_hello_ack,
    parse_hub_psk,
    parse_n4hab_beacon,
    sanitize_utf8_multiline,
    sanitize_utf8_text,
)

_LOGGER = logging.getLogger(__name__)


def normalize_mac(mac: str) -> str:
    return mac.strip().upper()


async def acquire_client_mtu(client: Any) -> int:
    """Acquire negotiated BlueZ ATT MTU cleanly without triggering bleak UserWarning."""
    backend = getattr(client, "_backend", None)
    if backend is not None and getattr(backend, "_mtu_size", None) is None:
        acquire_fn = getattr(backend, "_acquire_mtu", None)
        if callable(acquire_fn):
            try:
                await acquire_fn()
            except Exception as exc:  # pragma: no cover - hardware-dependent fallback
                _LOGGER.debug("BLE _acquire_mtu fallback to default MTU: %s", exc)
    try:
        mtu = int(getattr(client, "mtu_size", 23) or 23)
    except Exception:
        mtu = 23
    return max(23, mtu)


def extract_n4hab_beacon(service_info: Any) -> N4HabBeacon | None:
    """Extract and parse a 10-byte N4-HAB v1 0xFC4E beacon from BLE service_info."""
    service_data = getattr(service_info, "service_data", None)
    if not isinstance(service_data, dict):
        adv = getattr(service_info, "advertisement", None)
        service_data = getattr(adv, "service_data", None)
    if not isinstance(service_data, dict):
        return None
    for uuid_key, raw in service_data.items():
        key_lower = str(uuid_key).strip().lower()
        if key_lower in (N4HAB_BEACON_SERVICE_UUID, N4HAB_BEACON_SHORT_UUID):
            if isinstance(raw, (bytes, bytearray, memoryview)):
                return parse_n4hab_beacon(bytes(raw))
    return None


def parse_priority(raw: Any) -> int:
    if isinstance(raw, bool):
        return 0
    if isinstance(raw, int):
        return max(0, min(3, raw))
    if isinstance(raw, str):
        mapping = {
            "none": 0,
            "normal": 0,
            "low": 1,
            "medium": 2,
            "high": 3,
            "urgent": 3,
        }
        lowered = raw.strip().lower()
        if lowered in mapping:
            return mapping[lowered]
        if lowered.isdigit():
            return max(0, min(3, int(lowered)))
    return 0


def parse_ha_todo_items(raw_response: Any, entity_id: str) -> list[TodoItem]:
    """Parse Home Assistant `todo.get_items` service response into TodoItems."""
    if not isinstance(raw_response, dict):
        return []
    block: Any = raw_response.get(entity_id)
    if block is None and "items" in raw_response:
        block = raw_response
    elif block is None and len(raw_response) == 1:
        block = next(iter(raw_response.values()))
    if not isinstance(block, dict):
        return []
    raw_items = block.get("items", [])
    if not isinstance(raw_items, list):
        return []

    items: list[TodoItem] = []
    for entry in raw_items:
        if not isinstance(entry, dict):
            continue
        summary = entry.get("summary") or entry.get("name") or entry.get("title") or ""
        if not isinstance(summary, str):
            continue
        if not sanitize_utf8_text(summary, 36):
            continue
        status = str(entry.get("status", "needs_action")).strip().lower()
        completed = status in ("completed", "done", "true")
        priority = parse_priority(entry.get("priority", 0))
        items.append(TodoItem(text=summary, completed=completed, priority=priority))
    return items


def merge_todo_lists(item_lists: list[list[TodoItem]]) -> list[TodoItem]:
    """Merge multiple To-Do lists with incomplete items first, preserving relative order."""
    merged: list[TodoItem] = []
    for lst in item_lists:
        merged.extend(lst)
    merged.sort(key=lambda item: item.completed)
    return merged


def todo_content_hash(items: list[TodoItem]) -> str:
    parts = [
        f"{int(item.completed)}:{max(0, min(3, int(item.priority)))}:"
        f"{sanitize_utf8_text(item.text, 36).decode('utf-8')}"
        for item in items
    ]
    return hashlib.sha256("\n".join(parts).encode("utf-8")).hexdigest()


def parse_ha_weather_state(
    state_str: str,
    attributes: dict[str, Any],
    *,
    place_override: str | None = None,
    ttl_seconds: int = DEFAULT_WEATHER_TTL_S,
    now: int | None = None,
) -> WeatherSnapshot | None:
    """Convert a Home Assistant weather entity state+attributes to WeatherSnapshot."""
    if not state_str or state_str.lower() in ("unknown", "unavailable"):
        return None
    temp = attributes.get("temperature")
    if temp is None:
        temp = attributes.get("native_temperature")
    if temp is None:
        return None
    try:
        temp_c = float(temp)
    except (TypeError, ValueError):
        return None
    unit = str(
        attributes.get("temperature_unit")
        or attributes.get("native_temperature_unit")
        or "°C"
    ).strip()
    if "F" in unit.upper():
        temp_c = (temp_c - 32.0) * (5.0 / 9.0)
    deci_c = max(-1000, min(1000, int(round(temp_c * 10.0))))
    code = ha_condition_to_wmo(state_str)
    place = (place_override or str(attributes.get("friendly_name") or "Home")).strip()
    if not sanitize_utf8_text(place, 48):
        place = "Home"

    ts = int(now if now is not None else time.time())
    ttl = max(60, min(WEATHER_MAX_TTL_SECONDS, int(ttl_seconds)))
    return WeatherSnapshot(
        place=place,
        deci_celsius=deci_c,
        code=code,
        observed_at=ts,
        expires_at=ts + ttl,
    )


def weather_content_hash(weather: WeatherSnapshot) -> str:
    place_clean = sanitize_utf8_text(weather.place, 48).decode("utf-8")
    raw = f"{place_clean}|{weather.deci_celsius}|{weather.code}"
    return hashlib.sha256(raw.encode("utf-8")).hexdigest()


_STORM_THUNDER_WMO_CODES: frozenset[int] = frozenset({95, 96, 99})
_STORM_HEAVY_RAIN_WMO_CODES: frozenset[int] = frozenset({57, 65, 67, 82})
_STORM_WMO_CODES: frozenset[int] = _STORM_THUNDER_WMO_CODES | _STORM_HEAVY_RAIN_WMO_CODES

_ADVISORY_SNOW_WMO_CODES: frozenset[int] = frozenset({71, 73, 75, 77, 85, 86})
_ADVISORY_RAIN_WMO_CODES: frozenset[int] = frozenset({51, 53, 55, 56, 61, 63, 66, 80, 81})
_ADVISORY_PRECIP_WMO_CODES: frozenset[int] = _ADVISORY_RAIN_WMO_CODES | _ADVISORY_SNOW_WMO_CODES

_WARNING_ATTR_KEYS: tuple[str, ...] = ("warning", "alert", "alarm")
_EMPTY_WARNING_VALUES: frozenset[str] = frozenset({"", "none", "null", "n/a", "false", "无"})
_TEMP_DROP_ALERT_THRESHOLD_DECI_C = 50  # >= 5.0°C drop


def _extract_raw_warning(raw_attributes: dict[str, Any] | None) -> str | None:
    """Extract a non-empty weather warning/alert/alarm string from HA attributes."""
    if not isinstance(raw_attributes, dict):
        return None
    for key in _WARNING_ATTR_KEYS:
        val = raw_attributes.get(key)
        if val is None or isinstance(val, bool):
            continue
        text = ""
        if isinstance(val, str):
            text = val.strip()
        elif isinstance(val, list) and val:
            first = val[0]
            if isinstance(first, str):
                text = first.strip()
            elif isinstance(first, dict):
                parts = [
                    str(first.get(k) or "").strip()
                    for k in ("title", "headline", "type", "text", "description", "message")
                ]
                parts = [p for p in parts if p]
                if parts:
                    text = "\n".join(parts[:2])
        elif isinstance(val, dict):
            parts = [
                str(val.get(k) or "").strip()
                for k in ("title", "headline", "type", "text", "description", "message")
            ]
            parts = [p for p in parts if p]
            if parts:
                text = "\n".join(parts[:2])
        if not text or text.lower() in _EMPTY_WARNING_VALUES:
            continue
        cleaned = sanitize_utf8_multiline(text, ALERT_MAX_BODY_BYTES).decode("utf-8")
        if cleaned:
            return cleaned
    return None


def _format_alert_title(prefix: str, place: str, temp_str: str) -> str:
    clean_place = sanitize_utf8_text(place, 24).decode("utf-8") or "Home"
    full = f"{prefix} · {clean_place} {temp_str}"
    if len(sanitize_utf8_text(full, ALERT_MAX_TITLE_BYTES)) == len(full.encode("utf-8")):
        return full
    overhead = len(f"{prefix} ·  {temp_str}".encode("utf-8"))
    budget = ALERT_MAX_TITLE_BYTES - overhead
    if budget > 0:
        short_place = sanitize_utf8_text(clean_place, budget).decode("utf-8")
        if short_place:
            return f"{prefix} · {short_place} {temp_str}"
    return sanitize_utf8_text(f"{prefix} {temp_str}", ALERT_MAX_TITLE_BYTES).decode("utf-8")


def synthesize_weather_alert(
    weather: WeatherSnapshot,
    previous_deci_c: int | None,
    raw_attributes: dict[str, Any],
    *,
    now: int,
) -> AlertSnapshot:
    """Synthesize a 0x0104 AlertSnapshot from live HA weather state and temp shift."""
    ts = int(now)
    code = weather.code if weather.code in VALID_WMO_CODES else 0
    temp_str = f"{round(weather.deci_celsius / 10.0)}°C"
    expires_at = ts + DEFAULT_ALERT_TTL_S

    warning_text = _extract_raw_warning(raw_attributes)
    if warning_text:
        return AlertSnapshot(
            severity=ALERT_SEVERITY_STORM,
            wmo_code=code,
            auto_focus=True,
            issued_at=ts,
            expires_at=expires_at,
            title=_format_alert_title("气象预警", weather.place, temp_str),
            body=warning_text,
        )

    if code in _STORM_WMO_CODES:
        prefix = "雷阵雨提醒" if code in _STORM_THUNDER_WMO_CODES else "强降雨提醒"
        return AlertSnapshot(
            severity=ALERT_SEVERITY_STORM,
            wmo_code=code,
            auto_focus=True,
            issued_at=ts,
            expires_at=expires_at,
            title=_format_alert_title(prefix, weather.place, temp_str),
            body="出门请带伞\n睡前请关好门窗",
        )

    if code in _ADVISORY_PRECIP_WMO_CODES:
        prefix = "降雪提醒" if code in _ADVISORY_SNOW_WMO_CODES else "降雨提醒"
        return AlertSnapshot(
            severity=ALERT_SEVERITY_ADVISORY,
            wmo_code=code,
            auto_focus=True,
            issued_at=ts,
            expires_at=expires_at,
            title=_format_alert_title(prefix, weather.place, temp_str),
            body="出门请带伞\n注意路面湿滑",
        )

    if (
        previous_deci_c is not None
        and (previous_deci_c - weather.deci_celsius) >= _TEMP_DROP_ALERT_THRESHOLD_DECI_C
    ):
        return AlertSnapshot(
            severity=ALERT_SEVERITY_ADVISORY,
            wmo_code=code,
            auto_focus=True,
            issued_at=ts,
            expires_at=expires_at,
            title=_format_alert_title("降温提醒", weather.place, temp_str),
            body="气温骤降\n出门注意添衣",
        )

    return AlertSnapshot(
        severity=ALERT_SEVERITY_NONE,
        wmo_code=code,
        auto_focus=False,
        issued_at=ts,
        expires_at=0,
        title="",
        body="",
    )


def alert_content_hash(alert: AlertSnapshot) -> str:
    if alert.severity <= ALERT_SEVERITY_NONE:
        return hashlib.sha256(b"0|0||").hexdigest()
    title_clean = sanitize_utf8_text(alert.title, ALERT_MAX_TITLE_BYTES).decode("utf-8")
    body_clean = sanitize_utf8_multiline(alert.body, ALERT_MAX_BODY_BYTES).decode("utf-8")
    raw = (
        f"{int(alert.severity)}|{int(alert.wmo_code)}|"
        f"{int(bool(alert.auto_focus))}|{title_clean}|{body_clean}"
    )
    return hashlib.sha256(raw.encode("utf-8")).hexdigest()


def build_local_clock_sample(now_dt: datetime | None = None) -> ClockSample:
    dt = now_dt if now_dt is not None else datetime.now().astimezone()
    if dt.tzinfo is None:
        dt = dt.astimezone()
    offset = dt.utcoffset()
    offset_seconds = int(offset.total_seconds()) if offset is not None else 0
    return ClockSample(
        unix_milliseconds=int(dt.timestamp() * 1000),
        utc_offset_seconds=offset_seconds,
    )


class DurableSyncState:
    """In-memory + serializable state mirroring HA Store persistence."""

    def __init__(self, data: dict[str, Any] | None = None) -> None:
        raw = data or {}
        cid_hex = raw.get("companion_id")
        if isinstance(cid_hex, str) and len(cid_hex) == 32:
            try:
                self.companion_id = bytes.fromhex(cid_hex)
            except ValueError:
                self.companion_id = secrets.token_bytes(16)
        else:
            self.companion_id = secrets.token_bytes(16)
        self.last_clock_sync_at: int = int(raw.get("last_clock_sync_at", 0))
        self.keys: dict[int, dict[str, Any]] = {}
        for k_str, entry in (raw.get("keys") or {}).items():
            try:
                key = int(k_str)
            except (TypeError, ValueError):
                continue
            if isinstance(entry, dict):
                loaded_entry: dict[str, Any] = {
                    "revision": int(entry.get("revision", 0)),
                    "acked_revision": int(entry.get("acked_revision", 0)),
                    "content_hash": str(entry.get("content_hash", "")),
                    "payload_hex": str(entry.get("payload_hex", "")),
                    "updated_at": int(entry.get("updated_at", 0)),
                    "expires_at": int(entry.get("expires_at", 0)),
                }
                if key == ALERT_SYNC_KEY:
                    loaded_entry["manual"] = bool(entry.get("manual", False))
                    if "severity" in entry:
                        loaded_entry["severity"] = int(entry.get("severity", 0))
                    if "title" in entry:
                        loaded_entry["title"] = str(entry.get("title", ""))
                self.keys[key] = loaded_entry

    def to_dict(self) -> dict[str, Any]:
        return {
            "companion_id": self.companion_id.hex(),
            "last_clock_sync_at": self.last_clock_sync_at,
            "keys": {str(k): v for k, v in self.keys.items()},
        }

    def update_todo(
        self,
        items: list[TodoItem],
        *,
        now: int | None = None,
        force: bool = False,
    ) -> bool:
        ts = int(now if now is not None else time.time())
        digest = todo_content_hash(items)
        existing = self.keys.get(TODO_SYNC_KEY)
        if not force and existing and existing["content_hash"] == digest and existing["payload_hex"]:
            return False
        payload = encode_todo_snapshot(
            TodoSnapshot(items=items, updated_at=ts, expires_at=0)
        )
        next_rev = (existing["revision"] + 1) if existing else 1
        acked = existing["acked_revision"] if existing else 0
        self.keys[TODO_SYNC_KEY] = {
            "revision": next_rev,
            "acked_revision": acked,
            "content_hash": digest,
            "payload_hex": payload.hex(),
            "updated_at": ts,
            "expires_at": 0,
        }
        return True

    def update_weather(
        self,
        weather: WeatherSnapshot,
        *,
        now: int | None = None,
        force: bool = False,
    ) -> bool:
        ts = int(now if now is not None else time.time())
        digest = weather_content_hash(weather)
        existing = self.keys.get(WEATHER_SYNC_KEY)
        # Re-encode if content changed OR existing weather is within 20 min of expiry.
        expiring = existing is None or existing.get("expires_at", 0) <= ts + 1200
        if (
            not force
            and not expiring
            and existing
            and existing["content_hash"] == digest
            and existing["payload_hex"]
        ):
            return False
        payload = encode_weather_snapshot(weather)
        next_rev = (existing["revision"] + 1) if existing else 1
        acked = existing["acked_revision"] if existing else 0
        self.keys[WEATHER_SYNC_KEY] = {
            "revision": next_rev,
            "acked_revision": acked,
            "content_hash": digest,
            "payload_hex": payload.hex(),
            "updated_at": weather.observed_at,
            "expires_at": weather.expires_at,
        }
        return True

    def get_alert_snapshot(self) -> AlertSnapshot | None:
        entry = self.keys.get(ALERT_SYNC_KEY)
        if not entry or not entry.get("payload_hex"):
            return None
        try:
            return decode_alert_snapshot(bytes.fromhex(entry["payload_hex"]))
        except (ValueError, ProtocolError):
            return None

    def is_manual_alert_active(self, *, now: int | None = None) -> bool:
        entry = self.keys.get(ALERT_SYNC_KEY)
        if not entry or not entry.get("manual"):
            return False
        ts = int(now if now is not None else time.time())
        snap = self.get_alert_snapshot()
        return snap is not None and snap.is_active(ts)

    def update_alert(
        self,
        alert: AlertSnapshot,
        *,
        now: int | None = None,
        force: bool = False,
        manual: bool = False,
    ) -> bool:
        ts = int(now if now is not None else time.time())
        existing = self.keys.get(ALERT_SYNC_KEY)

        # Protect active manual alerts from automatic weather synthesis until expiry.
        if not manual and self.is_manual_alert_active(now=ts):
            return False

        digest = alert_content_hash(alert)
        expired = (
            existing is not None
            and alert.severity > ALERT_SEVERITY_NONE
            and existing.get("expires_at", 0) != 0
            and existing["expires_at"] <= ts
        )
        if (
            not force
            and not expired
            and existing is not None
            and existing["content_hash"] == digest
            and existing["payload_hex"]
        ):
            desired_manual = bool(manual and alert.severity > ALERT_SEVERITY_NONE)
            if existing.get("manual") != desired_manual:
                existing["manual"] = desired_manual
            return False

        payload = encode_alert_snapshot(alert)
        title_clean = sanitize_utf8_text(alert.title, ALERT_MAX_TITLE_BYTES).decode("utf-8")
        next_rev = (existing["revision"] + 1) if existing else 1
        acked = existing["acked_revision"] if existing else 0
        self.keys[ALERT_SYNC_KEY] = {
            "revision": next_rev,
            "acked_revision": acked,
            "content_hash": digest,
            "payload_hex": payload.hex(),
            "updated_at": alert.issued_at,
            "expires_at": alert.expires_at,
            "severity": int(alert.severity),
            "title": title_clean,
            "manual": bool(manual and alert.severity > ALERT_SEVERITY_NONE),
        }
        return True

    def update_status_pill(
        self,
        pill: StatusPillSnapshot,
        *,
        now: int | None = None,
        force: bool = True,
    ) -> bool:
        ts = int(now if now is not None else time.time())
        existing = self.keys.get(STATUS_PILL_SYNC_KEY)
        payload = encode_status_pill_snapshot(pill)
        digest = hashlib.sha256(payload).hexdigest()
        if (
            not force
            and existing is not None
            and existing["content_hash"] == digest
            and existing["payload_hex"]
        ):
            return False
        next_rev = (existing["revision"] + 1) if existing else 1
        acked = existing["acked_revision"] if existing else 0
        self.keys[STATUS_PILL_SYNC_KEY] = {
            "revision": next_rev,
            "acked_revision": acked,
            "content_hash": digest,
            "payload_hex": payload.hex(),
            "updated_at": pill.updated_at or ts,
            "expires_at": pill.expires_at,
        }
        return True

    def pending_items(self) -> list[tuple[int, int, bytes]]:
        pending: list[tuple[int, int, bytes]] = []
        for key in sorted(self.keys):
            entry = self.keys[key]
            if entry["revision"] > entry["acked_revision"] and entry["payload_hex"]:
                pending.append(
                    (key, entry["revision"], bytes.fromhex(entry["payload_hex"]))
                )
        return pending

    def build_cursors(self) -> list[SyncCursor]:
        return [
            SyncCursor(
                key=key,
                outbound_acknowledged=entry["acked_revision"],
                inbound_applied=0,
                pending_revision=entry["revision"] if entry["revision"] > entry["acked_revision"] else 0,
            )
            for key, entry in sorted(self.keys.items())
            if entry["revision"] > 0
        ]

    def mark_acked(self, key: int, revision: int) -> None:
        entry = self.keys.get(key)
        if entry is not None and revision > entry["acked_revision"]:
            entry["acked_revision"] = revision

    def reset_acked_revision(self, key: int) -> bool:
        entry = self.keys.get(key)
        if entry is not None and entry["acked_revision"] > 0:
            entry["acked_revision"] = 0
            return True
        return False

    def clock_sync_due(
        self,
        clock_sync_interval_s: int,
        *,
        now: int | None = None,
    ) -> bool:
        ts = int(now if now is not None else time.time())
        return (
            self.last_clock_sync_at == 0
            or (ts - self.last_clock_sync_at) >= clock_sync_interval_s
        )

    def sync_due(
        self,
        clock_sync_interval_s: int,
        *,
        now: int | None = None,
        force: bool = False,
    ) -> tuple[bool, str]:
        if force:
            return True, "forced"
        pending = self.pending_items()
        if pending:
            desc = ",".join(f"0x{k:04x}@r{r}" for k, r, _ in pending)
            return True, f"pending({desc})"
        if self.clock_sync_due(clock_sync_interval_s, now=now):
            return True, "clock_due"
        return False, "up_to_date"


async def run_gatt_sync_exchange(
    write_packet: Callable[[bytes], Awaitable[None]],
    incoming_frames: asyncio.Queue[Frame],
    state: DurableSyncState,
    *,
    packet_capacity: int = 20,
    clock_sample: ClockSample | None = None,
    enrollment_proof: tuple[int, bytes] | None = None,
    hub_hmac: bytes | None = None,
    hub_psk: bytes | None = None,
    note4_mac: str | None = None,
    boot_nonce: int = 0,
    frame_timeout: float = GATT_FRAME_TIMEOUT_S,
) -> dict[str, Any]:
    """Run Hello -> HelloAck -> DurableStatePut* -> DurableAck* over GATT."""
    cap = max(9, min(packet_capacity, 509))
    next_frame_id = 1

    async def send_frame(raw_frame: bytes) -> None:
        nonlocal next_frame_id
        for pkt in encode_fragments(raw_frame, next_frame_id, cap):
            await write_packet(pkt)
        next_frame_id = 1 if next_frame_id == 0xFFFF else next_frame_id + 1

    req_id = (int(time.time()) & 0x7FFFFFFF) or 1
    clock = clock_sample or build_local_clock_sample()
    effective_hub_hmac = hub_hmac
    if (
        effective_hub_hmac is None
        and hub_psk is not None
        and note4_mac
        and boot_nonce != 0
    ):
        effective_hub_hmac = compute_hub_hmac(
            hub_psk,
            note4_mac,
            boot_nonce,
            state.companion_id,
            clock.unix_milliseconds,
        )
    hello = build_hello_frame(
        request_id=req_id,
        companion_id=state.companion_id,
        cursors=state.build_cursors(),
        clock_sample=clock,
        enrollment_proof=enrollment_proof,
        hub_hmac=effective_hub_hmac,
    )
    await send_frame(hello)

    ack_frame = await asyncio.wait_for(incoming_frames.get(), timeout=frame_timeout)
    hello_ack = parse_hello_ack(ack_frame, expected_request_id=req_id)
    if hello_ack.status != HELLO_ACK_STATUS_OK or not hello_ack.peer_authorized:
        raise ProtocolError(
            f"hello_rejected(status={hello_ack.status}, "
            f"authorized={hello_ack.peer_authorized}, reason={hello_ack.error_reason})"
        )

    for cursor in hello_ack.cursors:
        if cursor.inbound_applied > 0 and cursor.key in state.keys:
            state.mark_acked(cursor.key, cursor.inbound_applied)

    state.last_clock_sync_at = int(time.time())
    pushed: list[tuple[int, int]] = []
    sequence = 2
    for key, rev, payload in state.pending_items():
        put_frame = build_durable_state_put_frame(
            key=key, revision=rev, value=payload, sequence=sequence
        )
        await send_frame(put_frame)
        reply = await asyncio.wait_for(incoming_frames.get(), timeout=frame_timeout)
        ack = parse_durable_ack(reply)
        if ack.sequence != sequence or ack.key != key or ack.revision != rev:
            raise ProtocolError(
                f"ack_mismatch(expected=({sequence},0x{key:04x},{rev}), "
                f"got=({ack.sequence},0x{ack.key:04x},{ack.revision}))"
            )
        if ack.result != SyncReply.ACCEPTED:
            raise ProtocolError(f"nack(key=0x{key:04x}, rev={rev}, result={ack.result.name})")
        state.mark_acked(key, rev)
        pushed.append((key, rev))
        sequence += 1

    return {
        "clock_synced": True,
        "utc_offset_seconds": clock.utc_offset_seconds,
        "pushed": pushed,
        "telemetry": hello_ack.telemetry,
        "next_sequence": sequence,
        "next_frame_id": next_frame_id,
    }


async def synthesize_edge_tts_adpcm_8k(
    message: str,
    *,
    voice: str = "zh-CN-XiaoxiaoNeural",
    max_bytes: int = MAX_AUDIO_STREAM_BYTES,
) -> bytes:
    """Synthesize short text via edge_tts and transcode to 8 kHz IMA-ADPCM bytes."""
    import edge_tts

    text = message.strip()
    if not text:
        raise ValueError("TTS message must not be empty")
    communicate = edge_tts.Communicate(text, voice=voice)
    mp3_chunks: list[bytes] = []
    async for chunk in communicate.stream():
        if chunk.get("type") == "audio":
            data = chunk.get("data")
            if data:
                mp3_chunks.append(data)
    mp3_bytes = b"".join(mp3_chunks)
    if not mp3_bytes:
        raise RuntimeError("edge_tts returned no audio data")

    proc = await asyncio.create_subprocess_exec(
        "ffmpeg",
        "-hide_banner",
        "-loglevel",
        "error",
        "-f",
        "mp3",
        "-i",
        "pipe:0",
        "-ar",
        "8000",
        "-ac",
        "1",
        "-f",
        "s16le",
        "pipe:1",
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    pcm_bytes, stderr_bytes = await asyncio.wait_for(proc.communicate(mp3_bytes), timeout=20.0)
    if proc.returncode != 0 or not pcm_bytes:
        err = stderr_bytes.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"ffmpeg transcode failed (rc={proc.returncode}): {err}")
    return encode_ima_adpcm_8k(pcm_bytes, max_bytes=max_bytes)


class Note4BleSyncManager:
    """Home Assistant runtime coordinator sharing HA's passive Bluetooth stack."""

    def __init__(
        self,
        hass: Any,
        *,
        entry_id: str,
        mac: str,
        todo_entities: list[str],
        weather_entity: str | None,
        weather_place: str | None,
        clock_sync_interval: int = DEFAULT_CLOCK_SYNC_INTERVAL_S,
        weather_ttl: int = DEFAULT_WEATHER_TTL_S,
        hub_psk: str | bytes | None = None,
    ) -> None:
        self.hass = hass
        self.entry_id = entry_id
        self.mac = normalize_mac(mac)
        self.todo_entities = [e.strip() for e in todo_entities if e and e.strip()]
        self.weather_entity = weather_entity.strip() if weather_entity else None
        self.weather_place = weather_place.strip() if weather_place else None
        self.clock_sync_interval = max(300, int(clock_sync_interval))
        self.weather_ttl = max(300, min(WEATHER_MAX_TTL_SECONDS, int(weather_ttl)))
        self._hub_psk: bytes | None = parse_hub_psk(hub_psk)

        self._store: Any = None
        self.state = DurableSyncState()
        self._lock = asyncio.Lock()
        self._unsubscribers: list[Callable[[], None]] = []
        self._listeners: list[Callable[[], None]] = []
        self._active_task: asyncio.Task[Any] | None = None

        self._enrollment_proof: tuple[int, bytes] | None = None
        self._next_allowed_attempt_mono: float = 0.0
        self._backoff_s: float = INITIAL_BACKOFF_S

        # Latest N4-HAB v1/v2 0xFC4E beacon state
        self.last_beacon: N4HabBeacon | None = None
        self.beacon_version: int | None = None
        self.boot_nonce: int = 0
        self.battery_pct: int | None = None
        self.battery_mv: int | None = None
        self.charging: bool | None = None
        self.charge_full: bool | None = None
        self.external_power: bool | None = None
        self.panel_temp_c: float | None = None
        self.epd_refresh_cnt_lo: int | None = None
        self.wake_cnt_lo: int | None = None
        self.active_card: int | None = None
        self.audio_muted: bool | None = None
        self.timer_active: bool | None = None
        self.clock_invalid: bool | None = None
        self.low_batt_recovery: bool | None = None
        self.todo_rev_lo: int | None = None
        self.weather_rev_lo: int | None = None
        self.alert_rev_lo: int | None = None
        self.pill_rev_lo: int | None = None

        # Piggybacked HelloAck telemetry + power/battery-life estimator
        self.last_telemetry: HelloAckTelemetry | None = None
        self._prev_telemetry: tuple[float, HelloAckTelemetry] | None = None
        self.estimated_power_mw: float | None = None
        self.estimated_days_remaining: float | None = None
        self.epd_total_refreshes: int | None = None
        self.last_ble_mtu: int | None = None
        self._discharge_anchor: tuple[float, int] | None = None  # (unix_s, battery_pct)
        self._stream_id_counter: int = 1

        # Diagnostic properties surfaced to sensor.note4_ble_status
        self.status: str = "initializing"
        self.last_error: str | None = None
        self.last_sync_at: datetime | None = None
        self.last_seen_at: datetime | None = None
        self.last_rssi: int | None = None
        self.todo_item_count: int = 0
        self.last_sync_reason: str | None = None
        self._last_weather_deci_c: int | None = None
        self._previous_weather_deci_c: int | None = None
        self._temp_drop_baseline_expires_at: int = 0

    @property
    def hub_psk_configured(self) -> bool:
        return self._hub_psk is not None

    def alert_status(self, *, now: int | None = None) -> dict[str, Any]:
        """Return diagnostic alert attributes for sensor.note4_ble_status."""
        ts = int(now if now is not None else time.time())
        entry = self.state.keys.get(ALERT_SYNC_KEY)
        snap = self.state.get_alert_snapshot()
        active = bool(snap is not None and snap.is_active(ts))
        return {
            "alert_active": active,
            "alert_severity": snap.severity if active else ALERT_SEVERITY_NONE,
            "alert_title": snap.title if active else "",
            "alert_revision": entry["revision"] if entry else 0,
            "alert_acked_revision": entry["acked_revision"] if entry else 0,
        }

    def add_listener(self, callback: Callable[[], None]) -> Callable[[], None]:
        self._listeners.append(callback)

        def _remove() -> None:
            if callback in self._listeners:
                self._listeners.remove(callback)

        return _remove

    def _notify_listeners(self) -> None:
        for cb in list(self._listeners):
            try:
                cb()
            except Exception:  # pragma: no cover
                _LOGGER.debug("Listener notification failed", exc_info=True)

    async def async_start(self) -> None:
        from homeassistant.components import bluetooth
        from homeassistant.helpers.event import async_track_state_change_event
        from homeassistant.helpers.storage import Store

        safe_key = f"{DOMAIN}.{self.mac.replace(':', '').lower()}"
        self._store = Store(self.hass, STORAGE_VERSION, safe_key)
        loaded = await self._store.async_load()
        self.state = DurableSyncState(loaded if isinstance(loaded, dict) else None)
        weather_entry = self.state.keys.get(WEATHER_SYNC_KEY)
        if weather_entry and weather_entry.get("payload_hex"):
            try:
                prev_weather = decode_weather_snapshot(bytes.fromhex(weather_entry["payload_hex"]))
                self._last_weather_deci_c = prev_weather.deci_celsius
            except (ValueError, ProtocolError):
                pass
        await self._save_state()

        # Subscribe to entity state changes (event-driven, zero polling)
        tracked = list(self.todo_entities)
        if self.weather_entity:
            tracked.append(self.weather_entity)
        if tracked:
            self._unsubscribers.append(
                async_track_state_change_event(self.hass, tracked, self._on_entity_changed)
            )

        # Register PASSIVE callback on HA's existing Bluetooth stream (zero extra scanning)
        self._unsubscribers.append(
            bluetooth.async_register_callback(
                self.hass,
                self._on_bluetooth_advertisement,
                bluetooth.BluetoothCallbackMatcher(address=self.mac),
                bluetooth.BluetoothScanningMode.PASSIVE,
            )
        )

        # Seed initial snapshot from HA entities without connecting immediately
        await self.async_refresh_payloads(force=False)
        self.status = "idle_watching"
        self._notify_listeners()
        _LOGGER.info(
            "Note4 BLE coordinator active for %s (todos=%s, weather=%s, companion_id=%s, "
            "hub_psk_configured=%s) using passive HA Bluetooth callback",
            self.mac,
            self.todo_entities,
            self.weather_entity,
            self.state.companion_id.hex(),
            self.hub_psk_configured,
        )

    async def async_stop(self) -> None:
        for unsub in self._unsubscribers:
            try:
                unsub()
            except Exception:
                pass
        self._unsubscribers.clear()
        if self._active_task and not self._active_task.done():
            self._active_task.cancel()
        self.status = "stopped"
        self._notify_listeners()

    async def _save_state(self) -> None:
        if self._store is not None:
            await self._store.async_save(self.state.to_dict())

    def set_enrollment_proof(self, generation: int, token_hex: str) -> None:
        token = bytes.fromhex(token_hex.strip())
        if len(token) != 16:
            raise ValueError("enrollment token must be 16 bytes (32 hex chars)")
        self._enrollment_proof = (int(generation), token)
        self._next_allowed_attempt_mono = 0.0
        self._backoff_s = INITIAL_BACKOFF_S
        self.status = "enrollment_armed"
        self._notify_listeners()

    def _on_entity_changed(self, _event: Any) -> None:
        """Thread-safe entity-change callback: hop to the HA event loop."""
        self.hass.loop.call_soon_threadsafe(self._schedule_entity_change)

    def _schedule_entity_change(self) -> None:
        """Schedule a lightweight payload refresh on the HA event loop."""
        self.hass.async_create_task(self._handle_entity_change())

    async def _handle_entity_change(self) -> None:
        changed = await self.async_refresh_payloads(force=False)
        if changed:
            _LOGGER.debug("Note4 payload updated from HA entity change; waiting for next advertisement")
            self._notify_listeners()

    def _update_beacon_state(self, beacon: N4HabBeacon) -> None:
        self.last_beacon = beacon
        self.beacon_version = beacon.version
        self.boot_nonce = beacon.boot_nonce
        if beacon.battery_pct <= 100:
            self.battery_pct = beacon.battery_pct
        self.clock_invalid = beacon.clock_invalid
        self.low_batt_recovery = beacon.low_batt_recovery
        self.external_power = beacon.external_power
        self.todo_rev_lo = beacon.todo_rev_lo
        self.weather_rev_lo = beacon.weather_rev_lo
        if beacon.version >= 2:
            if beacon.battery_mv > 0:
                self.battery_mv = beacon.battery_mv
            self.charging = beacon.charging
            self.charge_full = beacon.charge_full
            if beacon.panel_temp_c is not None:
                self.panel_temp_c = beacon.panel_temp_c
            self.epd_refresh_cnt_lo = beacon.epd_refresh_cnt_lo
            self.wake_cnt_lo = beacon.wake_cnt_lo
            self.active_card = beacon.active_card
            self.audio_muted = beacon.audio_muted
            self.timer_active = beacon.timer_active
            self.alert_rev_lo = beacon.alert_rev_lo
            self.pill_rev_lo = beacon.pill_rev_lo
        self._update_discharge_estimate(now_s=time.time())

    def _update_discharge_estimate(self, *, now_s: float) -> None:
        """Track empirical off-USB battery discharge and combine with energy model."""
        if self.external_power or self.charging:
            self._discharge_anchor = None
            return
        if self.battery_pct is None or not (0 < self.battery_pct <= 100):
            return
        if self._discharge_anchor is None:
            self._discharge_anchor = (now_s, self.battery_pct)
            return
        anchor_ts, anchor_pct = self._discharge_anchor
        dt_days = (now_s - anchor_ts) / 86400.0
        dpct = anchor_pct - self.battery_pct
        if dt_days >= (30.0 / 1440.0) and dpct >= 2:
            pct_per_day = dpct / dt_days
            if pct_per_day > 0.05:
                self.estimated_days_remaining = round(max(0.1, self.battery_pct / pct_per_day), 1)
        elif self.estimated_power_mw is not None and self.estimated_power_mw > 0.05:
            # Nominal 1,000 mAh LiPo (~3,700 mWh) fallback before empirical slope matures
            usable_mwh = 3700.0 * (self.battery_pct / 100.0)
            self.estimated_days_remaining = round(
                max(0.1, usable_mwh / (self.estimated_power_mw * 24.0)), 1
            )

    def _ingest_hello_ack_telemetry(self, t: HelloAckTelemetry | None, *, now_s: float | None = None) -> None:
        if t is None:
            return
        ts = now_s if now_s is not None else time.time()
        self.last_telemetry = t
        if t.battery_pct <= 100:
            self.battery_pct = t.battery_pct
        if t.battery_mv > 0:
            self.battery_mv = t.battery_mv
        if t.panel_temp_c is not None:
            self.panel_temp_c = t.panel_temp_c
        self.external_power = t.external_power
        self.charging = t.charging
        self.charge_full = t.charge_full
        self.audio_muted = t.audio_muted
        self.epd_total_refreshes = t.epd_total_refreshes
        if t.ble_mtu >= 23:
            self.last_ble_mtu = t.ble_mtu

        # Estimate average power draw (mW) over delta wall time using hardware rail model:
        #   Deep sleep: 0.09 mW | Active CPU/idle: 135 mW | BLE conn extra: 65 mW
        #   Audio 5V PA: 450 mW | EPD: direct modeled epd_energy_mj
        if self._prev_telemetry is not None:
            prev_ts, prev = self._prev_telemetry
            dt_s = ts - prev_ts
            if dt_s >= 5.0 and t.active_ms_total >= prev.active_ms_total:
                d_active_s = (t.active_ms_total - prev.active_ms_total) / 1000.0
                d_ble_s = max(0.0, (t.ble_conn_ms_total - prev.ble_conn_ms_total) / 1000.0)
                d_audio_s = max(0.0, (t.audio_pa_ms_total - prev.audio_pa_ms_total) / 1000.0)
                d_epd_mj = max(0.0, float(t.epd_energy_mj_total - prev.epd_energy_mj_total))
                d_sleep_s = max(0.0, dt_s - d_active_s)
                total_mj = (
                    d_sleep_s * 0.09
                    + min(d_active_s, dt_s) * 135.0
                    + min(d_ble_s, dt_s) * 65.0
                    + min(d_audio_s, dt_s) * 450.0
                    + d_epd_mj
                )
                self.estimated_power_mw = round(total_mj / dt_s, 2)
        elif t.active_ms_total > 0:
            # First sample since HA start: report conservative active duty baseline
            self.estimated_power_mw = round(
                (t.active_ms_total * 0.135 + t.epd_energy_mj_total) / max(1.0, t.active_ms_total / 1000.0),
                2,
            )
        self._prev_telemetry = (ts, t)
        self._update_discharge_estimate(now_s=ts)

    def telemetry_attributes(self) -> dict[str, Any]:
        t = self.last_telemetry
        if t is None:
            return {
                "estimated_power_mw": self.estimated_power_mw,
                "estimated_days_remaining": self.estimated_days_remaining,
            }
        return {
            "telemetry_wake_count": t.wake_count,
            "telemetry_last_wake_reason": t.last_wake_reason,
            "telemetry_active_ms": t.active_ms_total,
            "telemetry_ble_conn_ms": t.ble_conn_ms_total,
            "telemetry_audio_pa_ms": t.audio_pa_ms_total,
            "telemetry_epd_full_count": t.epd_full_count,
            "telemetry_epd_partial_count": t.epd_partial_count,
            "telemetry_epd_energy_mj": t.epd_energy_mj_total,
            "telemetry_free_heap_kb": t.free_heap_kb,
            "telemetry_quiet_hours_active": t.quiet_hours_active,
            "estimated_power_mw": self.estimated_power_mw,
            "estimated_days_remaining": self.estimated_days_remaining,
        }

    def _reconcile_beacon_resets(self, beacon: N4HabBeacon) -> None:
        """Reset acked_revision=0 if Note4 reports rev_lo==0 (or rolled-back rev) after flash/reset."""
        any_reset = False
        pairs: list[tuple[int, int]] = [
            (TODO_SYNC_KEY, beacon.todo_rev_lo),
            (WEATHER_SYNC_KEY, beacon.weather_rev_lo),
        ]
        if beacon.version >= 2:
            pairs.append((ALERT_SYNC_KEY, beacon.alert_rev_lo))
            pairs.append((STATUS_PILL_SYNC_KEY, beacon.pill_rev_lo))
        for key, beacon_rev_lo in pairs:
            entry = self.state.keys.get(key)
            if entry is None or entry["revision"] <= 0:
                continue
            local_rev = entry["revision"]
            acked_rev = entry["acked_revision"]
            if acked_rev <= 0:
                continue
            if (beacon_rev_lo == 0 and (acked_rev & 0xFF) != 0) or (
                acked_rev >= local_rev and (local_rev & 0xFF) != beacon_rev_lo
            ):
                _LOGGER.info(
                    "Note4 beacon reported rev_lo=%d for key 0x%04x while HA acked rev=%d; "
                    "resetting acked_revision=0 for self-heal",
                    beacon_rev_lo,
                    key,
                    acked_rev,
                )
                self.state.reset_acked_revision(key)
                any_reset = True

        if any_reset and beacon.version < 2:
            alert_snap = self.state.get_alert_snapshot()
            if alert_snap is not None and alert_snap.is_active(int(time.time())):
                self.state.reset_acked_revision(ALERT_SYNC_KEY)

    def should_connect_for_beacon(
        self,
        beacon: N4HabBeacon,
        *,
        now: int | None = None,
    ) -> tuple[bool, str]:
        """Smart Connect Decision (Zero-Connection Idle Optimization) for N4-HAB v1/v2."""
        if beacon.button_sync_req:
            return True, "beacon_button_sync"
        if beacon.clock_invalid:
            return True, "beacon_clock_invalid"
        if beacon.low_batt_recovery:
            return True, "beacon_low_batt_recovery"
        todo_entry = self.state.keys.get(TODO_SYNC_KEY)
        todo_rev = todo_entry["revision"] if todo_entry else 0
        if todo_rev > 0 and (todo_rev & 0xFF) != beacon.todo_rev_lo:
            return True, f"beacon_todo_rev({todo_rev & 0xFF}!={beacon.todo_rev_lo})"
        weather_entry = self.state.keys.get(WEATHER_SYNC_KEY)
        weather_rev = weather_entry["revision"] if weather_entry else 0
        if weather_rev > 0 and (weather_rev & 0xFF) != beacon.weather_rev_lo:
            return True, f"beacon_weather_rev({weather_rev & 0xFF}!={beacon.weather_rev_lo})"
        alert_entry = self.state.keys.get(ALERT_SYNC_KEY)
        if (
            alert_entry is not None
            and alert_entry["revision"] > alert_entry["acked_revision"]
            and alert_entry["payload_hex"]
        ):
            return True, f"beacon_alert_pending(r{alert_entry['revision']})"
        pill_entry = self.state.keys.get(STATUS_PILL_SYNC_KEY)
        if (
            pill_entry is not None
            and pill_entry["revision"] > pill_entry["acked_revision"]
            and pill_entry["payload_hex"]
        ):
            return True, f"beacon_pill_pending(r{pill_entry['revision']})"
        if self.state.clock_sync_due(self.clock_sync_interval, now=now):
            return True, "clock_due"
        if self._enrollment_proof is not None:
            return True, "enrollment"
        return False, "beacon_up_to_date"

    def _on_bluetooth_advertisement(self, service_info: Any, _change: Any) -> None:
        """Thread-safe passive callback fired by habluetooth: hop to the HA event loop."""
        self.hass.loop.call_soon_threadsafe(
            self._handle_advertisement_on_loop, service_info
        )

    def _handle_advertisement_on_loop(self, service_info: Any) -> None:
        """Handle a Note4 BLE advertisement on the HA event loop."""
        self.last_seen_at = datetime.now(timezone.utc)
        self.last_rssi = getattr(service_info, "rssi", None)
        beacon = extract_n4hab_beacon(service_info)
        if beacon is not None:
            self._update_beacon_state(beacon)

        now_mono = time.monotonic()
        if now_mono < self._next_allowed_attempt_mono:
            self._notify_listeners()
            return
        if self._lock.locked() or (self._active_task and not self._active_task.done()):
            self._notify_listeners()
            return

        if beacon is not None:
            self._reconcile_beacon_resets(beacon)
            should_connect, reason = self.should_connect_for_beacon(beacon)
            if not should_connect:
                self._notify_listeners()
                return
            urgent = beacon.clock_invalid or beacon.low_batt_recovery or beacon.button_sync_req
            self._active_task = self.hass.async_create_task(
                self.async_sync(
                    force=beacon.button_sync_req,
                    trigger_reason=f"adv:{reason}",
                    connect_override=urgent,
                )
            )
            return

        due, reason = self.state.sync_due(self.clock_sync_interval)
        if not due and self._enrollment_proof is None:
            self._notify_listeners()
            return
        self._active_task = self.hass.async_create_task(
            self.async_sync(force=False, trigger_reason=f"adv:{reason}")
        )

    async def async_refresh_payloads(self, *, force: bool = False) -> bool:
        """Refresh local To-Do (0x0103) and Weather (0x0102) payloads in-process from HA."""
        any_changed = False
        now_ts = int(time.time())

        if self.todo_entities:
            item_lists: list[list[TodoItem]] = []
            for eid in self.todo_entities:
                try:
                    resp = await self.hass.services.async_call(
                        "todo",
                        "get_items",
                        {"entity_id": eid},
                        blocking=True,
                        return_response=True,
                    )
                    item_lists.append(parse_ha_todo_items(resp, eid))
                except Exception as exc:
                    _LOGGER.warning("Failed to fetch todo items from %s: %s", eid, exc)
            merged = merge_todo_lists(item_lists)
            self.todo_item_count = len(merged)
            if self.state.update_todo(merged, now=now_ts, force=force):
                any_changed = True

        if self.weather_entity:
            st = self.hass.states.get(self.weather_entity)
            if st is not None:
                raw_attrs = dict(st.attributes)
                snap = parse_ha_weather_state(
                    st.state,
                    raw_attrs,
                    place_override=self.weather_place,
                    ttl_seconds=self.weather_ttl,
                    now=now_ts,
                )
                if snap is not None:
                    if self.state.update_weather(snap, now=now_ts, force=force):
                        any_changed = True

                    if self._last_weather_deci_c is not None:
                        if snap.deci_celsius < self._last_weather_deci_c:
                            if (
                                self._previous_weather_deci_c is None
                                or self._last_weather_deci_c > self._previous_weather_deci_c
                            ):
                                self._previous_weather_deci_c = self._last_weather_deci_c
                        elif snap.deci_celsius > self._last_weather_deci_c:
                            self._previous_weather_deci_c = self._last_weather_deci_c
                            self._temp_drop_baseline_expires_at = 0
                        elif (
                            self._temp_drop_baseline_expires_at != 0
                            and now_ts >= self._temp_drop_baseline_expires_at
                        ):
                            self._previous_weather_deci_c = snap.deci_celsius
                            self._temp_drop_baseline_expires_at = 0
                    self._last_weather_deci_c = snap.deci_celsius

                    alert = synthesize_weather_alert(
                        snap,
                        self._previous_weather_deci_c,
                        raw_attrs,
                        now=now_ts,
                    )
                    if (
                        alert.severity == ALERT_SEVERITY_ADVISORY
                        and alert.title.startswith("降温提醒")
                        and self._temp_drop_baseline_expires_at == 0
                    ):
                        self._temp_drop_baseline_expires_at = alert.expires_at
                    elif alert.severity == ALERT_SEVERITY_NONE:
                        self._temp_drop_baseline_expires_at = 0

                    if self.state.update_alert(alert, now=now_ts, force=force, manual=False):
                        any_changed = True
                        if alert.severity > ALERT_SEVERITY_NONE and self.last_error is None:
                            self._next_allowed_attempt_mono = 0.0

        if any_changed:
            await self._save_state()
        return any_changed

    async def async_send_alert(
        self,
        *,
        title: str = "",
        body: str = "",
        severity: int = ALERT_SEVERITY_ADVISORY,
        wmo_code: int = 95,
        ttl_minutes: int = DEFAULT_ALERT_TTL_MINUTES,
        auto_focus: bool = True,
        now: int | None = None,
    ) -> dict[str, Any]:
        """Queue a manual 0x0104 alert (or severity=0 clear) and trigger immediate BLE sync."""
        ts = int(now if now is not None else time.time())
        sev = int(severity)
        code = int(wmo_code)
        if sev == ALERT_SEVERITY_NONE:
            alert = AlertSnapshot(
                severity=ALERT_SEVERITY_NONE,
                wmo_code=code if code in VALID_WMO_CODES else 0,
                auto_focus=False,
                issued_at=ts,
                expires_at=0,
                title="",
                body="",
            )
        else:
            ttl_s = max(0, int(ttl_minutes)) * 60
            alert = AlertSnapshot(
                severity=sev,
                wmo_code=code,
                auto_focus=bool(auto_focus),
                issued_at=ts,
                expires_at=(ts + ttl_s) if ttl_s > 0 else 0,
                title=title,
                body=body,
            )
        self.state.update_alert(alert, now=ts, force=True, manual=True)
        await self._save_state()
        self._next_allowed_attempt_mono = 0.0
        self._backoff_s = INITIAL_BACKOFF_S
        self._notify_listeners()
        return await self.async_sync(
            force=False,
            trigger_reason="send_alert" if sev > ALERT_SEVERITY_NONE else "send_alert_clear",
            refresh_payloads=False,
        )

    async def async_set_status_pill(
        self,
        *,
        text: str = "",
        inverted: bool = True,
        icon_id: int = 0,
        ttl_minutes: int = 60,
        timer_seconds: int = 0,
        chime_on_expire: bool = True,
        now: int | None = None,
    ) -> dict[str, Any]:
        """Queue a 0x0105 dynamic status pill / kitchen timer and trigger BLE sync."""
        ts = int(now if now is not None else time.time())
        t_sec = max(0, int(timer_seconds))
        has_timer = t_sec > 0
        timer_end = (ts + t_sec) if has_timer else 0
        ttl_s = max(0, int(ttl_minutes)) * 60
        if has_timer:
            expires_at = max(timer_end + 120, ts + ttl_s) if ttl_s > 0 else (timer_end + 120)
        else:
            expires_at = (ts + ttl_s) if (text.strip() and ttl_s > 0) else 0
        pill = StatusPillSnapshot(
            text=text,
            inverted=bool(inverted),
            has_timer=has_timer,
            chime_on_expire=bool(chime_on_expire),
            icon_id=max(0, min(5, int(icon_id))),
            updated_at=ts,
            expires_at=expires_at,
            timer_end_unix=timer_end,
            timer_total_seconds=t_sec,
        )
        self.state.update_status_pill(pill, now=ts, force=True)
        await self._save_state()
        self._next_allowed_attempt_mono = 0.0
        self._backoff_s = INITIAL_BACKOFF_S
        self._notify_listeners()
        return await self.async_sync(
            force=False,
            trigger_reason="set_status_pill",
            refresh_payloads=False,
        )

    async def async_play_chime(
        self,
        *,
        chime_id: int = 1,
        volume: int = 70,
        ignore_quiet_hours: bool = False,
    ) -> dict[str, Any]:
        """Send an immediate BLE kCommand::PlayChime RPC to Note4's ES8311 speaker."""
        async def _after_sync(
            write_pkt: Callable[[bytes, bool], Awaitable[None]],
            incoming: asyncio.Queue[Frame],
            pkt_cap: int,
            seq: int,
            fid: int,
        ) -> dict[str, Any]:
            frame = build_play_chime_frame(
                chime_id=chime_id,
                volume=volume,
                ignore_quiet_hours=ignore_quiet_hours,
                request_id=10,
                sequence=seq,
            )
            for pkt in encode_fragments(frame, frame_id=fid, packet_capacity=pkt_cap):
                await write_pkt(pkt, True)
            reply = await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S)
            status = parse_command_status_reply(reply, COMMAND_PLAY_CHIME_MESSAGE_TYPE, seq)
            return {"chime_status": status}

        return await self.async_sync(
            force=False,
            trigger_reason="play_chime",
            connect_override=True,
            refresh_payloads=False,
            post_sync_action=_after_sync,
        )

    async def async_set_audio_mute(self, *, muted: bool) -> dict[str, Any]:
        """Mute or unmute Note4's built-in ambient speaker over BLE."""
        async def _after_sync(
            write_pkt: Callable[[bytes, bool], Awaitable[None]],
            incoming: asyncio.Queue[Frame],
            pkt_cap: int,
            seq: int,
            fid: int,
        ) -> dict[str, Any]:
            frame = build_audio_mute_frame(muted=muted, request_id=12, sequence=seq)
            for pkt in encode_fragments(frame, frame_id=fid, packet_capacity=pkt_cap):
                await write_pkt(pkt, True)
            reply = await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S)
            status = parse_command_status_reply(reply, COMMAND_AUDIO_MUTE_MESSAGE_TYPE, seq)
            if status == 0:
                self.audio_muted = muted
            return {"mute_status": status, "muted": muted}

        return await self.async_sync(
            force=False,
            trigger_reason="set_audio_mute",
            connect_override=True,
            refresh_payloads=False,
            post_sync_action=_after_sync,
        )

    async def async_speak(
        self,
        *,
        message: str,
        voice: str = "zh-CN-XiaoxiaoNeural",
        volume: int = 75,
        ignore_quiet_hours: bool = False,
    ) -> dict[str, Any]:
        """Synthesize voice via edge_tts and stream 8 kHz IMA-ADPCM over BLE."""
        adpcm = await synthesize_edge_tts_adpcm_8k(message, voice=voice)
        crc = zlib.crc32(adpcm) & 0xFFFFFFFF
        stream_id = self._stream_id_counter
        self._stream_id_counter = (self._stream_id_counter % 65535) + 1

        async def _after_sync(
            write_pkt: Callable[[bytes, bool], Awaitable[None]],
            incoming: asyncio.Queue[Frame],
            pkt_cap: int,
            seq: int,
            fid: int,
        ) -> dict[str, Any]:
            begin_frame = build_audio_stream_begin_frame(
                stream_id=stream_id,
                total_bytes=len(adpcm),
                crc32=crc,
                volume=volume,
                ignore_quiet_hours=ignore_quiet_hours,
                request_id=20,
                sequence=seq,
            )
            seq += 1
            for pkt in encode_fragments(begin_frame, frame_id=fid, packet_capacity=pkt_cap):
                await write_pkt(pkt, True)
            fid = (fid % 0xFFFF) + 1
            begin_ack = parse_audio_stream_ack(
                await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S),
                stream_id,
            )
            if begin_ack.status != 0:
                return {"speak_status": begin_ack.status, "bytes": len(adpcm)}

            # Fit each chunk cleanly inside ONE single BLE packet (zero fragmentation)
            # and pace flow-control ACKs every 6 chunks.
            chunk_payload_max = max(64, pkt_cap - 8 - 24 - 6)
            offset = 0
            chunk_idx = 0
            while offset < len(adpcm):
                chunk = adpcm[offset : offset + chunk_payload_max]
                chunk_idx += 1
                want_ack = (chunk_idx % 6 == 0) or (offset + len(chunk) >= len(adpcm))
                chunk_frame = build_audio_stream_chunk_frame(
                    stream_id=stream_id,
                    offset=offset,
                    chunk=chunk,
                    request_ack=want_ack,
                    request_id=20,
                    sequence=seq,
                )
                seq += 1
                for pkt in encode_fragments(chunk_frame, frame_id=fid, packet_capacity=pkt_cap):
                    # Use WRITE_NO_RSP for fast streaming when available!
                    await write_pkt(pkt, want_ack)
                fid = (fid % 0xFFFF) + 1
                offset += len(chunk)
                if want_ack:
                    ack = parse_audio_stream_ack(
                        await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S),
                        stream_id,
                    )
                    if ack.status != 0:
                        return {"speak_status": ack.status, "sent_bytes": ack.received_bytes}

            end_frame = build_audio_stream_end_frame(
                stream_id=stream_id, crc32=crc, request_id=20, sequence=seq
            )
            for pkt in encode_fragments(end_frame, frame_id=fid, packet_capacity=pkt_cap):
                await write_pkt(pkt, True)
            end_ack = parse_audio_stream_ack(
                await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S),
                stream_id,
            )
            return {
                "speak_status": end_ack.status,
                "bytes": len(adpcm),
                "received_bytes": end_ack.received_bytes,
            }

        return await self.async_sync(
            force=False,
            trigger_reason="speak",
            connect_override=True,
            refresh_payloads=False,
            post_sync_action=_after_sync,
        )

    def _collect_climate_card_inputs(self, title_override: str = "") -> tuple[str, list[float], list[RoomReading]]:
        """Gather live HA room temperature/humidity sensors + weather for Panel D."""
        temps: dict[str, tuple[str, float]] = {}
        humids: dict[str, float] = {}
        pm25: float | None = None
        for st in self.hass.states.async_all("sensor"):
            eid = st.entity_id
            if st.state in ("unknown", "unavailable", "", "none"):
                continue
            try:
                val = float(st.state)
            except (TypeError, ValueError):
                continue
            dc = str(st.attributes.get("device_class") or "").lower()
            unit = str(st.attributes.get("unit_of_measurement") or "")
            friendly = str(st.attributes.get("friendly_name") or eid.split(".", 1)[-1])
            stem = friendly.split(" ")[0][:10]
            if dc == "temperature" or "°C" in unit:
                if "note4" not in eid.lower():
                    temps[stem] = (friendly[:11], val)
            elif dc == "humidity" or unit == "%":
                if "battery" not in eid.lower() and "note4" not in eid.lower():
                    humids[stem] = val
            elif dc == "pm25" or "pm2" in eid.lower():
                pm25 = val

        rooms: list[RoomReading] = []
        samples: list[float] = []
        for stem, (name, temp_val) in list(temps.items())[:2]:
            h_val = humids.get(stem)
            sec = f"RH {h_val:.0f}%" if h_val is not None else "INDOOR"
            rooms.append(RoomReading(name=name, primary=f"{temp_val:.1f}C", secondary=sec))
            samples.append(temp_val)

        if self.weather_entity:
            w_state = self.hass.states.get(self.weather_entity)
            if w_state is not None:
                w_temp = w_state.attributes.get("temperature")
                w_hum = w_state.attributes.get("humidity")
                if w_temp is not None:
                    try:
                        wt = float(w_temp)
                        samples.append(wt)
                        if len(rooms) < 3:
                            sec = f"RH {float(w_hum):.0f}%" if w_hum is not None else str(w_state.state)[:10]
                            rooms.append(RoomReading(name="OUTDOOR", primary=f"{wt:.1f}C", secondary=sec))
                    except (TypeError, ValueError):
                        pass

        if pm25 is not None and len(rooms) < 3:
            qual = "GOOD" if pm25 <= 35 else ("FAIR" if pm25 <= 75 else "HIGH")
            rooms.append(RoomReading(name="AIR PM2.5", primary=f"{pm25:.0f}", secondary=qual))
        elif len(rooms) < 3 and self.last_panel_temp_c is not None:
            rooms.append(
                RoomReading(
                    name="NOTE4 TILE",
                    primary=f"{self.last_panel_temp_c:.1f}C",
                    secondary=f"BAT {self.last_battery_pct or '--'}%",
                )
            )

        # Build a smooth 13-point diurnal curve anchored on the live temperature when
        # recorder history isn't queried inline (keeps zero DB overhead on sync).
        anchor = samples[0] if samples else 22.0
        offsets = (-1.1, -1.4, -1.6, -1.3, -0.8, -0.1, 0.7, 1.4, 1.8, 1.3, 0.6, 0.2, 0.0)
        curve = [round(anchor + d, 1) for d in offsets]
        title = title_override.strip() or "HOME CLIMATE 24H"
        return title, curve, rooms

    async def async_push_card_image(
        self,
        *,
        mode: str = "climate_24h",
        image_path: str = "",
        title: str = "",
        clear: bool = False,
        auto_focus: bool = True,
    ) -> dict[str, Any]:
        """Render or load a 400x300 1bpp card, PackBits-RLE compress, and stream over BLE."""
        revision = int(time.time()) & 0xFFFFFFFF
        stream_id = secrets.randbelow(0xFFFE) + 1

        if clear:
            rle = b""
            crc = 0
        else:
            if mode == "image" and image_path.strip():
                raw_1bpp = await self.hass.async_add_executor_job(
                    render_image_file_1bpp, image_path.strip()
                )
            else:
                card_title, curve, rooms = self._collect_climate_card_inputs(title)
                raw_1bpp = render_climate_card_1bpp(
                    title=card_title, badge="HA PUSH", samples=curve, rooms=rooms
                )
            if len(raw_1bpp) != CARD_BITMAP_BYTES:
                raise ProtocolError(f"unexpected card bitmap size: {len(raw_1bpp)}")
            rle = encode_packbits_rle(raw_1bpp)
            if len(rle) > MAX_CARD_STREAM_BYTES:
                raise ProtocolError(
                    f"compressed card exceeds BLE stream budget ({len(rle)} > {MAX_CARD_STREAM_BYTES})"
                )
            crc = zlib.crc32(rle) & 0xFFFFFFFF

        async def _after_sync(
            write_pkt: Callable[[bytes, bool], Awaitable[None]],
            incoming: asyncio.Queue[Frame],
            pkt_cap: int,
            seq: int,
            fid: int,
        ) -> dict[str, Any]:
            begin_frame = build_card_stream_begin_frame(
                stream_id=stream_id,
                revision=revision,
                total_bytes=len(rle),
                crc32=crc,
                auto_focus=auto_focus,
                clear=clear,
                request_id=30,
                sequence=seq,
            )
            seq += 1
            for pkt in encode_fragments(begin_frame, frame_id=fid, packet_capacity=pkt_cap):
                await write_pkt(pkt, True)
            fid = (fid % 0xFFFF) + 1
            begin_ack = parse_card_stream_ack(
                await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S),
                stream_id,
            )
            if clear or begin_ack.status != 0:
                return {
                    "card_status": begin_ack.status,
                    "rle_bytes": len(rle),
                    "revision": revision,
                }

            chunk_size = min(1024, max(128, (pkt_cap - 8) * 4 - 36))
            offset = 0
            chunks_since_ack = 0
            while offset < len(rle):
                chunk = rle[offset : offset + chunk_size]
                chunks_since_ack += 1
                want_ack = (chunks_since_ack >= 6) or (offset + len(chunk) >= len(rle))
                if want_ack:
                    chunks_since_ack = 0
                chunk_frame = build_card_stream_chunk_frame(
                    stream_id=stream_id,
                    offset=offset,
                    chunk=chunk,
                    request_ack=want_ack,
                    request_id=30,
                    sequence=seq,
                )
                seq += 1
                for pkt in encode_fragments(chunk_frame, frame_id=fid, packet_capacity=pkt_cap):
                    await write_pkt(pkt, want_ack)
                fid = (fid % 0xFFFF) + 1
                offset += len(chunk)
                if want_ack:
                    ack = parse_card_stream_ack(
                        await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S),
                        stream_id,
                    )
                    if ack.status != 0:
                        return {
                            "card_status": ack.status,
                            "sent_bytes": ack.received_bytes,
                            "revision": revision,
                        }

            end_frame = build_card_stream_end_frame(
                stream_id=stream_id, crc32=crc, request_id=30, sequence=seq
            )
            for pkt in encode_fragments(end_frame, frame_id=fid, packet_capacity=pkt_cap):
                await write_pkt(pkt, True)
            end_ack = parse_card_stream_ack(
                await asyncio.wait_for(incoming.get(), timeout=GATT_FRAME_TIMEOUT_S),
                stream_id,
            )
            return {
                "card_status": end_ack.status,
                "rle_bytes": len(rle),
                "received_bytes": end_ack.received_bytes,
                "revision": revision,
            }

        return await self.async_sync(
            force=False,
            trigger_reason="push_card_image",
            connect_override=True,
            refresh_payloads=False,
            post_sync_action=_after_sync,
        )

    async def async_sync(
        self,
        *,
        force: bool = False,
        trigger_reason: str = "manual",
        connect_override: bool = False,
        refresh_payloads: bool = True,
        post_sync_action: Callable[
            [Callable[[bytes, bool], Awaitable[None]], asyncio.Queue[Frame], int, int, int],
            Awaitable[dict[str, Any]],
        ]
        | None = None,
    ) -> dict[str, Any]:
        """Connect to Note4 via HA's Bluetooth connection manager and push updates."""
        from bleak import BleakClient
        from bleak_retry_connector import establish_connection
        from homeassistant.components import bluetooth
        from homeassistant.util import dt as dt_util

        async with self._lock:
            last_info_fn = getattr(bluetooth, "async_last_service_info", None)
            if callable(last_info_fn):
                latest_info = last_info_fn(self.hass, self.mac, connectable=True)
                if latest_info is not None:
                    latest_beacon = extract_n4hab_beacon(latest_info)
                    if latest_beacon is not None:
                        self._update_beacon_state(latest_beacon)
                        self._reconcile_beacon_resets(latest_beacon)

            if refresh_payloads:
                await self.async_refresh_payloads(force=force)
            due, reason = self.state.sync_due(self.clock_sync_interval, force=force)
            if not due and self._enrollment_proof is None:
                if connect_override or self.clock_invalid or self.low_batt_recovery:
                    reason = (
                        "beacon_clock_invalid"
                        if self.clock_invalid
                        else (
                            "beacon_low_batt_recovery"
                            if self.low_batt_recovery
                            else "beacon_override"
                        )
                    )
                else:
                    self.status = "up_to_date"
                    self._notify_listeners()
                    return {"skipped": True, "reason": reason}

            ble_device = bluetooth.async_ble_device_from_address(
                self.hass, self.mac, connectable=True
            )
            if ble_device is None:
                self.status = "waiting_for_device"
                self.last_error = "Note4 not currently advertising as connectable"
                self._next_allowed_attempt_mono = (
                    0.0
                    if trigger_reason.startswith("send_alert")
                    else time.monotonic() + MIN_SYNC_COOLDOWN_S
                )
                self._notify_listeners()
                return {"skipped": True, "reason": "not_advertising"}

            self.status = "syncing"
            self.last_sync_reason = f"{trigger_reason}({reason})"
            self._notify_listeners()

            client: Any = None
            try:
                client = await establish_connection(
                    BleakClient,
                    ble_device,
                    name=f"Note4 {self.mac}",
                    max_attempts=2,
                    use_services_cache=True,
                )
                reassembler = FragmentReassembler()
                incoming: asyncio.Queue[Frame] = asyncio.Queue()

                def _on_notify(_sender: Any, data: bytearray) -> None:
                    try:
                        complete = reassembler.accept(bytes(data))
                        if complete is not None:
                            incoming.put_nowait(decode_frame(complete))
                    except ProtocolError as exc:
                        _LOGGER.warning("Dropping malformed Note4 BLE packet: %s", exc)

                mtu = await acquire_client_mtu(client)
                self.last_ble_mtu = mtu
                packet_capacity = max(20, mtu - 3)
                can_write_no_rsp = False
                try:
                    chr_obj = client.services.get_characteristic(PHONE_TO_NOTE_UUID)
                    can_write_no_rsp = bool(
                        chr_obj and "write-without-response" in getattr(chr_obj, "properties", ())
                    )
                except Exception:
                    can_write_no_rsp = False

                await client.start_notify(NOTE_TO_PHONE_UUID, _on_notify)
                try:
                    async def _write(pkt: bytes) -> None:
                        await client.write_gatt_char(PHONE_TO_NOTE_UUID, pkt, response=True)

                    async def _write_opt(pkt: bytes, require_response: bool) -> None:
                        use_rsp = require_response or (not can_write_no_rsp)
                        await client.write_gatt_char(PHONE_TO_NOTE_UUID, pkt, response=use_rsp)

                    clock = build_local_clock_sample(dt_util.now())
                    hub_hmac: bytes | None = None
                    if self._hub_psk is not None and self.boot_nonce != 0:
                        hub_hmac = compute_hub_hmac(
                            self._hub_psk,
                            self.mac,
                            self.boot_nonce,
                            self.state.companion_id,
                            clock.unix_milliseconds,
                        )

                    result = await run_gatt_sync_exchange(
                        write_packet=_write,
                        incoming_frames=incoming,
                        state=self.state,
                        packet_capacity=packet_capacity,
                        clock_sample=clock,
                        enrollment_proof=self._enrollment_proof,
                        hub_hmac=hub_hmac,
                    )
                    self._ingest_hello_ack_telemetry(result.get("telemetry"))
                    if post_sync_action is not None:
                        extra = await post_sync_action(
                            _write_opt,
                            incoming,
                            packet_capacity,
                            int(result.get("next_sequence", 2)),
                            int(result.get("next_frame_id", 2)),
                        )
                        result.update(extra)
                finally:
                    try:
                        await client.stop_notify(NOTE_TO_PHONE_UUID)
                    except Exception:
                        pass

                # Single-use enrollment proof consumed on success
                self._enrollment_proof = None
                self.clock_invalid = False
                self.low_batt_recovery = False
                self._backoff_s = INITIAL_BACKOFF_S
                self._next_allowed_attempt_mono = time.monotonic() + MIN_SYNC_COOLDOWN_S
                self.last_sync_at = datetime.now(timezone.utc)
                self.last_error = None
                self.status = "synced"
                await self._save_state()
                self._notify_listeners()
                _LOGGER.info(
                    "Note4 BLE sync succeeded (%s): pushed=%s offset=%ds",
                    self.mac,
                    [f"0x{k:04x}@r{r}" for k, r in result["pushed"]],
                    result["utc_offset_seconds"],
                )
                return result

            except ProtocolError as exc:
                self.last_error = str(exc)
                # Auth/enrollment rejection: back off to MAX_BACKOFF_S so we don't spam BlueZ
                self.status = "auth_required" if "hello_rejected" in str(exc) else "protocol_error"
                self._next_allowed_attempt_mono = time.monotonic() + MAX_BACKOFF_S
                _LOGGER.warning(
                    "Note4 BLE protocol error (%s): %s (backing off %ds)",
                    self.mac,
                    exc,
                    int(MAX_BACKOFF_S),
                )
                self._notify_listeners()
                return {"error": str(exc)}

            except Exception as exc:
                self.last_error = str(exc)
                self.status = "connect_error"
                self._next_allowed_attempt_mono = time.monotonic() + self._backoff_s
                self._backoff_s = min(MAX_BACKOFF_S, self._backoff_s * 2.0)
                _LOGGER.warning(
                    "Note4 BLE sync error (%s): %s (retry after %ds)",
                    self.mac,
                    exc,
                    int(self._backoff_s),
                )
                self._notify_listeners()
                return {"error": str(exc)}

            finally:
                if client is not None:
                    try:
                        if client.is_connected:
                            await client.disconnect()
                    except Exception:
                        pass
