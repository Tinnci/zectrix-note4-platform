"""Unit tests for the Note4 E-Ink BLE Home Assistant custom integration."""

from __future__ import annotations

import asyncio
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import struct
import sys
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
    DURABLE_ACK_MESSAGE_TYPE,
    HELLO_ACK_PEER_AUTHORIZED_FLAG,
    HELLO_ACK_STATUS_OK,
    HELLO_ACK_STATUS_REJECTED,
    HELLO_ACK_STATUS_TYPE,
    HELLO_CLOCK_SAMPLE_TYPE,
    HELLO_COMPANION_IDENTITY_TYPE,
    SYNC_TLV_KEY,
    SYNC_TLV_RESULT,
    SYNC_TLV_REVISION,
    TODO_SYNC_KEY,
    WEATHER_SYNC_KEY,
    ControlMessage,
    FragmentReassembler,
    FrameFlag,
    FrameHeader,
    MessageClass,
    ProtocolError,
    SyncReply,
    TodoItem,
    decode_clock_sample,
    decode_frame,
    decode_tlvs,
    decode_todo_snapshot,
    encode_frame,
    encode_tlv,
)
from custom_components.note4_ble.sync_manager import (  # noqa: E402
    DurableSyncState,
    build_local_clock_sample,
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


if __name__ == "__main__":
    unittest.main()
