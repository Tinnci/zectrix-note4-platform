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
    TODO_SYNC_KEY,
    WEATHER_SYNC_KEY,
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
    build_hello_frame,
    compute_hub_hmac,
    decode_clock_sample,
    decode_frame,
    decode_tlvs,
    decode_todo_snapshot,
    encode_frame,
    encode_tlv,
    parse_hub_psk,
    parse_n4hab_beacon,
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


if __name__ == "__main__":
    unittest.main()
