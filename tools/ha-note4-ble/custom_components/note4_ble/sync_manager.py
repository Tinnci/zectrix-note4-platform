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

from .const import (
    CONNECT_TIMEOUT_S,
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
    HELLO_ACK_STATUS_OK,
    N4HAB_BEACON_SERVICE_UUID,
    N4HAB_BEACON_SHORT_UUID,
    NOTE_TO_PHONE_UUID,
    PHONE_TO_NOTE_UUID,
    TODO_SYNC_KEY,
    WEATHER_MAX_TTL_SECONDS,
    WEATHER_SYNC_KEY,
    ClockSample,
    FragmentReassembler,
    Frame,
    N4HabBeacon,
    ProtocolError,
    SyncCursor,
    SyncReply,
    TodoItem,
    TodoSnapshot,
    WeatherSnapshot,
    build_durable_state_put_frame,
    build_hello_frame,
    compute_hub_hmac,
    decode_frame,
    encode_fragments,
    encode_todo_snapshot,
    encode_weather_snapshot,
    ha_condition_to_wmo,
    parse_durable_ack,
    parse_hello_ack,
    parse_hub_psk,
    parse_n4hab_beacon,
    sanitize_utf8_text,
)

_LOGGER = logging.getLogger(__name__)


def normalize_mac(mac: str) -> str:
    return mac.strip().upper()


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
                self.keys[key] = {
                    "revision": int(entry.get("revision", 0)),
                    "acked_revision": int(entry.get("acked_revision", 0)),
                    "content_hash": str(entry.get("content_hash", "")),
                    "payload_hex": str(entry.get("payload_hex", "")),
                    "updated_at": int(entry.get("updated_at", 0)),
                    "expires_at": int(entry.get("expires_at", 0)),
                }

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
    cap = max(9, min(packet_capacity, 244))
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
    }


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

        # Latest N4-HAB v1 0xFC4E beacon state
        self.last_beacon: N4HabBeacon | None = None
        self.boot_nonce: int = 0
        self.battery_pct: int | None = None
        self.clock_invalid: bool | None = None
        self.low_batt_recovery: bool | None = None
        self.todo_rev_lo: int | None = None
        self.weather_rev_lo: int | None = None

        # Diagnostic properties surfaced to sensor.note4_ble_status
        self.status: str = "initializing"
        self.last_error: str | None = None
        self.last_sync_at: datetime | None = None
        self.last_seen_at: datetime | None = None
        self.last_rssi: int | None = None
        self.todo_item_count: int = 0
        self.last_sync_reason: str | None = None

    @property
    def hub_psk_configured(self) -> bool:
        return self._hub_psk is not None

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
        self.boot_nonce = beacon.boot_nonce
        self.battery_pct = beacon.battery_pct
        self.clock_invalid = beacon.clock_invalid
        self.low_batt_recovery = beacon.low_batt_recovery
        self.todo_rev_lo = beacon.todo_rev_lo
        self.weather_rev_lo = beacon.weather_rev_lo

    def _reconcile_beacon_resets(self, beacon: N4HabBeacon) -> None:
        """Reset acked_revision=0 if Note4 reports rev_lo==0 (or rolled-back rev) after flash/reset."""
        for key, beacon_rev_lo in (
            (TODO_SYNC_KEY, beacon.todo_rev_lo),
            (WEATHER_SYNC_KEY, beacon.weather_rev_lo),
        ):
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

    def should_connect_for_beacon(
        self,
        beacon: N4HabBeacon,
        *,
        now: int | None = None,
    ) -> tuple[bool, str]:
        """Smart Connect Decision (Zero-Connection Idle Optimization) for N4-HAB v1."""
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
            urgent = beacon.clock_invalid or beacon.low_batt_recovery
            self._active_task = self.hass.async_create_task(
                self.async_sync(
                    force=False,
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
                snap = parse_ha_weather_state(
                    st.state,
                    dict(st.attributes),
                    place_override=self.weather_place,
                    ttl_seconds=self.weather_ttl,
                    now=now_ts,
                )
                if snap is not None and self.state.update_weather(
                    snap, now=now_ts, force=force
                ):
                    any_changed = True

        if any_changed:
            await self._save_state()
        return any_changed

    async def async_sync(
        self,
        *,
        force: bool = False,
        trigger_reason: str = "manual",
        connect_override: bool = False,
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
                self._next_allowed_attempt_mono = time.monotonic() + MIN_SYNC_COOLDOWN_S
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

                mtu = getattr(client, "mtu_size", 23) or 23
                packet_capacity = max(20, int(mtu) - 3)

                await client.start_notify(NOTE_TO_PHONE_UUID, _on_notify)
                try:
                    async def _write(pkt: bytes) -> None:
                        await client.write_gatt_char(PHONE_TO_NOTE_UUID, pkt, response=True)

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
