"""Unit tests for Note4 Home Assistant BLE Central Sync Daemon.

Run with:
    uv run tools/ha-ble-central/test_ha_ble_central.py -v
"""

from __future__ import annotations

import asyncio
from datetime import datetime, timedelta, timezone
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

_THIS_DIR = Path(__file__).resolve().parent
_REPO_ROOT = _THIS_DIR.parent.parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

from daemon import current_clock_sample, run_sync_protocol, sync_is_due
from ha_client import (
    HomeAssistantClient,
    SyncStateStore,
    parse_todo_response,
    parse_weather_state,
)
from protocol import (
    DURABLE_ACK_MESSAGE_TYPE,
    DURABLE_STATE_MESSAGE_TYPE,
    DURABLE_VALUE_CAPACITY,
    HELLO_ACK_PEER_AUTHORIZED_FLAG,
    HELLO_ACK_STATUS_OK,
    HELLO_ACK_STATUS_TYPE,
    HELLO_SYNC_CURSORS_TYPE,
    NOTE_TO_PHONE_UUID,
    PHONE_TO_NOTE_UUID,
    SERVICE_UUID,
    SYNC_TLV_KEY,
    SYNC_TLV_RESULT,
    SYNC_TLV_REVISION,
    SYNC_TLV_VALUE,
    TODO_SYNC_KEY,
    WEATHER_SYNC_KEY,
    ClockSample,
    ControlMessage,
    FragmentReassembler,
    Frame,
    FrameFlag,
    FrameHeader,
    MessageClass,
    ProtocolError,
    SyncCursor,
    SyncReply,
    TodoItem,
    TodoSnapshot,
    WeatherSnapshot,
    build_durable_state_put_frame,
    build_hello_frame,
    crc32,
    decode_clock_sample,
    decode_frame,
    decode_sync_cursors,
    decode_tlvs,
    decode_todo_snapshot,
    decode_weather_snapshot,
    encode_clock_sample,
    encode_fragments,
    encode_frame,
    encode_sync_cursors,
    encode_tlv,
    encode_todo_snapshot,
    encode_weather_snapshot,
    parse_durable_ack,
    parse_hello_ack,
)


class GoldenVectorsTest(unittest.TestCase):
    """Verify byte-for-byte wire compatibility against protocol/golden-vectors.json."""

    def test_golden_vectors_frame_crc_and_fragments(self) -> None:
        vectors_path = _REPO_ROOT / "protocol" / "golden-vectors.json"
        self.assertTrue(vectors_path.exists(), f"Missing {vectors_path}")
        doc = json.loads(vectors_path.read_text(encoding="utf-8"))
        self.assertEqual(doc["format"], "note4-companion-golden-vectors")

        for vec in doc["vectors"]:
            with self.subTest(vector=vec["name"]):
                hdr = vec["header"]
                payload = bytes.fromhex(vec["payload_hex"])
                expected_frame = bytes.fromhex(vec["frame_hex"])

                frame_header = FrameHeader(
                    message_class=MessageClass(hdr["message_class"]),
                    flags=hdr["flags"],
                    message_type=hdr["message_type"],
                    request_id=hdr["request_id"],
                    sequence=hdr["sequence"],
                )
                encoded = encode_frame(frame_header, payload)
                self.assertEqual(encoded, expected_frame)

                # Verify CRC matches golden value
                computed_crc = crc32(payload, crc32(encoded[:20]))
                self.assertEqual(computed_crc, vec["crc32"])

                # Decode back and verify fields
                decoded = decode_frame(expected_frame)
                self.assertEqual(decoded.header, frame_header)
                self.assertEqual(decoded.payload, payload)

                # Verify fragmentation & reassembly if present
                if "fragments_at_packet_capacity_23" in vec:
                    expected_frags = [
                        bytes.fromhex(h) for h in vec["fragments_at_packet_capacity_23"]
                    ]
                    actual_frags = encode_fragments(encoded, frame_id=42, packet_capacity=23)
                    self.assertEqual(actual_frags, expected_frags)

                    reassembler = FragmentReassembler()
                    reassembled = None
                    for idx, pkt in enumerate(actual_frags):
                        reassembled = reassembler.accept(pkt)
                        if idx < len(actual_frags) - 1:
                            self.assertIsNone(reassembled)
                    self.assertEqual(reassembled, expected_frame)

    def test_ble_uuids_match_nimble_little_endian(self) -> None:
        self.assertEqual(SERVICE_UUID, "10c15e3f-15a9-0895-bb47-e24a678f299d")
        self.assertEqual(PHONE_TO_NOTE_UUID, "11c15e3f-15a9-0895-bb47-e24a678f299d")
        self.assertEqual(NOTE_TO_PHONE_UUID, "12c15e3f-15a9-0895-bb47-e24a678f299d")


class ProtocolPrimitivesTest(unittest.TestCase):
    def test_clock_sample_round_trip(self) -> None:
        cst = ClockSample(unix_milliseconds=1770000000123, utc_offset_seconds=28800)
        raw = encode_clock_sample(cst)
        self.assertEqual(len(raw), 12)
        self.assertEqual(decode_clock_sample(raw), cst)

        neg = ClockSample(unix_milliseconds=1770000000000, utc_offset_seconds=-18000)
        self.assertEqual(decode_clock_sample(encode_clock_sample(neg)), neg)

        with self.assertRaises(ProtocolError):
            encode_clock_sample(ClockSample(unix_milliseconds=1000, utc_offset_seconds=60000))

    def test_sync_cursors_round_trip(self) -> None:
        cursors = [
            SyncCursor(key=WEATHER_SYNC_KEY, outbound_acknowledged=2, inbound_applied=0, pending_revision=3),
            SyncCursor(key=TODO_SYNC_KEY, outbound_acknowledged=5, inbound_applied=0, pending_revision=0),
        ]
        raw = encode_sync_cursors(cursors)
        self.assertEqual(len(raw), 4 + 14 * 2)
        self.assertEqual(decode_sync_cursors(raw), cursors)

        with self.assertRaises(ProtocolError):
            encode_sync_cursors([SyncCursor(key=TODO_SYNC_KEY, outbound_acknowledged=5, pending_revision=5)])

    def test_durable_state_put_and_ack_round_trip(self) -> None:
        payload_val = b"\x01\x02\x03"
        raw_put = build_durable_state_put_frame(
            key=TODO_SYNC_KEY, revision=7, value=payload_val, sequence=2
        )
        frame = decode_frame(raw_put)
        self.assertEqual(frame.header.message_class, MessageClass.DURABLE_STATE)
        self.assertEqual(frame.header.message_type, DURABLE_STATE_MESSAGE_TYPE)
        self.assertEqual(frame.header.flags, int(FrameFlag.ACK_REQUESTED | FrameFlag.RETRIABLE))
        self.assertEqual(frame.header.sequence, 2)
        self.assertEqual(frame.header.request_id, 2)

        tlvs = {t.field_type: t for t in decode_tlvs(frame.payload)}
        self.assertTrue(tlvs[SYNC_TLV_KEY].required)
        self.assertEqual(struct.unpack("<H", tlvs[SYNC_TLV_KEY].value)[0], TODO_SYNC_KEY)
        self.assertEqual(struct.unpack("<I", tlvs[SYNC_TLV_REVISION].value)[0], 7)
        self.assertEqual(tlvs[SYNC_TLV_VALUE].value, payload_val)

        # Build a DurableAck frame like note4_sync_session.cc
        ack_payload = (
            encode_tlv(SYNC_TLV_KEY, struct.pack("<H", TODO_SYNC_KEY), required=True)
            + encode_tlv(SYNC_TLV_REVISION, struct.pack("<I", 7), required=True)
            + encode_tlv(SYNC_TLV_RESULT, bytes([int(SyncReply.ACCEPTED)]), required=True)
        )
        ack_raw = encode_frame(
            FrameHeader(
                message_class=MessageClass.CONTROL,
                flags=int(FrameFlag.RESPONSE),
                message_type=DURABLE_ACK_MESSAGE_TYPE,
                request_id=2,
                sequence=2,
            ),
            ack_payload,
        )
        ack = parse_durable_ack(decode_frame(ack_raw))
        self.assertEqual(ack.key, TODO_SYNC_KEY)
        self.assertEqual(ack.revision, 7)
        self.assertEqual(ack.result, SyncReply.ACCEPTED)
        self.assertEqual(ack.sequence, 2)


class TodoSnapshotTest(unittest.TestCase):
    def test_cjk_round_trip_and_flags(self) -> None:
        snap = TodoSnapshot(
            items=[
                TodoItem(text="买牛奶和鸡蛋", completed=False, priority=2),
                TodoItem(text="给Note4刷固件", completed=False, priority=3),
                TodoItem(text="寄快递", completed=True, priority=1),
            ],
            updated_at=1770000000,
            expires_at=0,
        )
        raw = encode_todo_snapshot(snap)
        self.assertLessEqual(len(raw), DURABLE_VALUE_CAPACITY)
        # Verify wire layout offsets
        self.assertEqual(raw[0], 1)  # version
        self.assertEqual(raw[1], 0)  # flags
        self.assertEqual(struct.unpack_from("<I", raw, 2)[0], 1770000000)
        self.assertEqual(struct.unpack_from("<I", raw, 6)[0], 0)
        self.assertEqual(raw[10], 3)  # item_count

        decoded = decode_todo_snapshot(raw)
        self.assertEqual(decoded, snap)

    def test_utf8_boundary_truncation_and_control_char_stripping(self) -> None:
        # 13 CJK chars = 39 bytes -> must truncate cleanly to 12 chars = 36 bytes
        cjk_13 = "一二三四五六七八九十甲乙丙"
        # 35 ASCII + 1 CJK (3 bytes) -> must truncate cleanly to 35 ASCII bytes
        mixed = "a" * 35 + "中"
        # Control chars & whitespace collapse
        dirty = "\x00\x07  买\t菜\r\n回\x1b家\x7f  "
        only_controls = "\x00\x01\x1f\x7f   \n"

        raw = encode_todo_snapshot(
            TodoSnapshot(
                items=[
                    TodoItem(text=cjk_13),
                    TodoItem(text=mixed),
                    TodoItem(text=dirty),
                    TodoItem(text=only_controls),
                ],
                updated_at=1770000100,
            )
        )
        decoded = decode_todo_snapshot(raw)
        self.assertEqual(len(decoded.items), 3)
        self.assertEqual(decoded.items[0].text, "一二三四五六七八九十甲乙")
        self.assertEqual(len(decoded.items[0].text.encode("utf-8")), 36)
        self.assertEqual(decoded.items[1].text, "a" * 35)
        self.assertEqual(decoded.items[2].text, "买 菜 回家")

    def test_max_items_and_256_byte_cap_set_has_more(self) -> None:
        # 10 short items -> capped at 8 with has_more_items=True
        short_items = [TodoItem(text=f"Task {i}") for i in range(10)]
        raw_short = encode_todo_snapshot(TodoSnapshot(items=short_items, updated_at=1770000200))
        dec_short = decode_todo_snapshot(raw_short)
        self.assertEqual(len(dec_short.items), 8)
        self.assertTrue(dec_short.has_more_items)
        self.assertLessEqual(len(raw_short), DURABLE_VALUE_CAPACITY)

        # 8 max-length items (36B each): 11 + 8*38 = 315 > 256 -> must stop at 6 items (11+6*38=239 <= 256)
        long_items = [TodoItem(text="X" * 36) for _ in range(8)]
        raw_long = encode_todo_snapshot(TodoSnapshot(items=long_items, updated_at=1770000200))
        self.assertLessEqual(len(raw_long), DURABLE_VALUE_CAPACITY)
        dec_long = decode_todo_snapshot(raw_long)
        self.assertEqual(len(dec_long.items), 6)
        self.assertTrue(dec_long.has_more_items)


class WeatherSnapshotTest(unittest.TestCase):
    def test_encode_decode_bounds(self) -> None:
        snap = WeatherSnapshot(
            place="上海 浦东",
            deci_celsius=-125,
            code=61,
            observed_at=1770000000,
            expires_at=1770000000 + 10800,
        )
        raw = encode_weather_snapshot(snap)
        self.assertGreaterEqual(len(raw), 14)
        self.assertLessEqual(len(raw), 61)
        self.assertEqual(decode_weather_snapshot(raw), snap)

        # Invalid WMO code
        with self.assertRaises(ProtocolError):
            encode_weather_snapshot(
                WeatherSnapshot(place="Home", deci_celsius=200, code=42, observed_at=1770000000, expires_at=1770003600)
            )
        # Temperature out of bounds
        with self.assertRaises(ProtocolError):
            encode_weather_snapshot(
                WeatherSnapshot(place="Home", deci_celsius=1001, code=0, observed_at=1770000000, expires_at=1770003600)
            )
        # Expiry > 6h (21600s)
        with self.assertRaises(ProtocolError):
            encode_weather_snapshot(
                WeatherSnapshot(place="Home", deci_celsius=200, code=0, observed_at=1770000000, expires_at=1770000000 + 21601)
            )
        # Observed before 2000-01-01
        with self.assertRaises(ProtocolError):
            encode_weather_snapshot(
                WeatherSnapshot(place="Home", deci_celsius=200, code=0, observed_at=946684799, expires_at=946684899)
            )

    def test_ha_weather_state_parsing_and_fahrenheit_conversion(self) -> None:
        ha_payload = {
            "entity_id": "weather.home",
            "state": "partlycloudy",
            "attributes": {
                "temperature": 68.0,
                "temperature_unit": "°F",
                "friendly_name": "Shanghai Home",
            },
        }
        snap = parse_weather_state(ha_payload, now=1770000000)
        self.assertEqual(snap.code, 2)
        self.assertEqual(snap.deci_celsius, 200)  # 68F == 20.0C
        self.assertEqual(snap.place, "Shanghai Home")
        self.assertEqual(snap.expires_at - snap.observed_at, 10800)


class HomeAssistantClientAndStoreTest(unittest.TestCase):
    def test_parse_todo_response_sorts_incomplete_first(self) -> None:
        ha_resp = {
            "changed_states": [],
            "service_response": {
                "todo.shopping_list": {
                    "items": [
                        {"summary": "已完成A", "status": "completed"},
                        {"summary": "待办1", "status": "needs_action", "priority": "high"},
                        {"summary": "已完成B", "status": "completed"},
                        {"summary": "待办2", "status": "needs_action"},
                    ]
                }
            },
        }
        items = parse_todo_response(ha_resp, "todo.shopping_list")
        self.assertEqual([i.text for i in items], ["待办1", "待办2", "已完成A", "已完成B"])
        self.assertEqual([i.completed for i in items], [False, False, True, True])
        self.assertEqual(items[0].priority, 3)

    def test_http_fetch_todo_items_mocked(self) -> None:
        body = json.dumps(
            {
                "service_response": {
                    "todo.desk": {
                        "items": [{"summary": "Check BLE", "status": "needs_action"}]
                    }
                }
            }
        ).encode("utf-8")

        class _FakeResp(io.BytesIO):
            def __enter__(self) -> "_FakeResp":
                return self

            def __exit__(self, *args: object) -> None:
                self.close()

        captured = {}

        def _fake_urlopen(req, timeout=None):
            captured["url"] = req.full_url
            captured["auth"] = req.get_header("Authorization")
            captured["body"] = json.loads(req.data.decode("utf-8"))
            return _FakeResp(body)

        client = HomeAssistantClient("http://192.168.31.175:8123", "secret-token")
        with patch("urllib.request.urlopen", side_effect=_fake_urlopen):
            items = client.fetch_todo_items("todo.desk")

        self.assertEqual(
            captured["url"],
            "http://192.168.31.175:8123/api/services/todo/get_items?return_response",
        )
        self.assertEqual(captured["auth"], "Bearer secret-token")
        self.assertEqual(captured["body"], {"entity_id": "todo.desk"})
        self.assertEqual(len(items), 1)
        self.assertEqual(items[0].text, "Check BLE")

    def test_monotonic_revision_persistence_skips_unchanged_content(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            state_path = Path(tmp) / "state.json"
            store = SyncStateStore.load(state_path)
            cid = store.companion_id

            items_v1 = [TodoItem(text="买咖啡", completed=False)]
            self.assertTrue(store.update_todo(items_v1, now=1770000000))
            self.assertEqual(store.keys[TODO_SYNC_KEY].revision, 1)
            self.assertEqual(store.keys[TODO_SYNC_KEY].acked_revision, 0)

            # Same items at a later timestamp must NOT bump revision
            self.assertFalse(store.update_todo(items_v1, now=1770000500))
            self.assertEqual(store.keys[TODO_SYNC_KEY].revision, 1)

            # Ack revision 1 and reload from disk
            store.mark_acked(TODO_SYNC_KEY, 1)
            reloaded = SyncStateStore.load(state_path)
            self.assertEqual(reloaded.companion_id, cid)
            self.assertEqual(reloaded.keys[TODO_SYNC_KEY].revision, 1)
            self.assertEqual(reloaded.keys[TODO_SYNC_KEY].acked_revision, 1)
            self.assertEqual(reloaded.pending_items(), [])

            # Modified list bumps revision monotonically to 2
            items_v2 = [TodoItem(text="买咖啡", completed=True)]
            self.assertTrue(reloaded.update_todo(items_v2, now=1770001000))
            self.assertEqual(reloaded.keys[TODO_SYNC_KEY].revision, 2)
            self.assertEqual(len(reloaded.pending_items()), 1)


class DaemonProtocolFlowTest(unittest.TestCase):
    def test_end_to_end_mock_ble_sync_session(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            store = SyncStateStore.load(Path(tmp) / "state.json")
            store.update_todo([TodoItem(text="写周报", completed=False)], now=1770000000)
            store.update_weather(
                WeatherSnapshot(
                    place="Shanghai",
                    deci_celsius=225,
                    code=1,
                    observed_at=1770000000,
                    expires_at=1770010800,
                ),
                now=1770000000,
            )

            due, reason = sync_is_due(store, clock_sync_interval_seconds=3600, now=1770000005)
            self.assertTrue(due)
            self.assertIn("0x0102", reason)
            self.assertIn("0x0103", reason)

            note4_reassembler = FragmentReassembler()
            incoming_from_note4: asyncio.Queue[Frame] = asyncio.Queue()
            received_on_note4: list[Frame] = []

            async def _mock_write(pkt: bytes) -> None:
                complete = note4_reassembler.accept(pkt)
                if complete is None:
                    return
                frame = decode_frame(complete)
                received_on_note4.append(frame)

                if (
                    frame.header.message_class == MessageClass.CONTROL
                    and frame.header.message_type == int(ControlMessage.HELLO)
                ):
                    status_val = struct.pack("<BBH", HELLO_ACK_STATUS_OK, HELLO_ACK_PEER_AUTHORIZED_FLAG, 0)
                    ack_payload = (
                        encode_tlv(HELLO_ACK_STATUS_TYPE, status_val, required=True)
                        + encode_tlv(HELLO_SYNC_CURSORS_TYPE, encode_sync_cursors([]), required=True)
                    )
                    ack_raw = encode_frame(
                        FrameHeader(
                            message_class=MessageClass.CONTROL,
                            flags=int(FrameFlag.RESPONSE),
                            message_type=int(ControlMessage.HELLO_ACK),
                            request_id=frame.header.request_id,
                            sequence=1,
                        ),
                        ack_payload,
                    )
                    await incoming_from_note4.put(decode_frame(ack_raw))
                elif (
                    frame.header.message_class == MessageClass.DURABLE_STATE
                    and frame.header.message_type == DURABLE_STATE_MESSAGE_TYPE
                ):
                    tlvs = {t.field_type: t.value for t in decode_tlvs(frame.payload)}
                    key = struct.unpack("<H", tlvs[SYNC_TLV_KEY])[0]
                    rev = struct.unpack("<I", tlvs[SYNC_TLV_REVISION])[0]
                    ack_payload = (
                        encode_tlv(SYNC_TLV_KEY, struct.pack("<H", key), required=True)
                        + encode_tlv(SYNC_TLV_REVISION, struct.pack("<I", rev), required=True)
                        + encode_tlv(SYNC_TLV_RESULT, bytes([int(SyncReply.ACCEPTED)]), required=True)
                    )
                    ack_raw = encode_frame(
                        FrameHeader(
                            message_class=MessageClass.CONTROL,
                            flags=int(FrameFlag.RESPONSE),
                            message_type=DURABLE_ACK_MESSAGE_TYPE,
                            request_id=frame.header.sequence,
                            sequence=frame.header.sequence,
                        ),
                        ack_payload,
                    )
                    await incoming_from_note4.put(decode_frame(ack_raw))

            cst_dt = datetime(2026, 12, 13, 19, 30, 0, tzinfo=timezone(timedelta(hours=8)))
            clock = current_clock_sample(cst_dt)
            self.assertEqual(clock.utc_offset_seconds, 28800)

            result = asyncio.run(
                run_sync_protocol(
                    write_packet=_mock_write,
                    incoming_frames=incoming_from_note4,
                    store=store,
                    packet_capacity=23,  # exercises multi-fragment writes
                    clock_sample=clock,
                    request_id=100,
                )
            )
            self.assertTrue(result["clock_synced"])
            self.assertEqual(result["pushed"], [(WEATHER_SYNC_KEY, 1), (TODO_SYNC_KEY, 1)])
            self.assertEqual(len(received_on_note4), 3)
            self.assertEqual([f.header.sequence for f in received_on_note4], [1, 2, 3])
            self.assertEqual(store.pending_items(), [])

            # After sync, nothing should be due until clock interval elapses
            due_after, _ = sync_is_due(store, clock_sync_interval_seconds=3600)
            self.assertFalse(due_after)


if __name__ == "__main__":
    unittest.main()
