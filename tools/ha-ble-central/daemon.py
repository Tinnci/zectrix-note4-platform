#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.11"
# dependencies = [
#   "bleak>=0.22.0",
# ]
# ///
"""Home Assistant BLE Central Sync Daemon for Note4.

Polls Home Assistant REST API for To-Do (`todo.*`) and optional Weather
(`weather.*`) entities, watches for Note4 BLE advertisements via BlueZ/Bleak,
and pushes ClockSample + DurableState (`0x0103` To-Do, `0x0102` Weather)
over Note4's GATT companion protocol (~1 s connection window).
"""

from __future__ import annotations

import argparse
import asyncio
from dataclasses import dataclass
from datetime import datetime
import logging
import os
from pathlib import Path
import signal
import sys
import time
from typing import Any, Awaitable, Callable

# Ensure sibling modules are importable when invoked as a script.
_SCRIPT_DIR = Path(__file__).resolve().parent
if str(_SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(_SCRIPT_DIR))

from ha_client import (
    DEFAULT_WEATHER_TTL_SECONDS,
    HomeAssistantClient,
    HomeAssistantError,
    SyncStateStore,
)
from protocol import (
    HELLO_ACK_STATUS_OK,
    NOTE_TO_PHONE_UUID,
    PHONE_TO_NOTE_UUID,
    SERVICE_UUID,
    TODO_SYNC_KEY,
    WEATHER_SYNC_KEY,
    ClockSample,
    FragmentReassembler,
    Frame,
    ProtocolError,
    SyncReply,
    build_durable_state_put_frame,
    build_hello_frame,
    decode_frame,
    encode_fragments,
    parse_durable_ack,
    parse_hello_ack,
)

DEFAULT_NOTE4_MAC = "44:B1:76:AF:F2:42"
DEFAULT_HA_URL = "http://127.0.0.1:8123"
DEFAULT_STATE_FILE = str(Path.home() / ".local" / "state" / "note4-ha-ble" / "state.json")
DEFAULT_POLL_INTERVAL_SECONDS = 30.0
DEFAULT_CLOCK_SYNC_INTERVAL_SECONDS = 3600
DEFAULT_SCAN_TIMEOUT_SECONDS = 12.0
DEFAULT_FRAME_TIMEOUT_SECONDS = 5.0
DEFAULT_ATT_MTU = 23

LOG = logging.getLogger("note4.ha_ble")


@dataclass(frozen=True)
class DaemonConfig:
    ha_url: str
    ha_token: str
    todo_entity: str | None
    weather_entity: str | None
    weather_place: str | None
    weather_ttl_seconds: int
    note4_mac: str
    state_file: Path
    companion_id_override: bytes | None
    enrollment_proof: tuple[int, bytes] | None
    adapter: str | None
    poll_interval_seconds: float
    clock_sync_interval_seconds: int
    scan_timeout_seconds: float
    once: bool
    dry_run: bool
    force: bool


def current_clock_sample(now_dt: datetime | None = None) -> ClockSample:
    """Build a ClockSample using the host's local timezone offset (e.g. +28800 for CST+0800)."""
    if now_dt is None:
        local_dt = datetime.now().astimezone()
    elif now_dt.tzinfo is None:
        local_dt = now_dt.astimezone()
    else:
        local_dt = now_dt
    offset = local_dt.utcoffset()
    offset_seconds = int(offset.total_seconds()) if offset is not None else 0
    unix_ms = int(local_dt.timestamp() * 1000)
    return ClockSample(unix_milliseconds=unix_ms, utc_offset_seconds=offset_seconds)


def sync_is_due(
    store: SyncStateStore,
    clock_sync_interval_seconds: int,
    *,
    now: int | None = None,
    force: bool = False,
) -> tuple[bool, str]:
    """Return (due, reason) deciding whether a BLE connection is needed."""
    if force:
        return True, "forced"
    pending = store.pending_items()
    if pending:
        keys = ",".join(f"0x{k:04x}@r{rev}" for k, rev, _ in pending)
        return True, f"pending_durable({keys})"
    ts = int(now if now is not None else time.time())
    if store.last_clock_sync_at == 0 or (ts - store.last_clock_sync_at) >= clock_sync_interval_seconds:
        return True, "clock_sync_due"
    return False, "up_to_date"


def poll_home_assistant(
    client: HomeAssistantClient,
    store: SyncStateStore,
    config: DaemonConfig,
    *,
    now: int | None = None,
) -> list[str]:
    """Fetch configured HA entities and update local state store. Returns change notes."""
    ts = int(now if now is not None else time.time())
    changes: list[str] = []

    if config.todo_entity:
        items = client.fetch_todo_items(config.todo_entity)
        changed = store.update_todo(items, now=ts, force=config.force)
        st = store.keys.get(TODO_SYNC_KEY)
        if changed and st is not None:
            changes.append(
                f"todo(0x0103) updated: {len(items)} items, rev={st.revision}, bytes={len(st.payload_bytes())}"
            )
        else:
            LOG.debug("todo(0x0103) unchanged (%d items)", len(items))

    if config.weather_entity:
        weather = client.fetch_weather_snapshot(
            config.weather_entity,
            place_override=config.weather_place,
            ttl_seconds=config.weather_ttl_seconds,
            now=ts,
        )
        changed = store.update_weather(weather, now=ts, force=config.force)
        st = store.keys.get(WEATHER_SYNC_KEY)
        if changed and st is not None:
            changes.append(
                f"weather(0x0102) updated: {weather.place} {weather.deci_celsius / 10:.1f}C "
                f"wmo={weather.code}, rev={st.revision}, bytes={len(st.payload_bytes())}"
            )
        else:
            LOG.debug("weather(0x0102) unchanged")

    return changes


async def run_sync_protocol(
    write_packet: Callable[[bytes], Awaitable[None]],
    incoming_frames: asyncio.Queue[Frame],
    store: SyncStateStore,
    *,
    packet_capacity: int = 20,
    clock_sample: ClockSample | None = None,
    enrollment_proof: tuple[int, bytes] | None = None,
    frame_timeout: float = DEFAULT_FRAME_TIMEOUT_SECONDS,
    request_id: int | None = None,
) -> dict[str, Any]:
    """Execute Hello -> HelloAck -> DurableStatePut* -> DurableAck* over an active GATT link."""
    cap = max(9, min(packet_capacity, 244))
    next_frame_id = 1

    async def send_frame(raw_frame: bytes) -> None:
        nonlocal next_frame_id
        packets = encode_fragments(raw_frame, next_frame_id, cap)
        next_frame_id = 1 if next_frame_id == 0xFFFF else next_frame_id + 1
        for pkt in packets:
            await write_packet(pkt)

    hello_req_id = request_id if request_id is not None else (int(time.time()) & 0x7FFFFFFF) or 1
    clock = clock_sample or current_clock_sample()
    cursors = store.build_sync_cursors()

    hello_frame = build_hello_frame(
        request_id=hello_req_id,
        companion_id=store.companion_id,
        cursors=cursors,
        clock_sample=clock,
        enrollment_proof=enrollment_proof,
    )
    LOG.debug(
        "Sending Hello req=%d cursors=%d clock_offset=%ds",
        hello_req_id,
        len(cursors),
        clock.utc_offset_seconds,
    )
    await send_frame(hello_frame)

    ack_frame = await asyncio.wait_for(incoming_frames.get(), timeout=frame_timeout)
    hello_ack = parse_hello_ack(ack_frame, expected_request_id=hello_req_id)
    if hello_ack.status != HELLO_ACK_STATUS_OK or not hello_ack.peer_authorized:
        raise ProtocolError(
            f"Note4 rejected Hello: status={hello_ack.status} "
            f"authorized={hello_ack.peer_authorized} error_reason={hello_ack.error_reason}"
        )

    # Reconcile any keys Note4 already applied according to HelloAck cursors.
    for peer_cursor in hello_ack.cursors:
        if peer_cursor.inbound_applied > 0 and peer_cursor.key in store.keys:
            if peer_cursor.inbound_applied > store.keys[peer_cursor.key].acked_revision:
                store.mark_acked(peer_cursor.key, peer_cursor.inbound_applied)

    store.mark_clock_synced()

    pushed: list[tuple[int, int]] = []
    sequence = 2  # Hello used sequence=1; durable state frames must be strictly increasing.
    for key, revision, payload in store.pending_items():
        put_frame = build_durable_state_put_frame(
            key=key, revision=revision, value=payload, sequence=sequence
        )
        LOG.info(
            "Pushing durable key=0x%04x rev=%d size=%dB seq=%d",
            key,
            revision,
            len(payload),
            sequence,
        )
        await send_frame(put_frame)

        reply_frame = await asyncio.wait_for(incoming_frames.get(), timeout=frame_timeout)
        ack = parse_durable_ack(reply_frame)
        if ack.sequence != sequence or ack.key != key or ack.revision != revision:
            raise ProtocolError(
                f"Mismatched DurableAck: expected (seq={sequence}, key=0x{key:04x}, rev={revision}), "
                f"got (seq={ack.sequence}, key=0x{ack.key:04x}, rev={ack.revision})"
            )
        if ack.result != SyncReply.ACCEPTED:
            raise ProtocolError(
                f"Note4 NACKed key=0x{key:04x} rev={revision}: result={ack.result.name}"
            )
        store.mark_acked(key, revision)
        pushed.append((key, revision))
        sequence += 1

    return {
        "clock_synced": True,
        "utc_offset_seconds": clock.utc_offset_seconds,
        "pushed": pushed,
    }


async def sync_via_ble(
    store: SyncStateStore,
    config: DaemonConfig,
) -> dict[str, Any] | None:
    """Scan for Note4, connect, run sync protocol, and disconnect cleanly."""
    from bleak import BleakClient, BleakScanner  # Lazy import for stdlib-only unit tests

    target_mac = config.note4_mac.upper()
    target_service = SERVICE_UUID.lower()

    def _matches(device: Any, adv_data: Any) -> bool:
        if getattr(device, "address", "").upper() == target_mac:
            return True
        uuids = [u.lower() for u in (getattr(adv_data, "service_uuids", None) or [])]
        return target_service in uuids

    scanner_kwargs: dict[str, Any] = {"timeout": config.scan_timeout_seconds}
    if config.adapter:
        scanner_kwargs["adapter"] = config.adapter

    LOG.debug(
        "Scanning for Note4 (mac=%s or svc=%s, timeout=%.1fs)...",
        target_mac,
        target_service,
        config.scan_timeout_seconds,
    )
    device = await BleakScanner.find_device_by_filter(_matches, **scanner_kwargs)
    if device is None:
        LOG.info("Note4 not advertising within %.1fs; will retry next cycle", config.scan_timeout_seconds)
        return None

    LOG.info("Detected Note4 at %s (name=%s); connecting...", device.address, device.name)
    started = time.monotonic()

    reassembler = FragmentReassembler()
    incoming_frames: asyncio.Queue[Frame] = asyncio.Queue()

    def _on_notify(_sender: Any, data: bytearray) -> None:
        try:
            complete = reassembler.accept(bytes(data))
            if complete is not None:
                frame = decode_frame(complete)
                incoming_frames.put_nowait(frame)
        except ProtocolError as exc:
            LOG.warning("Dropping malformed notification packet: %s", exc)

    client_kwargs: dict[str, Any] = {"timeout": 10.0}
    if config.adapter:
        client_kwargs["adapter"] = config.adapter

    async with BleakClient(device, **client_kwargs) as client:
        mtu = getattr(client, "mtu_size", DEFAULT_ATT_MTU) or DEFAULT_ATT_MTU
        packet_capacity = max(20, int(mtu) - 3)
        LOG.debug("Connected to Note4 (mtu=%d, packet_capacity=%d)", mtu, packet_capacity)

        await client.start_notify(NOTE_TO_PHONE_UUID, _on_notify)
        try:
            async def _write(pkt: bytes) -> None:
                await client.write_gatt_char(PHONE_TO_NOTE_UUID, pkt, response=True)

            result = await run_sync_protocol(
                write_packet=_write,
                incoming_frames=incoming_frames,
                store=store,
                packet_capacity=packet_capacity,
                enrollment_proof=config.enrollment_proof,
            )
        finally:
            try:
                await client.stop_notify(NOTE_TO_PHONE_UUID)
            except Exception:
                pass

    elapsed_ms = int((time.monotonic() - started) * 1000)
    result["elapsed_ms"] = elapsed_ms
    LOG.info(
        "BLE sync complete in %dms (clock_offset=%+ds, pushed=%s)",
        elapsed_ms,
        result["utc_offset_seconds"],
        [f"0x{k:04x}@r{r}" for k, r in result["pushed"]],
    )
    return result


def _parse_hex_16(raw: str | None, name: str) -> bytes | None:
    if not raw:
        return None
    cleaned = raw.strip().replace("-", "").replace(":", "")
    try:
        data = bytes.fromhex(cleaned)
    except ValueError as exc:
        raise ValueError(f"{name} must be 32 hex chars (16 bytes)") from exc
    if len(data) != 16:
        raise ValueError(f"{name} must be exactly 16 bytes")
    return data


def build_config(argv: list[str] | None = None) -> DaemonConfig:
    parser = argparse.ArgumentParser(
        description="Home Assistant BLE Central Sync Daemon for Note4"
    )
    parser.add_argument(
        "--ha-url", default=os.environ.get("HA_URL", DEFAULT_HA_URL),
        help="Home Assistant base URL (env: HA_URL)",
    )
    parser.add_argument(
        "--ha-token", default=os.environ.get("HA_TOKEN", ""),
        help="Home Assistant Long-Lived Access Token (env: HA_TOKEN)",
    )
    parser.add_argument(
        "--todo-entity", default=os.environ.get("HA_TODO_ENTITY", ""),
        help="Home Assistant todo.* entity ID (env: HA_TODO_ENTITY)",
    )
    parser.add_argument(
        "--weather-entity", default=os.environ.get("HA_WEATHER_ENTITY", ""),
        help="Optional Home Assistant weather.* entity ID (env: HA_WEATHER_ENTITY)",
    )
    parser.add_argument(
        "--weather-place", default=os.environ.get("HA_WEATHER_PLACE", ""),
        help="Optional override for weather place label (env: HA_WEATHER_PLACE)",
    )
    parser.add_argument(
        "--weather-ttl",
        type=int,
        default=int(os.environ.get("HA_WEATHER_TTL_SECONDS", DEFAULT_WEATHER_TTL_SECONDS)),
        help="Weather snapshot TTL in seconds, max 21600 (env: HA_WEATHER_TTL_SECONDS)",
    )
    parser.add_argument(
        "--mac", default=os.environ.get("NOTE4_BLE_MAC", DEFAULT_NOTE4_MAC),
        help=f"Note4 BLE MAC address (env: NOTE4_BLE_MAC, default: {DEFAULT_NOTE4_MAC})",
    )
    parser.add_argument(
        "--state-file", default=os.environ.get("NOTE4_STATE_FILE", DEFAULT_STATE_FILE),
        help="Local JSON state file path (env: NOTE4_STATE_FILE)",
    )
    parser.add_argument(
        "--companion-id", default=os.environ.get("NOTE4_COMPANION_ID", ""),
        help="Optional 16-byte hex companion identity (env: NOTE4_COMPANION_ID)",
    )
    parser.add_argument(
        "--enroll-gen",
        type=int,
        default=int(os.environ["NOTE4_ENROLL_GEN"]) if os.environ.get("NOTE4_ENROLL_GEN") else None,
        help="One-time NFC enrollment generation u32 (env: NOTE4_ENROLL_GEN)",
    )
    parser.add_argument(
        "--enroll-token", default=os.environ.get("NOTE4_ENROLL_TOKEN", ""),
        help="One-time 16-byte hex enrollment token (env: NOTE4_ENROLL_TOKEN)",
    )
    parser.add_argument(
        "--adapter", default=os.environ.get("BLE_ADAPTER", ""),
        help="Optional BlueZ HCI adapter name, e.g. hci0 (env: BLE_ADAPTER)",
    )
    parser.add_argument(
        "--poll-interval",
        type=float,
        default=float(os.environ.get("HA_POLL_INTERVAL_SECONDS", DEFAULT_POLL_INTERVAL_SECONDS)),
        help="Seconds between Home Assistant polls (default: 30)",
    )
    parser.add_argument(
        "--clock-interval",
        type=int,
        default=int(os.environ.get("CLOCK_SYNC_INTERVAL_SECONDS", DEFAULT_CLOCK_SYNC_INTERVAL_SECONDS)),
        help="Seconds between periodic clock syncs (default: 3600)",
    )
    parser.add_argument(
        "--scan-timeout",
        type=float,
        default=float(os.environ.get("BLE_SCAN_TIMEOUT_SECONDS", DEFAULT_SCAN_TIMEOUT_SECONDS)),
        help="Seconds to scan for Note4 BLE advertisement (default: 12)",
    )
    parser.add_argument(
        "--once", action="store_true",
        help="Run a single poll/sync cycle and exit",
    )
    parser.add_argument(
        "--dry-run", action="store_true",
        help="Poll Home Assistant and compute payloads without BLE scanning/connecting",
    )
    parser.add_argument(
        "--force", action="store_true",
        help="Force revision bump and BLE sync even when content is unchanged",
    )
    parser.add_argument(
        "-v", "--verbose", action="store_true",
        help="Enable debug logging",
    )
    args = parser.parse_args(argv)

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s [%(name)s] %(message)s",
    )

    companion_id_override = _parse_hex_16(args.companion_id or None, "NOTE4_COMPANION_ID")
    enroll_token = _parse_hex_16(args.enroll_token or None, "NOTE4_ENROLL_TOKEN")
    enrollment_proof: tuple[int, bytes] | None = None
    if args.enroll_gen is not None or enroll_token is not None:
        if args.enroll_gen is None or enroll_token is None:
            raise ValueError("Both --enroll-gen and --enroll-token are required for enrollment")
        enrollment_proof = (args.enroll_gen, enroll_token)

    return DaemonConfig(
        ha_url=args.ha_url,
        ha_token=args.ha_token,
        todo_entity=args.todo_entity.strip() or None,
        weather_entity=args.weather_entity.strip() or None,
        weather_place=args.weather_place.strip() or None,
        weather_ttl_seconds=args.weather_ttl,
        note4_mac=args.mac.strip(),
        state_file=Path(args.state_file),
        companion_id_override=companion_id_override,
        enrollment_proof=enrollment_proof,
        adapter=args.adapter.strip() or None,
        poll_interval_seconds=max(1.0, args.poll_interval),
        clock_sync_interval_seconds=max(60, args.clock_interval),
        scan_timeout_seconds=max(1.0, args.scan_timeout),
        once=bool(args.once),
        dry_run=bool(args.dry_run),
        force=bool(args.force),
    )


async def run_cycle(
    config: DaemonConfig,
    store: SyncStateStore,
    ha_client: HomeAssistantClient | None,
) -> bool:
    """Run one HA poll + conditional BLE sync cycle. Returns True on success."""
    if ha_client is not None:
        try:
            changes = poll_home_assistant(ha_client, store, config)
            for note in changes:
                LOG.info("%s", note)
        except HomeAssistantError as exc:
            LOG.warning("HA poll error: %s", exc)

    due, reason = sync_is_due(
        store, config.clock_sync_interval_seconds, force=config.force
    )
    if not due:
        LOG.debug("Sync not due (%s)", reason)
        return True

    if config.dry_run:
        clock = current_clock_sample()
        pending = store.pending_items()
        LOG.info(
            "[DRY-RUN] Sync due (%s): companion_id=%s clock_offset=%+ds pending=%s",
            reason,
            store.companion_id.hex(),
            clock.utc_offset_seconds,
            [(f"0x{k:04x}", r, f"{len(v)}B") for k, r, v in pending],
        )
        return True

    try:
        result = await sync_via_ble(store, config)
        return result is not None
    except Exception as exc:
        LOG.error("BLE sync failed: %s", exc)
        return False


async def run_daemon(config: DaemonConfig) -> int:
    store = SyncStateStore.load(
        config.state_file, companion_id_override=config.companion_id_override
    )
    ha_client: HomeAssistantClient | None = None
    if config.todo_entity or config.weather_entity:
        if not config.ha_token:
            LOG.error("HA_TOKEN is required when HA_TODO_ENTITY or HA_WEATHER_ENTITY is set")
            return 2
        ha_client = HomeAssistantClient(config.ha_url, config.ha_token)

    stop_event = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig_name in ("SIGINT", "SIGTERM"):
        sig = getattr(signal, sig_name, None)
        if sig is not None:
            try:
                loop.add_signal_handler(sig, stop_event.set)
            except NotImplementedError:
                pass

    LOG.info(
        "Starting Note4 HA BLE Central daemon (mac=%s, todo=%s, weather=%s, dry_run=%s, once=%s)",
        config.note4_mac,
        config.todo_entity or "-",
        config.weather_entity or "-",
        config.dry_run,
        config.once,
    )

    if config.once:
        ok = await run_cycle(config, store, ha_client)
        return 0 if ok else 1

    while not stop_event.is_set():
        await run_cycle(config, store, ha_client)
        try:
            await asyncio.wait_for(stop_event.wait(), timeout=config.poll_interval_seconds)
        except asyncio.TimeoutError:
            pass
    LOG.info("Daemon stopped cleanly")
    return 0


def main(argv: list[str] | None = None) -> int:
    try:
        config = build_config(argv)
    except ValueError as exc:
        print(f"Configuration error: {exc}", file=sys.stderr)
        return 2
    return asyncio.run(run_daemon(config))


if __name__ == "__main__":
    raise SystemExit(main())
