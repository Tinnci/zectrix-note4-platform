"""Unit tests for the Note4 E-Ink BLE Home Assistant custom integration."""

from __future__ import annotations

import asyncio
from datetime import datetime, timedelta, timezone
import hashlib
import hmac
import json
from pathlib import Path
import struct
import sys
import threading
import time
import types
import unittest

_ROOT = Path(__file__).resolve().parent
_PKG_DIR = _ROOT / "custom_components" / "note4_ble"

# Load the pure-Python submodules without triggering HA-only imports in __init__.py
for _name, _path in (
    ("custom_components", _ROOT / "custom_components"),
    ("custom_components.note4_ble", _PKG_DIR),
):
    if _name not in sys.modules:
        _mod = types.ModuleType(_name)
        _mod.__path__ = [str(_path)]  # type: ignore[attr-defined]
        sys.modules[_name] = _mod

from custom_components.note4_ble.protocol import (  # noqa: E402
    ALERT_FLAG_AUTO_FOCUS,
    ALERT_MAX_BODY_BYTES,
    ALERT_MAX_PAYLOAD_BYTES,
    ALERT_MAX_TITLE_BYTES,
    ALERT_SYNC_KEY,
    ALERT_VERSION,
    BEACON_FLAG_CLOCK_INVALID,
    BEACON_FLAG_EXTERNAL_POWER,
    BEACON_FLAG_HUB_PSK_PROVISIONED,
    BEACON_FLAG_LOW_BATT_RECOVERY,
    BEACON_FLAG_UNPAIRED,
    DURABLE_ACK_MESSAGE_TYPE,
    HELLO_ACK_PEER_AUTHORIZED_FLAG,
    HELLO_ACK_STATUS_OK,
    HELLO_ACK_STATUS_REJECTED,
    HELLO_ACK_STATUS_TYPE,
    HELLO_CLOCK_SAMPLE_TYPE,
    HELLO_COMPANION_IDENTITY_TYPE,
    HELLO_HUB_HMAC_TYPE,
    HELLO_HUB_HMAC_VALUE_SIZE,
    HUB_HMAC_TAG_SIZE,
    HUB_PSK_SIZE,
    N4HAB_BEACON_SERVICE_UUID,
    N4HAB_BEACON_SIZE,
    SYNC_TLV_KEY,
    SYNC_TLV_RESULT,
    SYNC_TLV_REVISION,
    SYNC_TLV_VALUE,
    TODO_SYNC_KEY,
    WEATHER_SYNC_KEY,
    AlertSnapshot,
    ClockSample,
    ControlMessage,
    FragmentReassembler,
    FrameFlag,
    FrameHeader,
    MessageClass,
    N4HabBeacon,
    ProtocolError,
    SyncReply,
    TodoItem,
    WeatherSnapshot,
    build_hello_frame,
    compute_hub_hmac,
    decode_alert_snapshot,
    decode_clock_sample,
    decode_frame,
    decode_tlvs,
    decode_todo_snapshot,
    encode_alert_snapshot,
    encode_frame,
    encode_tlv,
    parse_hub_psk,
    parse_n4hab_beacon,
    sanitize_utf8_multiline,
)
from custom_components.note4_ble.sync_manager import (  # noqa: E402
    DurableSyncState,
    Note4BleSyncManager,
    build_local_clock_sample,
    extract_n4hab_beacon,
    merge_todo_lists,
    parse_ha_todo_items,
    parse_ha_weather_state,
    run_gatt_sync_exchange,
    synthesize_weather_alert,
)


def _make_hello_ack(request_id: int, status: int, flags: int, error_reason: int = 0):
    payload = encode_tlv(
        HELLO_ACK_STATUS_TYPE,
        struct.pack("<BBH", status, flags, error_reason),
        required=True,
    )
    return decode_frame(
        encode_frame(
            FrameHeader(
                message_class=MessageClass.CONTROL,
                flags=int(FrameFlag.RESPONSE),
                message_type=int(ControlMessage.HELLO_ACK),
                request_id=request_id,
                sequence=1,
            ),
            payload,
        )
    )


def _make_durable_ack(sequence: int, key: int, revision: int, result: SyncReply):
    payload = (
        encode_tlv(SYNC_TLV_KEY, struct.pack("<H", key), required=True)
        + encode_tlv(SYNC_TLV_REVISION, struct.pack("<I", revision), required=True)
        + encode_tlv(SYNC_TLV_RESULT, struct.pack("<B", int(result)), required=True)
    )
    return decode_frame(
        encode_frame(
            FrameHeader(
                message_class=MessageClass.CONTROL,
                flags=int(FrameFlag.RESPONSE),
                message_type=DURABLE_ACK_MESSAGE_TYPE,
                request_id=sequence,
                sequence=sequence,
            ),
            payload,
        )
    )


class TestNote4BleIntegration(unittest.TestCase):
    def test_manifest_and_translations_valid_json(self) -> None:
        manifest = json.loads((_PKG_DIR / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["domain"], "note4_ble")
        self.assertIn("bluetooth_adapters", manifest["dependencies"])
        self.assertEqual(manifest["requirements"], [])
        for lang in ("en.json", "zh-Hans.json"):
            data = json.loads((_PKG_DIR / "translations" / lang).read_text(encoding="utf-8"))
            self.assertIn("config", data)

    def test_multi_list_todo_merge_and_dedup(self) -> None:
        resp1 = {
            "todo.dai_ban_shi_xiang": {
                "items": [
                    {"summary": "已完成的旧事", "status": "completed"},
                    {"summary": "缴费提醒", "status": "needs_action", "priority": "high"},
                ]
            }
        }
        resp2 = {
            "todo.gou_wu_qing_dan": {
                "items": [
                    {"summary": "牛奶", "status": "needs_action"},
                    {"summary": "鸡蛋", "status": "completed"},
                ]
            }
        }
        l1 = parse_ha_todo_items(resp1, "todo.dai_ban_shi_xiang")
        l2 = parse_ha_todo_items(resp2, "todo.gou_wu_qing_dan")
        merged = merge_todo_lists([l1, l2])
        self.assertEqual([i.text for i in merged], ["缴费提醒", "牛奶", "已完成的旧事", "鸡蛋"])
        self.assertEqual([i.completed for i in merged], [False, False, True, True])
        self.assertEqual(merged[0].priority, 3)

        st = DurableSyncState()
        self.assertTrue(st.update_todo(merged, now=1765620000))
        self.assertEqual(st.keys[TODO_SYNC_KEY]["revision"], 1)
        # Unchanged content must not increment revision
        self.assertFalse(st.update_todo(merged, now=1765620060))
        self.assertEqual(st.keys[TODO_SYNC_KEY]["revision"], 1)

        payload = bytes.fromhex(st.keys[TODO_SYNC_KEY]["payload_hex"])
        self.assertLessEqual(len(payload), 256)
        decoded = decode_todo_snapshot(payload)
        self.assertEqual(len(decoded.items), 4)
        self.assertEqual(decoded.items[0].text, "缴费提醒")

    def test_weather_parsing_tianqi_and_fahrenheit(self) -> None:
        w = parse_ha_weather_state(
            "partlycloudy",
            {"temperature": 18.4, "temperature_unit": "°C", "friendly_name": "静安"},
            now=1765620000,
        )
        assert w is not None
        self.assertEqual(w.place, "静安")
        self.assertEqual(w.deci_celsius, 184)
        self.assertEqual(w.code, 2)

        wf = parse_ha_weather_state(
            "rainy",
            {"native_temperature": 68.0, "native_temperature_unit": "°F"},
            place_override="上海",
            now=1765620000,
        )
        assert wf is not None
        self.assertEqual(wf.deci_celsius, 200)
        self.assertEqual(wf.code, 61)
        self.assertEqual(wf.place, "上海")
        self.assertIsNone(parse_ha_weather_state("unavailable", {}, now=1765620000))

    def test_full_gatt_sync_exchange_clock_todo_and_weather(self) -> None:
        state = DurableSyncState()
        state.update_todo(
            [TodoItem("买牛奶", False, 2), TodoItem("交水电费", False, 1)],
            now=1765620000,
        )
        weather = parse_ha_weather_state(
            "sunny", {"temperature": 21.0, "friendly_name": "静安"}, now=1765620000
        )
        assert weather is not None
        state.update_weather(weather, now=1765620000)

        reassembler = FragmentReassembler()
        incoming: asyncio.Queue = asyncio.Queue()
        received_keys: list[int] = []

        async def mock_write(pkt: bytes) -> None:
            complete = reassembler.accept(pkt)
            if complete is None:
                return
            frame = decode_frame(complete)
            if (
                frame.header.message_class == MessageClass.CONTROL
                and frame.header.message_type == int(ControlMessage.HELLO)
            ):
                tlvs = {t.field_type: t.value for t in decode_tlvs(frame.payload)}
                self.assertEqual(tlvs[HELLO_COMPANION_IDENTITY_TYPE], state.companion_id)
                cs = decode_clock_sample(tlvs[HELLO_CLOCK_SAMPLE_TYPE])
                self.assertEqual(cs.utc_offset_seconds, 28800)
                await incoming.put(
                    _make_hello_ack(
                        frame.header.request_id,
                        HELLO_ACK_STATUS_OK,
                        HELLO_ACK_PEER_AUTHORIZED_FLAG,
                    )
                )
            elif frame.header.message_class == MessageClass.DURABLE_STATE:
                tlvs = {t.field_type: t.value for t in decode_tlvs(frame.payload)}
                (key,) = struct.unpack("<H", tlvs[SYNC_TLV_KEY])
                (rev,) = struct.unpack("<I", tlvs[SYNC_TLV_REVISION])
                received_keys.append(key)
                await incoming.put(
                    _make_durable_ack(frame.header.sequence, key, rev, SyncReply.ACCEPTED)
                )

        cst = timezone(timedelta(hours=8))
        clock = build_local_clock_sample(datetime(2026, 12, 13, 20, 15, 0, tzinfo=cst))
        result = asyncio.run(
            run_gatt_sync_exchange(
                mock_write,
                incoming,
                state,
                packet_capacity=20,
                clock_sample=clock,
            )
        )
        self.assertTrue(result["clock_synced"])
        self.assertEqual(result["utc_offset_seconds"], 28800)
        self.assertEqual(received_keys, [WEATHER_SYNC_KEY, TODO_SYNC_KEY])
        self.assertEqual(state.pending_items(), [])

    def test_hello_rejection_raises_protocol_error(self) -> None:
        state = DurableSyncState()
        reassembler = FragmentReassembler()
        incoming: asyncio.Queue = asyncio.Queue()

        async def mock_write(pkt: bytes) -> None:
            complete = reassembler.accept(pkt)
            if complete is None:
                return
            frame = decode_frame(complete)
            await incoming.put(
                _make_hello_ack(frame.header.request_id, HELLO_ACK_STATUS_REJECTED, 0, 1)
            )

        with self.assertRaises(ProtocolError):
            asyncio.run(run_gatt_sync_exchange(mock_write, incoming, state, packet_capacity=20))

    def test_n4hab_beacon_parsing(self) -> None:
        flags = (
            BEACON_FLAG_CLOCK_INVALID
            | BEACON_FLAG_EXTERNAL_POWER
            | BEACON_FLAG_HUB_PSK_PROVISIONED
        )
        raw = struct.pack("<BBBBBBI", 1, flags, 84, 0x07, 0x12, 0x00, 0x11223344)
        self.assertEqual(len(raw), N4HAB_BEACON_SIZE)
        self.assertEqual(raw, bytes.fromhex("01165407120044332211"))

        beacon = parse_n4hab_beacon(raw)
        assert beacon is not None
        self.assertEqual(beacon.version, 1)
        self.assertEqual(beacon.flags, flags)
        self.assertEqual(beacon.battery_pct, 84)
        self.assertEqual(beacon.todo_rev_lo, 7)
        self.assertEqual(beacon.weather_rev_lo, 18)
        self.assertEqual(beacon.reserved, 0)
        self.assertEqual(beacon.boot_nonce, 0x11223344)
        self.assertFalse(beacon.unpaired)
        self.assertTrue(beacon.clock_invalid)
        self.assertTrue(beacon.external_power)
        self.assertFalse(beacon.low_batt_recovery)
        self.assertTrue(beacon.hub_psk_provisioned)

        # Verify remaining flag bits
        all_flags = (
            BEACON_FLAG_UNPAIRED
            | BEACON_FLAG_CLOCK_INVALID
            | BEACON_FLAG_EXTERNAL_POWER
            | BEACON_FLAG_LOW_BATT_RECOVERY
            | BEACON_FLAG_HUB_PSK_PROVISIONED
        )
        beacon_all = parse_n4hab_beacon(
            struct.pack("<BBBBBBI", 1, all_flags, 100, 255, 1, 0, 0xDEADBEEF)
        )
        assert beacon_all is not None
        self.assertTrue(beacon_all.unpaired)
        self.assertTrue(beacon_all.low_batt_recovery)
        self.assertEqual(beacon_all.boot_nonce, 0xDEADBEEF)

        # Invalid length or version must return None
        self.assertIsNone(parse_n4hab_beacon(raw[:-1]))
        self.assertIsNone(parse_n4hab_beacon(raw + b"\x00"))
        self.assertIsNone(parse_n4hab_beacon(b"\x02" + raw[1:]))
        self.assertIsNone(parse_n4hab_beacon(b"\x00" + raw[1:]))

        # Case-insensitive 128-bit and short UUID extraction from service_info
        info_upper = types.SimpleNamespace(
            service_data={N4HAB_BEACON_SERVICE_UUID.upper(): raw}
        )
        info_short = types.SimpleNamespace(service_data={"FC4E": raw})
        info_none = types.SimpleNamespace(service_data={"0000180f-0000-1000-8000-00805f9b34fb": raw})
        self.assertEqual(extract_n4hab_beacon(info_upper), beacon)
        self.assertEqual(extract_n4hab_beacon(info_short), beacon)
        self.assertIsNone(extract_n4hab_beacon(info_none))

    def test_compute_hub_hmac_normative_vector(self) -> None:
        hub_psk = bytes(range(HUB_PSK_SIZE))
        mac = "44:B1:76:AF:F2:42"
        boot_nonce = 0x11223344
        companion_id = bytes(range(0xA0, 0xB0))
        unix_ms = 1797165668000

        # Exact 40-byte normative message M
        expected_msg = (
            b"N4HAB1"
            + bytes.fromhex("44B176AFF242")
            + struct.pack("<I", boot_nonce)
            + companion_id
            + struct.pack("<q", unix_ms)
        )
        self.assertEqual(len(expected_msg), 40)
        expected_tag = hmac.new(hub_psk, expected_msg, hashlib.sha256).digest()
        self.assertEqual(len(expected_tag), HUB_HMAC_TAG_SIZE)
        self.assertEqual(
            expected_tag.hex(),
            "02828d3da5154b984f61f028554a971d219f6bd80c7503cc986f05653a8a75d6",
        )

        tlv_val = compute_hub_hmac(hub_psk, mac, boot_nonce, companion_id, unix_ms)
        self.assertEqual(len(tlv_val), HELLO_HUB_HMAC_VALUE_SIZE)
        self.assertEqual(tlv_val[:4], struct.pack("<I", boot_nonce))
        self.assertEqual(tlv_val[4:], expected_tag)
        # Lowercase MAC must produce byte-identical HMAC
        self.assertEqual(
            compute_hub_hmac(hub_psk, mac.lower(), boot_nonce, companion_id, unix_ms),
            tlv_val,
        )

        # Verify Hello frame TLV encoding (required=True, type=6, len=36)
        frame_bytes = build_hello_frame(
            request_id=7,
            companion_id=companion_id,
            cursors=[],
            clock_sample=ClockSample(unix_milliseconds=unix_ms, utc_offset_seconds=28800),
            hub_hmac=tlv_val,
        )
        frame = decode_frame(frame_bytes)
        tlvs = decode_tlvs(frame.payload)
        hmac_tlvs = [t for t in tlvs if t.field_type == HELLO_HUB_HMAC_TYPE]
        self.assertEqual(len(hmac_tlvs), 1)
        self.assertTrue(hmac_tlvs[0].required)
        self.assertEqual(hmac_tlvs[0].value, tlv_val)

        with self.assertRaises(ProtocolError):
            build_hello_frame(
                request_id=7,
                companion_id=companion_id,
                cursors=[],
                hub_hmac=b"\x00" * 32,
            )

    def test_parse_hub_psk_validation_and_secret_safety(self) -> None:
        self.assertIsNone(parse_hub_psk(None))
        self.assertIsNone(parse_hub_psk(""))
        self.assertIsNone(parse_hub_psk("   "))
        psk_hex = bytes(range(32)).hex().upper()
        self.assertEqual(parse_hub_psk(f"  {psk_hex}  "), bytes(range(32)))

        secret_bad = "deadbeef" * 7 + "zzzzzzzz"  # 64 chars, invalid hex
        with self.assertRaises(ValueError) as ctx:
            parse_hub_psk(secret_bad)
        self.assertNotIn("deadbeef", str(ctx.exception))
        self.assertNotIn("zzzzzzzz", str(ctx.exception))

    def test_smart_beacon_zero_connection_skip_and_triggers(self) -> None:
        sync_calls: list[dict[str, object]] = []

        class _FakeHass:
            def __init__(self) -> None:
                self.loop = None

            def async_create_task(self, coro):
                coro.close()
                return types.SimpleNamespace(done=lambda: True)

        mgr = Note4BleSyncManager(
            _FakeHass(),
            entry_id="test_entry",
            mac="44:B1:76:AF:F2:42",
            todo_entities=[],
            weather_entity=None,
            weather_place=None,
            clock_sync_interval=1800,
            hub_psk=bytes(range(32)).hex(),
        )
        self.assertTrue(mgr.hub_psk_configured)

        # Capture async_sync invocations without running real BLE
        async def _fake_sync(*, force: bool = False, trigger_reason: str = "manual", connect_override: bool = False):
            sync_calls.append(
                {
                    "force": force,
                    "trigger_reason": trigger_reason,
                    "connect_override": connect_override,
                }
            )
            return {"ok": True}

        def _capture_create_task(coro):
            # Extract coroutine args by stepping or inspect via running on a one-shot loop
            asyncio.run(coro)
            return types.SimpleNamespace(done=lambda: True)

        mgr.hass.async_create_task = _capture_create_task
        mgr.async_sync = _fake_sync  # type: ignore[method-assign]

        now_ts = int(time.time())
        mgr.state.update_todo([TodoItem("买牛奶", False, 1)], now=now_ts)
        mgr.state.mark_acked(TODO_SYNC_KEY, 1)
        weather = parse_ha_weather_state(
            "sunny", {"temperature": 22.0, "friendly_name": "静安"}, now=now_ts
        )
        assert weather is not None
        mgr.state.update_weather(weather, now=now_ts)
        mgr.state.mark_acked(WEATHER_SYNC_KEY, 1)
        mgr.state.last_clock_sync_at = now_ts

        def _make_adv(flags: int, battery: int, todo_lo: int, weather_lo: int, nonce: int):
            raw = struct.pack("<BBBBBBI", 1, flags, battery, todo_lo, weather_lo, 0, nonce)
            return types.SimpleNamespace(
                rssi=-62,
                service_data={N4HAB_BEACON_SERVICE_UUID: raw},
            )

        # 1. Matching rev_lo, clock valid, clock_sync not due -> ZERO connection!
        mgr._handle_advertisement_on_loop(
            _make_adv(BEACON_FLAG_HUB_PSK_PROVISIONED, 88, 1, 1, 0xAABBCCDD)
        )
        self.assertEqual(sync_calls, [])
        self.assertEqual(mgr.boot_nonce, 0xAABBCCDD)
        self.assertEqual(mgr.battery_pct, 88)
        self.assertFalse(mgr.clock_invalid)
        self.assertEqual(mgr.todo_rev_lo, 1)
        self.assertEqual(mgr.weather_rev_lo, 1)

        # 2. clock_invalid=True -> immediate trigger with connect_override=True
        mgr._handle_advertisement_on_loop(
            _make_adv(
                BEACON_FLAG_CLOCK_INVALID | BEACON_FLAG_HUB_PSK_PROVISIONED,
                87,
                1,
                1,
                0xAABBCCDE,
            )
        )
        self.assertEqual(len(sync_calls), 1)
        self.assertEqual(sync_calls[-1]["trigger_reason"], "adv:beacon_clock_invalid")
        self.assertTrue(sync_calls[-1]["connect_override"])
        self.assertTrue(mgr.clock_invalid)

        # 3. low_batt_recovery=True -> immediate trigger with connect_override=True
        mgr._handle_advertisement_on_loop(
            _make_adv(BEACON_FLAG_LOW_BATT_RECOVERY, 12, 1, 1, 0xAABBCCDF)
        )
        self.assertEqual(len(sync_calls), 2)
        self.assertEqual(sync_calls[-1]["trigger_reason"], "adv:beacon_low_batt_recovery")
        self.assertTrue(sync_calls[-1]["connect_override"])

        # 4. todo_rev_lo mismatch -> immediate trigger
        mgr._handle_advertisement_on_loop(
            _make_adv(BEACON_FLAG_HUB_PSK_PROVISIONED, 86, 9, 1, 0xAABBCCE0)
        )
        self.assertEqual(len(sync_calls), 3)
        self.assertIn("beacon_todo_rev", str(sync_calls[-1]["trigger_reason"]))

        # 5. weather_rev_lo mismatch -> immediate trigger
        mgr.state.mark_acked(TODO_SYNC_KEY, 1)
        mgr._handle_advertisement_on_loop(
            _make_adv(BEACON_FLAG_HUB_PSK_PROVISIONED, 86, 1, 9, 0xAABBCCE1)
        )
        self.assertEqual(len(sync_calls), 4)
        self.assertIn("beacon_weather_rev", str(sync_calls[-1]["trigger_reason"]))

        # 6. clock_sync_due (elapsed >= clock_sync_interval) -> immediate trigger
        mgr.state.mark_acked(WEATHER_SYNC_KEY, 1)
        mgr.state.last_clock_sync_at = now_ts - 1801
        mgr._handle_advertisement_on_loop(
            _make_adv(BEACON_FLAG_HUB_PSK_PROVISIONED, 86, 1, 1, 0xAABBCCE2)
        )
        self.assertEqual(len(sync_calls), 5)
        self.assertEqual(sync_calls[-1]["trigger_reason"], "adv:clock_due")

        # 7. enrollment_proof armed (even when revs match & clock fresh) -> immediate trigger
        mgr.state.last_clock_sync_at = now_ts
        mgr.set_enrollment_proof(1, "ab" * 16)
        mgr._handle_advertisement_on_loop(
            _make_adv(BEACON_FLAG_HUB_PSK_PROVISIONED, 86, 1, 1, 0xAABBCCE3)
        )
        self.assertEqual(len(sync_calls), 6)
        self.assertEqual(sync_calls[-1]["trigger_reason"], "adv:enrollment")

    def test_beacon_flash_reset_self_heal(self) -> None:
        triggered: list[str] = []

        class _FakeHass:
            def async_create_task(self, coro):
                asyncio.run(coro)
                return types.SimpleNamespace(done=lambda: True)

        mgr = Note4BleSyncManager(
            _FakeHass(),
            entry_id="test_heal",
            mac="44:B1:76:AF:F2:42",
            todo_entities=[],
            weather_entity=None,
            weather_place=None,
            clock_sync_interval=1800,
        )

        async def _fake_sync(*, force: bool = False, trigger_reason: str = "manual", connect_override: bool = False):
            triggered.append(trigger_reason)
            return {"ok": True}

        mgr.async_sync = _fake_sync  # type: ignore[method-assign]

        now_ts = int(time.time())
        mgr.state.update_todo([TodoItem("缴费", False, 3)], now=now_ts)
        mgr.state.mark_acked(TODO_SYNC_KEY, 1)
        weather = parse_ha_weather_state(
            "cloudy", {"temperature": 19.5, "friendly_name": "静安"}, now=now_ts
        )
        assert weather is not None
        mgr.state.update_weather(weather, now=now_ts)
        mgr.state.mark_acked(WEATHER_SYNC_KEY, 1)
        mgr.state.last_clock_sync_at = now_ts
        self.assertEqual(mgr.state.pending_items(), [])

        # Note4 was re-flashed and reports todo_rev_lo=0, weather_rev_lo=0
        raw_reset = struct.pack("<BBBBBBI", 1, 0, 95, 0, 0, 0, 0x01020304)
        mgr._handle_advertisement_on_loop(
            types.SimpleNamespace(
                rssi=-55,
                service_data={N4HAB_BEACON_SERVICE_UUID: raw_reset},
            )
        )
        self.assertEqual(mgr.state.keys[TODO_SYNC_KEY]["acked_revision"], 0)
        self.assertEqual(mgr.state.keys[WEATHER_SYNC_KEY]["acked_revision"], 0)
        self.assertEqual(len(mgr.state.pending_items()), 2)
        self.assertEqual(len(triggered), 1)

        # Edge case: revision == 256 (rev_lo == 0) must NOT falsely reset or connect
        triggered.clear()
        mgr.state.keys[TODO_SYNC_KEY]["revision"] = 256
        mgr.state.keys[TODO_SYNC_KEY]["acked_revision"] = 256
        mgr.state.keys[WEATHER_SYNC_KEY]["revision"] = 256
        mgr.state.keys[WEATHER_SYNC_KEY]["acked_revision"] = 256
        mgr._handle_advertisement_on_loop(
            types.SimpleNamespace(
                rssi=-55,
                service_data={N4HAB_BEACON_SERVICE_UUID: raw_reset},
            )
        )
        self.assertEqual(mgr.state.keys[TODO_SYNC_KEY]["acked_revision"], 256)
        self.assertEqual(mgr.state.keys[WEATHER_SYNC_KEY]["acked_revision"], 256)
        self.assertEqual(triggered, [])

    def test_callbacks_thread_safe_event_loop_marshaling(self) -> None:
        async def _run() -> None:
            loop = asyncio.get_running_loop()
            loop_thread_id = threading.get_ident()
            task_threads: list[int] = []
            events_done = {"entity": asyncio.Event(), "adv": asyncio.Event()}

            class _StrictHass:
                def __init__(self, target_loop: asyncio.AbstractEventLoop) -> None:
                    self.loop = target_loop

                def async_create_task(self, coro):
                    if threading.get_ident() != loop_thread_id:
                        coro.close()
                        raise RuntimeError("async_create_task called off the event loop!")
                    task_threads.append(threading.get_ident())
                    return self.loop.create_task(coro)

            hass = _StrictHass(loop)
            mgr = Note4BleSyncManager(
                hass,
                entry_id="thread_test",
                mac="44:B1:76:AF:F2:42",
                todo_entities=[],
                weather_entity=None,
                weather_place=None,
            )

            async def _fake_refresh(*, force: bool = False) -> bool:
                events_done["entity"].set()
                return False

            async def _fake_sync(*, force: bool = False, trigger_reason: str = "manual", connect_override: bool = False):
                events_done["adv"].set()
                return {"ok": True}

            mgr.async_refresh_payloads = _fake_refresh  # type: ignore[method-assign]
            mgr.async_sync = _fake_sync  # type: ignore[method-assign]

            worker_errors: list[BaseException] = []
            raw_beacon = struct.pack(
                "<BBBBBBI", 1, BEACON_FLAG_CLOCK_INVALID, 77, 0, 0, 0, 0x12345678
            )
            adv = types.SimpleNamespace(
                rssi=-60, service_data={N4HAB_BEACON_SERVICE_UUID: raw_beacon}
            )

            def _worker() -> None:
                try:
                    self.assertNotEqual(threading.get_ident(), loop_thread_id)
                    mgr._on_entity_changed(None)
                    mgr._on_bluetooth_advertisement(adv, None)
                except BaseException as exc:  # pragma: no cover
                    worker_errors.append(exc)

            thread = threading.Thread(target=_worker)
            thread.start()
            thread.join(timeout=5.0)
            self.assertEqual(worker_errors, [])

            await asyncio.wait_for(events_done["entity"].wait(), timeout=2.0)
            await asyncio.wait_for(events_done["adv"].wait(), timeout=2.0)
            self.assertEqual(len(task_threads), 2)
            self.assertTrue(all(tid == loop_thread_id for tid in task_threads))
            self.assertEqual(mgr.boot_nonce, 0x12345678)
            self.assertEqual(mgr.battery_pct, 77)

        asyncio.run(_run())

    def test_full_gatt_exchange_with_hub_hmac_clock_todo_and_weather(self) -> None:
        hub_psk = bytes(range(HUB_PSK_SIZE))
        mac = "44:B1:76:AF:F2:42"
        boot_nonce = 0x11223344
        companion_id = bytes(range(0xA0, 0xB0))
        unix_ms = 1797165668000
        clock = ClockSample(unix_milliseconds=unix_ms, utc_offset_seconds=28800)

        state = DurableSyncState({"companion_id": companion_id.hex()})
        state.update_todo(
            [TodoItem("买牛奶", False, 2), TodoItem("交水电费", False, 1)],
            now=1797165668,
        )
        weather = parse_ha_weather_state(
            "sunny", {"temperature": 21.0, "friendly_name": "静安"}, now=1797165668
        )
        assert weather is not None
        state.update_weather(weather, now=1797165668)

        reassembler = FragmentReassembler()
        incoming: asyncio.Queue = asyncio.Queue()
        received_keys: list[int] = []
        verified_hmac_tlv: list[bytes] = []

        async def mock_note4_write(pkt: bytes) -> None:
            complete = reassembler.accept(pkt)
            if complete is None:
                return
            frame = decode_frame(complete)
            if (
                frame.header.message_class == MessageClass.CONTROL
                and frame.header.message_type == int(ControlMessage.HELLO)
            ):
                decoded_tlvs = decode_tlvs(frame.payload)
                tlv_map = {t.field_type: t for t in decoded_tlvs}
                self.assertEqual(tlv_map[HELLO_COMPANION_IDENTITY_TYPE].value, companion_id)
                cs = decode_clock_sample(tlv_map[HELLO_CLOCK_SAMPLE_TYPE].value)
                self.assertEqual(cs.unix_milliseconds, unix_ms)
                self.assertEqual(cs.utc_offset_seconds, 28800)

                # Verify required HELLO_HUB_HMAC_TYPE (6) TLV byte-for-byte
                hmac_tlv = tlv_map[HELLO_HUB_HMAC_TYPE]
                self.assertTrue(hmac_tlv.required)
                expected_hmac = compute_hub_hmac(
                    hub_psk, mac, boot_nonce, companion_id, cs.unix_milliseconds
                )
                self.assertEqual(hmac_tlv.value, expected_hmac)
                verified_hmac_tlv.append(hmac_tlv.value)

                await incoming.put(
                    _make_hello_ack(
                        frame.header.request_id,
                        HELLO_ACK_STATUS_OK,
                        HELLO_ACK_PEER_AUTHORIZED_FLAG,
                    )
                )
            elif frame.header.message_class == MessageClass.DURABLE_STATE:
                tlvs = {t.field_type: t.value for t in decode_tlvs(frame.payload)}
                (key,) = struct.unpack("<H", tlvs[SYNC_TLV_KEY])
                (rev,) = struct.unpack("<I", tlvs[SYNC_TLV_REVISION])
                received_keys.append(key)
                await incoming.put(
                    _make_durable_ack(frame.header.sequence, key, rev, SyncReply.ACCEPTED)
                )

        result = asyncio.run(
            run_gatt_sync_exchange(
                mock_note4_write,
                incoming,
                state,
                packet_capacity=20,
                clock_sample=clock,
                hub_psk=hub_psk,
                note4_mac=mac,
                boot_nonce=boot_nonce,
            )
        )
        self.assertTrue(result["clock_synced"])
        self.assertEqual(result["utc_offset_seconds"], 28800)
        self.assertEqual(received_keys, [WEATHER_SYNC_KEY, TODO_SYNC_KEY])
        self.assertEqual(state.pending_items(), [])
        self.assertEqual(len(verified_hmac_tlv), 1)
        self.assertEqual(
            verified_hmac_tlv[0][4:].hex(),
            "02828d3da5154b984f61f028554a971d219f6bd80c7503cc986f05653a8a75d6",
        )

    def test_alert_0x0104_normative_hex_vector_and_validation(self) -> None:
        self.assertEqual(ALERT_SYNC_KEY, 0x0104)
        self.assertEqual(ALERT_VERSION, 1)
        self.assertEqual(ALERT_FLAG_AUTO_FOCUS, 1)
        self.assertEqual(ALERT_MAX_TITLE_BYTES, 36)
        self.assertEqual(ALERT_MAX_BODY_BYTES, 72)
        self.assertEqual(ALERT_MAX_PAYLOAD_BYTES, 122)

        normative_alert = AlertSnapshot(
            severity=3,
            wmo_code=95,
            auto_focus=True,
            issued_at=1797169200,
            expires_at=1797176400,
            title="雷阵雨提醒 · 静安 11°C",
            body="出门请带伞\n睡前请关好门窗",
        )
        encoded = encode_alert_snapshot(normative_alert)
        expected_hex = (
            "01035f0130a01e6b50bc1e6b1f25"
            "e99bb7e998b5e99ba8e68f90e9869220c2b720e99d99e5ae89203131c2b043"
            "e587bae997a8e8afb7e5b8a6e4bc9e0ae79da1e5898de8afb7e585b3e5a5bde997a8e7aa97"
        )
        self.assertEqual(len(encoded), 82)
        self.assertEqual(encoded.hex(), expected_hex)

        decoded = decode_alert_snapshot(encoded)
        self.assertEqual(decoded, normative_alert)
        self.assertTrue(decoded.is_active(1797169200))
        self.assertTrue(decoded.should_auto_focus(1797176399))
        self.assertFalse(decoded.is_active(1797176400))
        self.assertFalse(decoded.should_auto_focus(1797176400))

        # Clear alert (severity=0, empty title/body, expires_at=0) -> 14 bytes exact
        clear_alert = AlertSnapshot(
            severity=0,
            wmo_code=0,
            auto_focus=False,
            issued_at=1797169200,
            expires_at=0,
            title="",
            body="",
        )
        clear_raw = encode_alert_snapshot(clear_alert)
        self.assertEqual(len(clear_raw), 14)
        self.assertEqual(decode_alert_snapshot(clear_raw), clear_alert)
        self.assertFalse(clear_alert.is_active(1797169200))
        self.assertFalse(clear_alert.should_auto_focus(1797169200))

        # Encode validation failures
        with self.assertRaises(ProtocolError):
            encode_alert_snapshot(AlertSnapshot(severity=4, wmo_code=95, issued_at=100))
        with self.assertRaises(ProtocolError):
            encode_alert_snapshot(AlertSnapshot(severity=2, wmo_code=42, issued_at=100))
        with self.assertRaises(ProtocolError):
            encode_alert_snapshot(
                AlertSnapshot(severity=2, wmo_code=61, issued_at=1000, expires_at=1000)
            )
        with self.assertRaises(ProtocolError):
            encode_alert_snapshot(
                AlertSnapshot(severity=2, wmo_code=61, issued_at=1000, expires_at=999)
            )

        # Decode validation failures
        for bad in (
            encoded[:-1],                                          # truncated
            encoded + b"\x00",                                     # trailing byte
            bytes([2]) + encoded[1:],                              # bad version
            encoded[:1] + bytes([4]) + encoded[2:],                # bad severity
            encoded[:2] + bytes([42]) + encoded[3:],               # bad wmo_code
            encoded[:3] + bytes([0x02]) + encoded[4:],             # reserved flag bit
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 1000, 0, 0),  # expires <= issued
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 2000, 37, 0) + b"a" * 37,  # title > 36
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 2000, 0, 73) + b"a" * 73,  # body > 72
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 2000, 3, 0) + b"a\nb",     # \n in title
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 2000, 0, 3) + b"a\rb",     # \r in body
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 2000, 0, 3) + b"a\x7fb",   # DEL in body
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 2000, 2, 0) + b"\xff\xfe",  # invalid UTF-8
            struct.pack("<BBBBIIBB", 1, 2, 61, 1, 1000, 2000, 0, 2) + b"\xe9\x9b",  # truncated UTF-8
        ):
            with self.assertRaises(ProtocolError):
                decode_alert_snapshot(bad)

    def test_sanitize_utf8_multiline_truncation_and_controls(self) -> None:
        # Preserves newline and normalizes CRLF / CR
        self.assertEqual(
            sanitize_utf8_multiline("出门请带伞\n睡前请关好门窗", 72),
            "出门请带伞\n睡前请关好门窗".encode("utf-8"),
        )
        self.assertEqual(
            sanitize_utf8_multiline("  出门请带伞 \r\n\t睡前请关好门窗  ", 72),
            "出门请带伞\n睡前请关好门窗".encode("utf-8"),
        )
        # Strips ASCII control chars (<32 except \n, and 127) and Unicode Cf chars
        self.assertEqual(
            sanitize_utf8_multiline("a\x00b\x07c\x1b\n\x7fd\u200be\x01", 72),
            b"abc\nde",
        )
        self.assertEqual(sanitize_utf8_multiline("\x00\x07\r\n  \t \x7f", 72), b"")

        # Safe UTF-8 codepoint-boundary truncation (3-byte CJK chars)
        truncated_10 = sanitize_utf8_multiline("中中中\n文文文", 10)
        self.assertLessEqual(len(truncated_10), 10)
        self.assertEqual(truncated_10.decode("utf-8"), "中中中")  # no dangling \n

        truncated_14 = sanitize_utf8_multiline("中中中\n文文文", 14)
        self.assertLessEqual(len(truncated_14), 14)
        self.assertEqual(truncated_14.decode("utf-8"), "中中中\n文")

        truncated_5 = sanitize_utf8_multiline("中中中", 5)
        self.assertEqual(truncated_5, "中".encode("utf-8"))

        self.assertEqual(sanitize_utf8_multiline("中文", 2), b"")
        self.assertEqual(sanitize_utf8_multiline("中文", 0), b"")

    def test_synthesize_weather_alert_scenarios(self) -> None:
        ts = 1797169200

        # 1. Thunderstorm (WMO 95) -> severity 3, auto_focus=True, matches normative 0x0104 vector
        storm_w = WeatherSnapshot("静安", 110, 95, ts, ts + 10800)
        storm_alert = synthesize_weather_alert(storm_w, None, {}, now=ts)
        self.assertEqual(storm_alert.severity, 3)
        self.assertEqual(storm_alert.wmo_code, 95)
        self.assertTrue(storm_alert.auto_focus)
        self.assertEqual(storm_alert.issued_at, ts)
        self.assertEqual(storm_alert.expires_at, ts + 7200)
        self.assertEqual(storm_alert.title, "雷阵雨提醒 · 静安 11°C")
        self.assertEqual(storm_alert.body, "出门请带伞\n睡前请关好门窗")
        self.assertEqual(
            encode_alert_snapshot(storm_alert).hex(),
            "01035f0130a01e6b50bc1e6b1f25"
            "e99bb7e998b5e99ba8e68f90e9869220c2b720e99d99e5ae89203131c2b043"
            "e587bae997a8e8afb7e5b8a6e4bc9e0ae79da1e5898de8afb7e585b3e5a5bde997a8e7aa97",
        )

        # Heavy rain (WMO 65) -> severity 3
        heavy_rain_w = WeatherSnapshot("静安", 140, 65, ts, ts + 10800)
        heavy_alert = synthesize_weather_alert(heavy_rain_w, None, {}, now=ts)
        self.assertEqual(heavy_alert.severity, 3)
        self.assertTrue(heavy_alert.auto_focus)
        self.assertIn("强降雨提醒", heavy_alert.title)

        # 2. Raw HA warning/alert/alarm attribute -> severity 3 even if weather code is cloudy
        cloudy_w = WeatherSnapshot("静安", 180, 3, ts, ts + 10800)
        warn_alert = synthesize_weather_alert(
            cloudy_w, None, {"warning": "暴雨黄色预警\n注意防雷防雨"}, now=ts
        )
        self.assertEqual(warn_alert.severity, 3)
        self.assertTrue(warn_alert.auto_focus)
        self.assertEqual(warn_alert.body, "暴雨黄色预警\n注意防雷防雨")

        # Empty/placeholder warnings must not trigger false alarm
        no_warn = synthesize_weather_alert(cloudy_w, None, {"warning": "none", "alert": "无"}, now=ts)
        self.assertEqual(no_warn.severity, 0)

        # 3. Rain (WMO 61) -> severity 2, auto_focus=True
        rain_w = WeatherSnapshot("静安", 150, 61, ts, ts + 10800)
        rain_alert = synthesize_weather_alert(rain_w, None, {}, now=ts)
        self.assertEqual(rain_alert.severity, 2)
        self.assertEqual(rain_alert.wmo_code, 61)
        self.assertTrue(rain_alert.auto_focus)
        self.assertEqual(rain_alert.title, "降雨提醒 · 静安 15°C")
        self.assertEqual(rain_alert.body, "出门请带伞\n注意路面湿滑")
        self.assertEqual(rain_alert.expires_at, ts + 7200)

        # Snow (WMO 73) -> severity 2, auto_focus=True
        snow_w = WeatherSnapshot("静安", -10, 73, ts, ts + 10800)
        snow_alert = synthesize_weather_alert(snow_w, None, {}, now=ts)
        self.assertEqual(snow_alert.severity, 2)
        self.assertTrue(snow_alert.auto_focus)
        self.assertIn("降雪提醒", snow_alert.title)

        # 4. >= 5.0°C temperature drop -> severity 2, auto_focus=True
        drop_w = WeatherSnapshot("静安", 150, 0, ts, ts + 10800)
        drop_alert = synthesize_weather_alert(drop_w, 200, {}, now=ts)
        self.assertEqual(drop_alert.severity, 2)
        self.assertEqual(drop_alert.wmo_code, 0)
        self.assertTrue(drop_alert.auto_focus)
        self.assertEqual(drop_alert.title, "降温提醒 · 静安 15°C")
        self.assertEqual(drop_alert.body, "气温骤降\n出门注意添衣")

        # 4.9°C drop does NOT trigger temp drop alert
        small_drop = synthesize_weather_alert(drop_w, 199, {}, now=ts)
        self.assertEqual(small_drop.severity, 0)
        self.assertFalse(small_drop.auto_focus)

        # 5. Sunny clear -> severity 0, auto_focus=False, empty title/body
        sunny_w = WeatherSnapshot("静安", 220, 0, ts, ts + 10800)
        clear_alert = synthesize_weather_alert(sunny_w, 210, {}, now=ts)
        self.assertEqual(clear_alert.severity, 0)
        self.assertEqual(clear_alert.wmo_code, 0)
        self.assertFalse(clear_alert.auto_focus)
        self.assertEqual(clear_alert.title, "")
        self.assertEqual(clear_alert.body, "")
        self.assertEqual(clear_alert.expires_at, 0)

        # Long place name still fits within 36 bytes and retains temperature
        long_place_w = WeatherSnapshot("上海市静安区南京西路街道", 110, 95, ts, ts + 10800)
        long_alert = synthesize_weather_alert(long_place_w, None, {}, now=ts)
        self.assertLessEqual(len(long_alert.title.encode("utf-8")), ALERT_MAX_TITLE_BYTES)
        self.assertIn("11°C", long_alert.title)

    def test_alert_dedup_manual_override_beacon_trigger_and_status(self) -> None:
        sync_calls: list[dict[str, object]] = []

        class _FakeStates:
            def __init__(self) -> None:
                self._map: dict[str, object] = {}

            def set(self, entity_id: str, state: str, attrs: dict[str, object]) -> None:
                self._map[entity_id] = types.SimpleNamespace(state=state, attributes=attrs)

            def get(self, entity_id: str):
                return self._map.get(entity_id)

        class _FakeHass:
            def __init__(self) -> None:
                self.states = _FakeStates()

            def async_create_task(self, coro):
                asyncio.run(coro)
                return types.SimpleNamespace(done=lambda: True)

        hass = _FakeHass()
        mgr = Note4BleSyncManager(
            hass,
            entry_id="test_alert",
            mac="44:B1:76:AF:F2:42",
            todo_entities=[],
            weather_entity="weather.jingan",
            weather_place="静安",
            clock_sync_interval=1800,
        )

        async def _fake_sync(
            *,
            force: bool = False,
            trigger_reason: str = "manual",
            connect_override: bool = False,
            refresh_payloads: bool = True,
        ):
            sync_calls.append(
                {
                    "force": force,
                    "trigger_reason": trigger_reason,
                    "connect_override": connect_override,
                    "refresh_payloads": refresh_payloads,
                }
            )
            return {"ok": True}

        mgr.async_sync = _fake_sync  # type: ignore[method-assign]

        now_ts = int(time.time())
        mgr.state.update_todo([TodoItem("买牛奶", False, 1)], now=now_ts)
        mgr.state.mark_acked(TODO_SYNC_KEY, 1)
        weather = parse_ha_weather_state(
            "sunny", {"temperature": 22.0, "friendly_name": "静安"}, now=now_ts
        )
        assert weather is not None
        mgr.state.update_weather(weather, now=now_ts)
        mgr.state.mark_acked(WEATHER_SYNC_KEY, 1)
        mgr.state.last_clock_sync_at = now_ts

        # 1. New storm alert queued -> 0xFC4E beacon MUST trigger immediate BLE connect
        storm = AlertSnapshot(
            severity=3,
            wmo_code=95,
            auto_focus=True,
            issued_at=now_ts,
            expires_at=now_ts + 7200,
            title="雷阵雨提醒 · 静安 11°C",
            body="出门请带伞\n睡前请关好门窗",
        )
        self.assertTrue(mgr.state.update_alert(storm, now=now_ts))
        self.assertFalse(mgr.state.update_alert(storm, now=now_ts + 60))  # content-hash dedup

        status_before_ack = mgr.alert_status(now=now_ts)
        self.assertTrue(status_before_ack["alert_active"])
        self.assertEqual(status_before_ack["alert_severity"], 3)
        self.assertEqual(status_before_ack["alert_title"], "雷阵雨提醒 · 静安 11°C")
        self.assertEqual(status_before_ack["alert_revision"], 1)
        self.assertEqual(status_before_ack["alert_acked_revision"], 0)

        raw_beacon = struct.pack(
            "<BBBBBBI", 1, BEACON_FLAG_HUB_PSK_PROVISIONED, 90, 1, 1, 0, 0x11223344
        )
        adv = types.SimpleNamespace(
            rssi=-58, service_data={N4HAB_BEACON_SERVICE_UUID: raw_beacon}
        )
        mgr._handle_advertisement_on_loop(adv)
        self.assertEqual(len(sync_calls), 1)
        self.assertIn("beacon_alert_pending", str(sync_calls[-1]["trigger_reason"]))

        # Once acked, identical beacon skips connection (zero-connection idle preserved)
        mgr.state.mark_acked(ALERT_SYNC_KEY, 1)
        sync_calls.clear()
        mgr._handle_advertisement_on_loop(adv)
        self.assertEqual(sync_calls, [])
        self.assertEqual(mgr.alert_status(now=now_ts)["alert_acked_revision"], 1)

        # 2. Weather clears -> clear alert rev 2, and sunny->cloudy clear alerts dedup
        clear_sun = AlertSnapshot(severity=0, wmo_code=0, issued_at=now_ts + 120)
        clear_cloud = AlertSnapshot(severity=0, wmo_code=3, issued_at=now_ts + 180)
        self.assertTrue(mgr.state.update_alert(clear_sun, now=now_ts + 120))
        self.assertFalse(mgr.state.update_alert(clear_cloud, now=now_ts + 180))
        self.assertFalse(mgr.alert_status(now=now_ts + 180)["alert_active"])
        self.assertEqual(mgr.alert_status(now=now_ts + 180)["alert_severity"], 0)
        self.assertEqual(mgr.alert_status(now=now_ts + 180)["alert_title"], "")

        # 3. Manual override via async_send_alert protected until expiry, persists across serialization
        asyncio.run(
            mgr.async_send_alert(
                title="记得关煤气",
                body="出门前检查厨房\n关闭总阀",
                severity=3,
                wmo_code=95,
                ttl_minutes=60,
                auto_focus=True,
                now=now_ts,
            )
        )
        self.assertEqual(len(sync_calls), 1)
        self.assertEqual(sync_calls[-1]["trigger_reason"], "send_alert")
        self.assertFalse(sync_calls[-1]["refresh_payloads"])
        self.assertTrue(mgr.state.is_manual_alert_active(now=now_ts + 1800))

        # Reload state from dict -> manual override still protected before expiry
        reloaded = DurableSyncState(mgr.state.to_dict())
        self.assertTrue(reloaded.is_manual_alert_active(now=now_ts + 1800))
        self.assertFalse(reloaded.update_alert(clear_sun, now=now_ts + 1800, manual=False))
        self.assertEqual(reloaded.get_alert_snapshot().title, "记得关煤气")  # type: ignore[union-attr]

        # After 60 min expiry -> automatic weather synthesis resumes
        self.assertFalse(reloaded.is_manual_alert_active(now=now_ts + 3600))
        self.assertTrue(reloaded.update_alert(clear_sun, now=now_ts + 3600, manual=False))
        self.assertEqual(reloaded.get_alert_snapshot().severity, 0)  # type: ignore[union-attr]

        # 4. Manual clear via async_send_alert(severity=0) immediately clears active manual alert
        sync_calls.clear()
        asyncio.run(mgr.async_send_alert(severity=0, now=now_ts + 100))
        self.assertEqual(sync_calls[-1]["trigger_reason"], "send_alert_clear")
        self.assertFalse(mgr.state.is_manual_alert_active(now=now_ts + 100))
        self.assertFalse(mgr.alert_status(now=now_ts + 100)["alert_active"])

        # 5. Live HA weather refresh tracks 5°C drop without clearing on unchanged refresh
        hass.states.set("weather.jingan", "sunny", {"temperature": 22.0, "friendly_name": "静安"})
        asyncio.run(mgr.async_refresh_payloads())
        self.assertFalse(mgr.alert_status()["alert_active"])

        hass.states.set("weather.jingan", "sunny", {"temperature": 16.0, "friendly_name": "静安"})
        asyncio.run(mgr.async_refresh_payloads())
        st_drop = mgr.alert_status()
        self.assertTrue(st_drop["alert_active"])
        self.assertEqual(st_drop["alert_severity"], 2)
        self.assertIn("降温提醒", st_drop["alert_title"])

        # Subsequent unchanged refresh (e.g. from a To-Do edit) keeps the drop alert active
        asyncio.run(mgr.async_refresh_payloads())
        self.assertTrue(mgr.alert_status()["alert_active"])

    def test_full_gatt_sync_exchange_weather_todo_and_alert_0x0104(self) -> None:
        hub_psk = bytes(range(HUB_PSK_SIZE))
        mac = "44:B1:76:AF:F2:42"
        boot_nonce = 0x11223344
        companion_id = bytes(range(0xA0, 0xB0))
        ts = 1797169200
        unix_ms = ts * 1000
        clock = ClockSample(unix_milliseconds=unix_ms, utc_offset_seconds=28800)

        state = DurableSyncState({"companion_id": companion_id.hex()})
        state.update_todo(
            [TodoItem("买牛奶", False, 2), TodoItem("收衣服", False, 3)],
            now=ts,
        )
        weather = parse_ha_weather_state(
            "lightning-rainy", {"temperature": 11.0, "friendly_name": "静安"}, now=ts
        )
        assert weather is not None
        state.update_weather(weather, now=ts)
        alert = synthesize_weather_alert(weather, None, {}, now=ts)
        state.update_alert(alert, now=ts)

        reassembler = FragmentReassembler()
        incoming: asyncio.Queue = asyncio.Queue()
        received_payloads: dict[int, tuple[int, bytes]] = {}
        received_order: list[int] = []

        async def mock_note4_write(pkt: bytes) -> None:
            complete = reassembler.accept(pkt)
            if complete is None:
                return
            frame = decode_frame(complete)
            if (
                frame.header.message_class == MessageClass.CONTROL
                and frame.header.message_type == int(ControlMessage.HELLO)
            ):
                await incoming.put(
                    _make_hello_ack(
                        frame.header.request_id,
                        HELLO_ACK_STATUS_OK,
                        HELLO_ACK_PEER_AUTHORIZED_FLAG,
                    )
                )
            elif frame.header.message_class == MessageClass.DURABLE_STATE:
                tlvs = {t.field_type: t.value for t in decode_tlvs(frame.payload)}
                (key,) = struct.unpack("<H", tlvs[SYNC_TLV_KEY])
                (rev,) = struct.unpack("<I", tlvs[SYNC_TLV_REVISION])
                value = tlvs[SYNC_TLV_VALUE]
                received_order.append(key)
                received_payloads[key] = (rev, value)
                await incoming.put(
                    _make_durable_ack(frame.header.sequence, key, rev, SyncReply.ACCEPTED)
                )

        result = asyncio.run(
            run_gatt_sync_exchange(
                mock_note4_write,
                incoming,
                state,
                packet_capacity=20,
                clock_sample=clock,
                hub_psk=hub_psk,
                note4_mac=mac,
                boot_nonce=boot_nonce,
            )
        )
        self.assertTrue(result["clock_synced"])
        self.assertEqual(received_order, [WEATHER_SYNC_KEY, TODO_SYNC_KEY, ALERT_SYNC_KEY])
        self.assertEqual(state.pending_items(), [])
        self.assertEqual(state.keys[ALERT_SYNC_KEY]["acked_revision"], 1)

        alert_rev, alert_bytes = received_payloads[ALERT_SYNC_KEY]
        self.assertEqual(alert_rev, 1)
        self.assertEqual(
            alert_bytes.hex(),
            "01035f0130a01e6b50bc1e6b1f25"
            "e99bb7e998b5e99ba8e68f90e9869220c2b720e99d99e5ae89203131c2b043"
            "e587bae997a8e8afb7e5b8a6e4bc9e0ae79da1e5898de8afb7e585b3e5a5bde997a8e7aa97",
        )
        decoded_alert = decode_alert_snapshot(alert_bytes)
        self.assertEqual(decoded_alert.severity, 3)
        self.assertEqual(decoded_alert.wmo_code, 95)
        self.assertTrue(decoded_alert.auto_focus)
        self.assertEqual(decoded_alert.title, "雷阵雨提醒 · 静安 11°C")
        self.assertEqual(decoded_alert.body, "出门请带伞\n睡前请关好门窗")

    def test_services_yaml_contains_send_alert(self) -> None:
        services_text = (_PKG_DIR / "services.yaml").read_text(encoding="utf-8")
        self.assertIn("send_alert:", services_text)
        for field in ("title:", "body:", "severity:", "wmo_code:", "ttl_minutes:", "auto_focus:"):
            self.assertIn(field, services_text)
        for svc in ("set_status_pill:", "play_chime:", "speak:", "set_audio_mute:"):
            self.assertIn(svc, services_text)

    def test_n4hab_v2_beacon_telemetry_pill_audio_and_mtu(self) -> None:
        from custom_components.note4_ble.protocol import (
            COMMAND_AUDIO_MUTE_MESSAGE_TYPE,
            COMMAND_PLAY_CHIME_MESSAGE_TYPE,
            HELLO_ACK_TELEMETRY_TYPE,
            HelloAckTelemetry,
            StatusPillSnapshot,
            build_audio_mute_frame,
            build_audio_stream_begin_frame,
            build_audio_stream_chunk_frame,
            build_audio_stream_end_frame,
            build_play_chime_frame,
            decode_hello_ack_telemetry,
            decode_ima_adpcm_8k_to_16k,
            decode_status_pill_snapshot,
            encode_hello_ack_telemetry,
            encode_ima_adpcm_8k,
            encode_status_pill_snapshot,
            encode_tlv,
            parse_audio_stream_ack,
            parse_command_status_reply,
        )
        from custom_components.note4_ble.sync_manager import acquire_client_mtu
        import math

        # 1. Exact C++ golden vector parity for 18-byte N4-HAB v2 Primary ADV beacon
        raw_v2 = bytes.fromhex("02b45e030802443322111410eb0011091904")
        beacon = parse_n4hab_beacon(raw_v2)
        self.assertIsNotNone(beacon)
        assert beacon is not None
        self.assertEqual(beacon.version, 2)
        self.assertEqual(beacon.battery_pct, 94)
        self.assertEqual(beacon.battery_mv, 4116)
        self.assertEqual(beacon.panel_temp_c, 23.5)
        self.assertTrue(beacon.charging)
        self.assertTrue(beacon.button_sync_req)
        self.assertTrue(beacon.audio_muted)
        self.assertTrue(beacon.timer_active)
        self.assertEqual(beacon.active_card, 1)
        self.assertEqual(beacon.alert_rev_lo, 2)
        self.assertEqual(beacon.pill_rev_lo, 4)
        self.assertEqual(beacon.boot_nonce, 0x11223344)

        # 2. 36-byte HelloAckTelemetry TLV round-trip & power estimator
        tel = HelloAckTelemetry(
            last_wake_reason=3,
            battery_mv=4116,
            panel_temp_deci_c=230,
            battery_pct=97,
            power_flags=0x05,
            wake_count=42,
            active_ms_total=123456,
            ble_conn_ms_total=4567,
            epd_energy_mj_total=890,
            epd_full_count=4,
            epd_partial_count=19,
            audio_pa_ms_total=1500,
            free_heap_kb=210,
            ble_mtu=256,
        )
        tel_bytes = encode_hello_ack_telemetry(tel)
        self.assertEqual(len(tel_bytes), 36)
        self.assertEqual(decode_hello_ack_telemetry(tel_bytes), tel)

        # 3. 0x0105 StatusPillSnapshot round-trip matching C++ length & bytes
        pill = StatusPillSnapshot(
            text="洗衣机",
            inverted=True,
            has_timer=True,
            chime_on_expire=True,
            icon_id=2,
            updated_at=1797170000,
            expires_at=1797173600,
            timer_end_unix=1797170720,
            timer_total_seconds=720,
        )
        pill_bytes = encode_status_pill_snapshot(pill)
        self.assertEqual(len(pill_bytes), 29)
        self.assertEqual(decode_status_pill_snapshot(pill_bytes), pill)

        # 4. Audio command & stream frames
        chime_f = decode_frame(build_play_chime_frame(chime_id=2, volume=65, sequence=5))
        self.assertEqual(chime_f.header.message_class, MessageClass.COMMAND)
        self.assertEqual(chime_f.header.message_type, COMMAND_PLAY_CHIME_MESSAGE_TYPE)
        mute_f = decode_frame(build_audio_mute_frame(muted=True, sequence=6))
        self.assertEqual(mute_f.header.message_type, COMMAND_AUDIO_MUTE_MESSAGE_TYPE)

        # 5. IMA-ADPCM 8kHz encode -> 16kHz decode round-trip
        pcm_samples = [int(12000 * math.sin(2.0 * math.pi * 440.0 * i / 8000.0)) for i in range(161)]
        pcm_raw = struct.pack(f"<{len(pcm_samples)}h", *pcm_samples)
        adpcm = encode_ima_adpcm_8k(pcm_raw)
        self.assertEqual(len(adpcm), 4 + 80)
        pcm_16k = decode_ima_adpcm_8k_to_16k(adpcm)
        self.assertEqual(len(pcm_16k), 320)
        self.assertGreater(max(pcm_16k), 8000)
        self.assertLess(min(pcm_16k), -8000)

        # 6. acquire_client_mtu calls _acquire_mtu when _mtu_size is None
        class _FakeBackend:
            _mtu_size = None
            called = False

            async def _acquire_mtu(self) -> None:
                self.called = True
                self._mtu_size = 256

        class _FakeClient:
            def __init__(self) -> None:
                self._backend = _FakeBackend()

            @property
            def mtu_size(self) -> int:
                return self._backend._mtu_size or 23

        fake = _FakeClient()
        acquired = asyncio.run(acquire_client_mtu(fake))
        self.assertTrue(fake._backend.called)
        self.assertEqual(acquired, 256)

        # 7. Manager beacon ingestion + power estimator
        mgr = Note4BleSyncManager(
            None,
            entry_id="test",
            mac="44:B1:76:AF:F2:42",
            todo_entities=[],
            weather_entity=None,
            weather_place=None,
        )
        mgr._update_beacon_state(beacon)
        self.assertEqual(mgr.battery_mv, 4116)
        self.assertEqual(mgr.panel_temp_c, 23.5)
        self.assertEqual(mgr.should_connect_for_beacon(beacon), (True, "beacon_button_sync"))
        mgr._ingest_hello_ack_telemetry(tel, now_s=1000.0)
        tel2 = HelloAckTelemetry(
            last_wake_reason=3,
            battery_mv=4110,
            panel_temp_deci_c=232,
            battery_pct=96,
            power_flags=0x00,
            wake_count=43,
            active_ms_total=124456,
            ble_conn_ms_total=4667,
            epd_energy_mj_total=908,
            epd_full_count=4,
            epd_partial_count=20,
            audio_pa_ms_total=1500,
            free_heap_kb=208,
            ble_mtu=256,
        )
        mgr._ingest_hello_ack_telemetry(tel2, now_s=1060.0)
        self.assertIsNotNone(mgr.estimated_power_mw)
        self.assertGreater(mgr.estimated_power_mw or 0.0, 0.0)
        self.assertEqual(mgr.epd_total_refreshes, 24)
        self.assertEqual(mgr.last_ble_mtu, 256)

    def test_card4_renderer_rle_and_stream_framing(self) -> None:
        from custom_components.note4_ble.card_renderer import (
            CARD_BYTES,
            RoomReading,
            render_climate_card_1bpp,
        )
        from custom_components.note4_ble.protocol import (
            STREAM_CARD_ACK_MESSAGE_TYPE,
            STREAM_CARD_BEGIN_MESSAGE_TYPE,
            STREAM_CARD_CHUNK_MESSAGE_TYPE,
            STREAM_CARD_END_MESSAGE_TYPE,
            build_card_stream_begin_frame,
            build_card_stream_chunk_frame,
            build_card_stream_end_frame,
            decode_packbits_rle,
            encode_packbits_rle,
            parse_card_stream_ack,
        )
        import zlib

        raw = render_climate_card_1bpp(
            title="HOME CLIMATE 24H",
            samples=[21.2, 20.9, 21.8, 23.4, 24.1, 22.8, 22.0],
            rooms=[
                RoomReading("LIVING", "23.4C", "RH 48%"),
                RoomReading("BEDROOM", "22.1C", "RH 52%"),
                RoomReading("AIR PM2.5", "14", "GOOD"),
            ],
        )
        self.assertEqual(len(raw), CARD_BYTES)
        # Ensure real ink was drawn (not blank white or solid black).
        white_bytes = raw.count(0xFF)
        self.assertGreater(white_bytes, CARD_BYTES // 2)
        self.assertLess(white_bytes, CARD_BYTES - 200)

        rle = encode_packbits_rle(raw)
        self.assertLess(len(rle), 5000)  # Typical Swiss card compresses >3x!
        self.assertEqual(decode_packbits_rle(rle), raw)

        crc = zlib.crc32(rle) & 0xFFFFFFFF
        bf = decode_frame(
            build_card_stream_begin_frame(
                stream_id=7, revision=42, total_bytes=len(rle), crc32=crc, sequence=3
            )
        )
        self.assertEqual(bf.header.message_class, MessageClass.STREAM)
        self.assertEqual(bf.header.message_type, STREAM_CARD_BEGIN_MESSAGE_TYPE)
        self.assertEqual(len(bf.payload), 22)

        cf = decode_frame(
            build_card_stream_chunk_frame(stream_id=7, offset=0, chunk=rle[:120], sequence=4)
        )
        self.assertEqual(cf.header.message_type, STREAM_CARD_CHUNK_MESSAGE_TYPE)

        ef = decode_frame(
            build_card_stream_end_frame(stream_id=7, crc32=crc, sequence=5)
        )
        self.assertEqual(ef.header.message_type, STREAM_CARD_END_MESSAGE_TYPE)

        ack_bytes = encode_frame(
            FrameHeader(
                message_class=MessageClass.STREAM,
                flags=int(FrameFlag.RESPONSE),
                message_type=STREAM_CARD_ACK_MESSAGE_TYPE,
                request_id=30,
                sequence=5,
            ),
            struct.pack("<HBI", 7, 0, len(rle)),
        )
        ack = parse_card_stream_ack(decode_frame(ack_bytes), 7)
        self.assertEqual(ack.status, 0)
        self.assertEqual(ack.received_bytes, len(rle))


if __name__ == "__main__":
    unittest.main()
