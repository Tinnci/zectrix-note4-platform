"""Note4 Companion BLE wire protocol, TLV framing, and durable state codecs.

Matches C++ definitions byte-for-byte:
  - components/note4_companion/include/note4_companion_protocol.h
  - components/note4_companion/note4_companion_protocol.cc
  - components/note4_companion/include/note4_sync_session.h
  - components/note4_companion/note4_sync_session.cc
  - components/note4_companion/include/note4_weather_sync.h
  - components/note4_companion/include/note4_todo_sync.h
  - components/note4_companion/include/note4_alert_sync.h
  - components/note4_connectivity/note4_ble_link_impl.h
  - protocol/golden-vectors.json
"""

from __future__ import annotations

from dataclasses import dataclass, field
from enum import IntEnum, IntFlag
import hashlib
import hmac
import struct
import unicodedata
import zlib

# ---------------------------------------------------------------------------
# BLE GATT UUIDs (canonical RFC 4122 big-endian strings matching NimBLE LE)
# ---------------------------------------------------------------------------
SERVICE_UUID = "10c15e3f-15a9-0895-bb47-e24a678f299d"
PHONE_TO_NOTE_UUID = "11c15e3f-15a9-0895-bb47-e24a678f299d"
NOTE_TO_PHONE_UUID = "12c15e3f-15a9-0895-bb47-e24a678f299d"

# ---------------------------------------------------------------------------
# Frame & fragment constants
# ---------------------------------------------------------------------------
FRAME_MAGIC = 0x435A
PROTOCOL_MAJOR = 1
PROTOCOL_MINOR = 0
FRAME_HEADER_SIZE = 24
MAXIMUM_PAYLOAD_SIZE = 4096
MAXIMUM_FRAME_SIZE = FRAME_HEADER_SIZE + MAXIMUM_PAYLOAD_SIZE
MAXIMUM_TLV_VALUE_SIZE = 2048

FRAGMENT_MAGIC = 0xA7
FRAGMENT_VERSION = 1
FRAGMENT_HEADER_SIZE = 8
FRAGMENT_START = 1 << 0
FRAGMENT_END = 1 << 1

REQUIRED_FIELD_BIT = 0x8000

# Hello TLV types
HELLO_ENROLLMENT_PROOF_TYPE = 1
HELLO_COMPANION_IDENTITY_TYPE = 2
HELLO_ACK_STATUS_TYPE = 3
HELLO_SYNC_CURSORS_TYPE = 4
HELLO_CLOCK_SAMPLE_TYPE = 5
HELLO_HUB_HMAC_TYPE = 6
HELLO_ACK_TELEMETRY_TYPE = 7

CLOCK_SAMPLE_VALUE_SIZE = 12
HELLO_ACK_STATUS_VALUE_SIZE = 4
HELLO_ACK_TELEMETRY_VALUE_SIZE = 36

# N4-HAB v1/v2 (Note4 Home-Hub Auto-Discovery & Zero-Touch HMAC BLE Sync)
HUB_PSK_SIZE = 32
HUB_HMAC_TAG_SIZE = 32
HELLO_HUB_HMAC_VALUE_SIZE = 36  # boot_nonce (uint32 LE) + 32-byte HMAC-SHA256 tag
N4HAB_HMAC_DOMAIN = b"N4HAB1"

N4HAB_BEACON_SERVICE_UUID = "0000fc4e-0000-1000-8000-00805f9b34fb"
N4HAB_BEACON_SHORT_UUID = "fc4e"
N4HAB_BEACON_VERSION = 1
N4HAB_BEACON_VERSION_V2 = 2
N4HAB_BEACON_SIZE = 10
N4HAB_BEACON_V2_SIZE = 18

BEACON_FLAG_UNPAIRED = 1 << 0
BEACON_FLAG_CLOCK_INVALID = 1 << 1
BEACON_FLAG_EXTERNAL_POWER = 1 << 2
BEACON_FLAG_LOW_BATT_RECOVERY = 1 << 3
BEACON_FLAG_HUB_PSK_PROVISIONED = 1 << 4
BEACON_FLAG_CHARGING = 1 << 5
BEACON_FLAG_CHARGE_FULL = 1 << 6
BEACON_FLAG_BUTTON_SYNC = 1 << 7

BEACON_PANEL_TEMP_UNKNOWN = -32768
BEACON_CARD_MASK = 0x07
BEACON_STATE_FLAG_AUDIO_MUTED = 1 << 3
BEACON_STATE_FLAG_TIMER_ACTIVE = 1 << 4

TELEMETRY_TLV_VERSION = 1
TELEMETRY_FLAG_EXTERNAL = 1 << 0
TELEMETRY_FLAG_CHARGING = 1 << 1
TELEMETRY_FLAG_CHARGE_FULL = 1 << 2
TELEMETRY_FLAG_CHARGE_FAULT = 1 << 3
TELEMETRY_FLAG_AUDIO_MUTED = 1 << 4
TELEMETRY_FLAG_QUIET_HOURS = 1 << 5

# Ambient audio command & BLE stream message types
COMMAND_PLAY_CHIME_MESSAGE_TYPE = 10
COMMAND_AUDIO_MUTE_MESSAGE_TYPE = 12
STREAM_AUDIO_BEGIN_MESSAGE_TYPE = 1
STREAM_AUDIO_CHUNK_MESSAGE_TYPE = 2
STREAM_AUDIO_END_MESSAGE_TYPE = 3
STREAM_AUDIO_ACK_MESSAGE_TYPE = 4
AUDIO_STREAM_CODEC_IMA_ADPCM_8K = 1
MAX_AUDIO_STREAM_BYTES = 32768

# Server-rendered 400x300 1bpp bitmap card BLE stream constants
STREAM_CARD_BEGIN_MESSAGE_TYPE = 11
STREAM_CARD_CHUNK_MESSAGE_TYPE = 12
STREAM_CARD_END_MESSAGE_TYPE = 13
STREAM_CARD_ACK_MESSAGE_TYPE = 14
CARD_STREAM_CODEC_PACKBITS_1BPP = 1
CARD_STREAM_FLAG_AUTO_FOCUS = 1 << 0
CARD_STREAM_FLAG_CLEAR = 1 << 1
CARD_BITMAP_WIDTH = 400
CARD_BITMAP_HEIGHT = 300
CARD_BITMAP_BYTES = (CARD_BITMAP_WIDTH // 8) * CARD_BITMAP_HEIGHT
MAX_CARD_STREAM_BYTES = 16384

CHIME_GENTLE_BELL = 1
CHIME_RAIN_DROP = 2
CHIME_TIMER_DONE = 3
CHIME_URGENT_ALERT = 4
CHIME_SOFT_CLICK = 5

HELLO_ACK_STATUS_OK = 0
HELLO_ACK_STATUS_REJECTED = 1
HELLO_ACK_PEER_AUTHORIZED_FLAG = 1 << 0

# Durable state sync constants
DURABLE_KEY_CAPACITY = 8
DURABLE_VALUE_CAPACITY = 256
DURABLE_STATE_MESSAGE_TYPE = 1
DURABLE_ACK_MESSAGE_TYPE = 3

SYNC_TLV_KEY = 1
SYNC_TLV_REVISION = 2
SYNC_TLV_VALUE = 3
SYNC_TLV_RESULT = 4

# Durable state keys
WEATHER_SYNC_KEY = 0x0102
TODO_SYNC_KEY = 0x0103
ALERT_SYNC_KEY = 0x0104
STATUS_PILL_SYNC_KEY = 0x0105

# Status pill & kitchen timer bounds (0x0105, matching note4_status_pill_sync.h)
STATUS_PILL_VERSION = 1
STATUS_PILL_FLAG_INVERTED = 1 << 0
STATUS_PILL_FLAG_HAS_TIMER = 1 << 1
STATUS_PILL_FLAG_CHIME_ON_EXPIRE = 1 << 2
STATUS_PILL_ALLOWED_FLAGS = (
    STATUS_PILL_FLAG_INVERTED | STATUS_PILL_FLAG_HAS_TIMER | STATUS_PILL_FLAG_CHIME_ON_EXPIRE
)
STATUS_PILL_MAX_ICON_ID = 5
STATUS_PILL_HEADER_BYTES = 20
STATUS_PILL_MAX_TEXT_BYTES = 36
STATUS_PILL_MAX_PAYLOAD_BYTES = STATUS_PILL_HEADER_BYTES + STATUS_PILL_MAX_TEXT_BYTES

# Weather snapshot bounds (matching note4_weather_sync.h)
WEATHER_VERSION = 1
WEATHER_MIN_OBSERVED_AT = 946684800    # 2000-01-01T00:00:00Z
WEATHER_MAX_EXPIRES_AT = 4102444800    # 2100-01-01T00:00:00Z
WEATHER_MAX_TTL_SECONDS = 21600        # 6 hours
WEATHER_MIN_DECI_CELSIUS = -1000
WEATHER_MAX_DECI_CELSIUS = 1000
WEATHER_MAX_PLACE_BYTES = 48

VALID_WMO_CODES: frozenset[int] = frozenset({
    0, 1, 2, 3, 45, 48, 51, 53, 55, 56, 57,
    61, 63, 65, 66, 67, 71, 73, 75, 77,
    80, 81, 82, 85, 86, 95, 96, 99,
})

# Todo snapshot bounds (0x0103)
TODO_VERSION = 1
TODO_FLAG_HAS_MORE = 1 << 0
TODO_MAX_ITEMS = 8
TODO_MAX_TEXT_BYTES = 36
TODO_ITEM_FLAG_COMPLETED = 1 << 0
TODO_ITEM_PRIORITY_SHIFT = 1
TODO_ITEM_PRIORITY_MASK = 0x03

# Alert snapshot bounds (0x0104, matching note4_alert_sync.h)
ALERT_VERSION = 1
ALERT_FLAG_AUTO_FOCUS = 1 << 0
ALERT_HEADER_BYTES = 14
ALERT_MAX_TITLE_BYTES = 36
ALERT_MAX_BODY_BYTES = 72
ALERT_MAX_PAYLOAD_BYTES = ALERT_HEADER_BYTES + ALERT_MAX_TITLE_BYTES + ALERT_MAX_BODY_BYTES  # 122 B

ALERT_SEVERITY_NONE = 0
ALERT_SEVERITY_INFO = 1
ALERT_SEVERITY_ADVISORY = 2
ALERT_SEVERITY_STORM = 3
ALERT_MAX_SEVERITY = ALERT_SEVERITY_STORM


class ProtocolError(ValueError):
    """Raised when a protocol frame, TLV, fragment, or payload is invalid."""


class MessageClass(IntEnum):
    CONTROL = 0
    DURABLE_STATE = 1
    COMMAND = 2
    STREAM = 3


class ControlMessage(IntEnum):
    HELLO = 1
    HELLO_ACK = 2
    DURABLE_ACK = 3


class FrameFlag(IntFlag):
    NONE = 0
    ACK_REQUESTED = 1 << 0
    RESPONSE = 1 << 1
    RETRIABLE = 1 << 2


ALLOWED_FRAME_FLAGS = int(
    FrameFlag.ACK_REQUESTED | FrameFlag.RESPONSE | FrameFlag.RETRIABLE
)


class SyncReply(IntEnum):
    ACCEPTED = 0
    STORE_ERROR = 1
    INVALID = 2
    CAPACITY = 3


# ---------------------------------------------------------------------------
# CRC32
# ---------------------------------------------------------------------------
def crc32(data: bytes, previous: int = 0) -> int:
    """IEEE 802.3 CRC32 matching note4::companion::Crc32."""
    return zlib.crc32(data, previous) & 0xFFFFFFFF


# ---------------------------------------------------------------------------
# Frame encoding & decoding
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class FrameHeader:
    message_class: MessageClass
    message_type: int
    request_id: int
    sequence: int
    flags: int = 0
    major: int = PROTOCOL_MAJOR
    minor: int = PROTOCOL_MINOR


@dataclass(frozen=True)
class Frame:
    header: FrameHeader
    payload: bytes


_FRAME_PREFIX_STRUCT = struct.Struct("<HBBBBHIIHH")  # 20 bytes before CRC32
_FRAME_CRC_STRUCT = struct.Struct("<I")


def encode_frame(header: FrameHeader, payload: bytes = b"") -> bytes:
    """Encode a 24-byte header + payload with IEEE CRC32."""
    msg_class = int(header.message_class)
    if msg_class < 0 or msg_class > int(MessageClass.STREAM):
        raise ProtocolError(f"invalid message_class: {msg_class}")
    flags = int(header.flags)
    if flags & ~ALLOWED_FRAME_FLAGS:
        raise ProtocolError(f"invalid frame flags: 0x{flags:02x}")
    if len(payload) > MAXIMUM_PAYLOAD_SIZE:
        raise ProtocolError(f"payload too large: {len(payload)} > {MAXIMUM_PAYLOAD_SIZE}")
    if not (0 <= header.message_type <= 0xFFFF):
        raise ProtocolError(f"invalid message_type: {header.message_type}")
    if not (0 <= header.request_id <= 0xFFFFFFFF):
        raise ProtocolError(f"invalid request_id: {header.request_id}")
    if not (0 <= header.sequence <= 0xFFFFFFFF):
        raise ProtocolError(f"invalid sequence: {header.sequence}")

    prefix = _FRAME_PREFIX_STRUCT.pack(
        FRAME_MAGIC,
        header.major,
        header.minor,
        msg_class,
        flags,
        header.message_type,
        header.request_id,
        header.sequence,
        len(payload),
        0,  # reserved
    )
    checksum = crc32(payload, crc32(prefix))
    return prefix + _FRAME_CRC_STRUCT.pack(checksum) + payload


def decode_frame(
    data: bytes,
    supported_major: int = PROTOCOL_MAJOR,
    maximum_supported_minor: int = PROTOCOL_MINOR,
) -> Frame:
    """Decode and validate a Note4 companion frame."""
    if len(data) < FRAME_HEADER_SIZE:
        raise ProtocolError("truncated frame")
    (
        magic,
        major,
        minor,
        msg_class_raw,
        flags,
        message_type,
        request_id,
        sequence,
        payload_size,
        reserved,
    ) = _FRAME_PREFIX_STRUCT.unpack_from(data, 0)

    if magic != FRAME_MAGIC:
        raise ProtocolError(f"bad magic: 0x{magic:04x}")
    if major != supported_major or minor > maximum_supported_minor:
        raise ProtocolError(f"unsupported version: {major}.{minor}")
    if msg_class_raw > int(MessageClass.STREAM):
        raise ProtocolError(f"invalid message_class: {msg_class_raw}")
    if flags & ~ALLOWED_FRAME_FLAGS:
        raise ProtocolError(f"invalid flags: 0x{flags:02x}")
    if reserved != 0:
        raise ProtocolError(f"non-zero reserved field: {reserved}")
    if payload_size > MAXIMUM_PAYLOAD_SIZE:
        raise ProtocolError(f"oversized payload: {payload_size}")

    expected_size = FRAME_HEADER_SIZE + payload_size
    if len(data) < expected_size:
        raise ProtocolError("truncated frame payload")
    if len(data) > expected_size:
        raise ProtocolError("trailing bytes after frame payload")

    (expected_crc,) = _FRAME_CRC_STRUCT.unpack_from(data, 20)
    payload = bytes(data[FRAME_HEADER_SIZE:expected_size])
    actual_crc = crc32(payload, crc32(data[:20]))
    if actual_crc != expected_crc:
        raise ProtocolError(
            f"CRC mismatch: expected 0x{expected_crc:08x}, got 0x{actual_crc:08x}"
        )

    return Frame(
        header=FrameHeader(
            major=major,
            minor=minor,
            message_class=MessageClass(msg_class_raw),
            flags=flags,
            message_type=message_type,
            request_id=request_id,
            sequence=sequence,
        ),
        payload=payload,
    )


# ---------------------------------------------------------------------------
# Fragmentation & reassembly
# ---------------------------------------------------------------------------
_FRAG_HEADER_STRUCT = struct.Struct("<BBBBHH")


def fragment_count(frame_size: int, packet_capacity: int) -> int:
    if frame_size <= 0 or frame_size > MAXIMUM_FRAME_SIZE:
        return 0
    if packet_capacity <= FRAGMENT_HEADER_SIZE:
        return 0
    data_capacity = packet_capacity - FRAGMENT_HEADER_SIZE
    return (frame_size + data_capacity - 1) // data_capacity


def encode_fragments(
    frame: bytes, frame_id: int, packet_capacity: int
) -> list[bytes]:
    """Split a complete frame into BLE GATT packets."""
    count = fragment_count(len(frame), packet_capacity)
    if count == 0:
        raise ProtocolError(
            f"cannot fragment frame_size={len(frame)} with packet_capacity={packet_capacity}"
        )
    if not (0 <= frame_id <= 0xFFFF):
        raise ProtocolError(f"invalid frame_id: {frame_id}")

    data_capacity = packet_capacity - FRAGMENT_HEADER_SIZE
    packets: list[bytes] = []
    for index in range(count):
        offset = index * data_capacity
        if offset > 0xFFFF:
            raise ProtocolError("fragment offset exceeds uint16")
        chunk = frame[offset : offset + data_capacity]
        flags = 0
        if index == 0:
            flags |= FRAGMENT_START
        if index + 1 == count:
            flags |= FRAGMENT_END
        header = _FRAG_HEADER_STRUCT.pack(
            FRAGMENT_MAGIC, FRAGMENT_VERSION, flags, 0, frame_id, offset
        )
        packets.append(header + chunk)
    return packets


class FragmentReassembler:
    """Reassembles BLE GATT notification packets into complete frames."""

    def __init__(self) -> None:
        self._buffer = bytearray()
        self._expected_size = 0
        self._frame_id = 0
        self._active = False

    def reset(self) -> None:
        self._buffer.clear()
        self._expected_size = 0
        self._frame_id = 0
        self._active = False

    @property
    def frame_id(self) -> int:
        return self._frame_id

    def accept(self, packet: bytes) -> bytes | None:
        """Feed one fragment packet. Returns complete frame bytes when done, else None."""
        if len(packet) <= FRAGMENT_HEADER_SIZE:
            raise ProtocolError("fragment too short")
        magic, version, flags, reserved, frame_id, offset = (
            _FRAG_HEADER_STRUCT.unpack_from(packet, 0)
        )
        if (
            magic != FRAGMENT_MAGIC
            or version != FRAGMENT_VERSION
            or reserved != 0
            or (flags & ~(FRAGMENT_START | FRAGMENT_END)) != 0
        ):
            raise ProtocolError("malformed fragment header")

        start = (flags & FRAGMENT_START) != 0
        end = (flags & FRAGMENT_END) != 0
        chunk = packet[FRAGMENT_HEADER_SIZE:]

        if start:
            if offset != 0:
                raise ProtocolError("start fragment with non-zero offset")
            self.reset()
            self._active = True
            self._frame_id = frame_id
        elif not self._active or frame_id != self._frame_id:
            raise ProtocolError("unexpected continuation fragment")

        if offset != len(self._buffer):
            raise ProtocolError(
                f"out-of-order fragment: offset={offset}, expected={len(self._buffer)}"
            )
        if len(chunk) > MAXIMUM_FRAME_SIZE - len(self._buffer):
            self.reset()
            raise ProtocolError("reassembled frame exceeds maximum size")

        self._buffer.extend(chunk)

        if self._expected_size == 0 and len(self._buffer) >= FRAME_HEADER_SIZE:
            (frame_magic,) = struct.unpack_from("<H", self._buffer, 0)
            if frame_magic != FRAME_MAGIC:
                self.reset()
                raise ProtocolError(f"bad frame magic in fragment: 0x{frame_magic:04x}")
            (payload_size,) = struct.unpack_from("<H", self._buffer, 16)
            if payload_size > MAXIMUM_PAYLOAD_SIZE:
                self.reset()
                raise ProtocolError(f"oversized payload in fragment: {payload_size}")
            self._expected_size = FRAME_HEADER_SIZE + payload_size

        if self._expected_size != 0 and len(self._buffer) > self._expected_size:
            self.reset()
            raise ProtocolError("fragment data exceeds frame size")

        if end:
            if self._expected_size == 0 or len(self._buffer) != self._expected_size:
                self.reset()
                raise ProtocolError("truncated frame at end fragment")
            completed = bytes(self._buffer)
            self._active = False
            return completed

        if self._expected_size != 0 and len(self._buffer) == self._expected_size:
            self.reset()
            raise ProtocolError("frame size reached without end flag")

        return None


# ---------------------------------------------------------------------------
# TLV encoding & decoding
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class TlvField:
    field_type: int
    value: bytes
    required: bool = False


def encode_tlv(field_type: int, value: bytes, *, required: bool = False) -> bytes:
    if not (0 <= field_type <= 0x7FFF):
        raise ProtocolError(f"invalid TLV type: {field_type}")
    if len(value) > MAXIMUM_TLV_VALUE_SIZE:
        raise ProtocolError(f"TLV value too large: {len(value)}")
    raw_type = field_type | (REQUIRED_FIELD_BIT if required else 0)
    return struct.pack("<HH", raw_type, len(value)) + value


def decode_tlvs(payload: bytes) -> list[TlvField]:
    fields: list[TlvField] = []
    offset = 0
    size = len(payload)
    while offset < size:
        if size - offset < 4:
            raise ProtocolError("truncated TLV header")
        raw_type, value_size = struct.unpack_from("<HH", payload, offset)
        offset += 4
        if value_size > MAXIMUM_TLV_VALUE_SIZE or value_size > size - offset:
            raise ProtocolError("malformed TLV length")
        fields.append(
            TlvField(
                field_type=raw_type & ~REQUIRED_FIELD_BIT,
                required=(raw_type & REQUIRED_FIELD_BIT) != 0,
                value=bytes(payload[offset : offset + value_size]),
            )
        )
        offset += value_size
    return fields


# ---------------------------------------------------------------------------
# Hello / HelloAck / ClockSample / SyncCursors
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class ClockSample:
    unix_milliseconds: int
    utc_offset_seconds: int


def encode_clock_sample(sample: ClockSample) -> bytes:
    if sample.unix_milliseconds < 0 or sample.unix_milliseconds > (1 << 63) - 1:
        raise ProtocolError(f"invalid unix_milliseconds: {sample.unix_milliseconds}")
    if not (-50400 <= sample.utc_offset_seconds <= 50400):
        raise ProtocolError(f"invalid utc_offset_seconds: {sample.utc_offset_seconds}")
    return struct.pack("<Qi", sample.unix_milliseconds, sample.utc_offset_seconds)


def decode_clock_sample(value: bytes) -> ClockSample:
    if len(value) != CLOCK_SAMPLE_VALUE_SIZE:
        raise ProtocolError(f"invalid clock sample length: {len(value)}")
    unix_ms, offset = struct.unpack("<Qi", value)
    if unix_ms > (1 << 63) - 1 or not (-50400 <= offset <= 50400):
        raise ProtocolError("clock sample out of range")
    return ClockSample(unix_milliseconds=unix_ms, utc_offset_seconds=offset)


def encode_enrollment_proof(
    generation: int, token: bytes, companion_id: bytes
) -> bytes:
    if len(token) != 16:
        raise ProtocolError("enrollment token must be 16 bytes")
    if len(companion_id) != 16 or companion_id == b"\x00" * 16:
        raise ProtocolError("companion_id must be 16 non-zero bytes")
    return struct.pack("<I", generation) + token + companion_id


def encode_companion_identity(companion_id: bytes) -> bytes:
    if len(companion_id) != 16 or companion_id == b"\x00" * 16:
        raise ProtocolError("companion_id must be 16 non-zero bytes")
    return bytes(companion_id)


# ---------------------------------------------------------------------------
# N4-HAB v1/v2 Beacon (0xFC4E) & Zero-Touch Hub HMAC-SHA256
# ---------------------------------------------------------------------------
_N4HAB_BEACON_STRUCT = struct.Struct("<BBBBBBI")  # 10 bytes exact (v1)
_N4HAB_BEACON_V2_STRUCT = struct.Struct("<BBBBBBIHhBBBB")  # 18 bytes exact (v2)
_HELLO_ACK_TELEMETRY_STRUCT = struct.Struct("<BBHhBBIIIIHHIHH")  # 36 bytes exact


@dataclass(frozen=True)
class N4HabBeacon:
    """Decoded 10-byte v1 or 18-byte v2 N4-HAB 0xFC4E service-data beacon."""

    version: int
    flags: int
    battery_pct: int
    todo_rev_lo: int
    weather_rev_lo: int
    reserved: int  # v2: alert_rev_lo
    boot_nonce: int
    battery_mv: int = 0
    panel_temp_deci_c: int = BEACON_PANEL_TEMP_UNKNOWN
    epd_refresh_cnt_lo: int = 0
    wake_cnt_lo: int = 0
    ui_state_flags: int = 0
    pill_rev_lo: int = 0

    @property
    def unpaired(self) -> bool:
        return bool(self.flags & BEACON_FLAG_UNPAIRED)

    @property
    def clock_invalid(self) -> bool:
        return bool(self.flags & BEACON_FLAG_CLOCK_INVALID)

    @property
    def external_power(self) -> bool:
        return bool(self.flags & BEACON_FLAG_EXTERNAL_POWER)

    @property
    def low_batt_recovery(self) -> bool:
        return bool(self.flags & BEACON_FLAG_LOW_BATT_RECOVERY)

    @property
    def hub_psk_provisioned(self) -> bool:
        return bool(self.flags & BEACON_FLAG_HUB_PSK_PROVISIONED)

    @property
    def charging(self) -> bool:
        return bool(self.flags & BEACON_FLAG_CHARGING)

    @property
    def charge_full(self) -> bool:
        return bool(self.flags & BEACON_FLAG_CHARGE_FULL)

    @property
    def button_sync_req(self) -> bool:
        return bool(self.flags & BEACON_FLAG_BUTTON_SYNC)

    @property
    def alert_rev_lo(self) -> int:
        return self.reserved

    @property
    def panel_temp_c(self) -> float | None:
        if self.panel_temp_deci_c == BEACON_PANEL_TEMP_UNKNOWN:
            return None
        if -400 <= self.panel_temp_deci_c <= 850:
            return round(self.panel_temp_deci_c / 10.0, 1)
        return None

    @property
    def active_card(self) -> int:
        return self.ui_state_flags & BEACON_CARD_MASK

    @property
    def audio_muted(self) -> bool:
        return bool(self.ui_state_flags & BEACON_STATE_FLAG_AUDIO_MUTED)

    @property
    def timer_active(self) -> bool:
        return bool(self.ui_state_flags & BEACON_STATE_FLAG_TIMER_ACTIVE)


def parse_n4hab_beacon(raw: bytes) -> N4HabBeacon | None:
    """Decode a 10-byte v1 or 18-byte v2 N4-HAB 0xFC4E beacon, or None if invalid."""
    if not isinstance(raw, (bytes, bytearray, memoryview)):
        return None
    if len(raw) == N4HAB_BEACON_SIZE:
        (
            version,
            flags,
            battery_pct,
            todo_rev_lo,
            weather_rev_lo,
            reserved,
            boot_nonce,
        ) = _N4HAB_BEACON_STRUCT.unpack_from(raw, 0)
        if version != N4HAB_BEACON_VERSION:
            return None
        return N4HabBeacon(
            version=version,
            flags=flags,
            battery_pct=battery_pct,
            todo_rev_lo=todo_rev_lo,
            weather_rev_lo=weather_rev_lo,
            reserved=reserved,
            boot_nonce=boot_nonce,
        )
    if len(raw) == N4HAB_BEACON_V2_SIZE:
        (
            version,
            flags,
            battery_pct,
            todo_rev_lo,
            weather_rev_lo,
            alert_rev_lo,
            boot_nonce,
            battery_mv,
            panel_temp_deci_c,
            epd_refresh_cnt_lo,
            wake_cnt_lo,
            ui_state_flags,
            pill_rev_lo,
        ) = _N4HAB_BEACON_V2_STRUCT.unpack_from(raw, 0)
        if version != N4HAB_BEACON_VERSION_V2:
            return None
        return N4HabBeacon(
            version=version,
            flags=flags,
            battery_pct=battery_pct,
            todo_rev_lo=todo_rev_lo,
            weather_rev_lo=weather_rev_lo,
            reserved=alert_rev_lo,
            boot_nonce=boot_nonce,
            battery_mv=battery_mv,
            panel_temp_deci_c=panel_temp_deci_c,
            epd_refresh_cnt_lo=epd_refresh_cnt_lo,
            wake_cnt_lo=wake_cnt_lo,
            ui_state_flags=ui_state_flags,
            pill_rev_lo=pill_rev_lo,
        )
    return None


@dataclass(frozen=True)
class HelloAckTelemetry:
    """Decoded 36-byte piggybacked HelloAck Telemetry TLV (type = 7)."""

    version: int = TELEMETRY_TLV_VERSION
    last_wake_reason: int = 0
    battery_mv: int = 0
    panel_temp_deci_c: int = BEACON_PANEL_TEMP_UNKNOWN
    battery_pct: int = 255
    power_flags: int = 0
    wake_count: int = 0
    active_ms_total: int = 0
    ble_conn_ms_total: int = 0
    epd_energy_mj_total: int = 0
    epd_full_count: int = 0
    epd_partial_count: int = 0
    audio_pa_ms_total: int = 0
    free_heap_kb: int = 0
    ble_mtu: int = 23

    @property
    def panel_temp_c(self) -> float | None:
        if self.panel_temp_deci_c == BEACON_PANEL_TEMP_UNKNOWN:
            return None
        if -400 <= self.panel_temp_deci_c <= 850:
            return round(self.panel_temp_deci_c / 10.0, 1)
        return None

    @property
    def external_power(self) -> bool:
        return bool(self.power_flags & TELEMETRY_FLAG_EXTERNAL)

    @property
    def charging(self) -> bool:
        return bool(self.power_flags & TELEMETRY_FLAG_CHARGING)

    @property
    def charge_full(self) -> bool:
        return bool(self.power_flags & TELEMETRY_FLAG_CHARGE_FULL)

    @property
    def audio_muted(self) -> bool:
        return bool(self.power_flags & TELEMETRY_FLAG_AUDIO_MUTED)

    @property
    def quiet_hours_active(self) -> bool:
        return bool(self.power_flags & TELEMETRY_FLAG_QUIET_HOURS)

    @property
    def epd_total_refreshes(self) -> int:
        return self.epd_full_count + self.epd_partial_count


def encode_hello_ack_telemetry(t: HelloAckTelemetry) -> bytes:
    return _HELLO_ACK_TELEMETRY_STRUCT.pack(
        t.version,
        t.last_wake_reason,
        t.battery_mv,
        t.panel_temp_deci_c,
        t.battery_pct if t.battery_pct <= 100 else 255,
        t.power_flags,
        t.wake_count,
        t.active_ms_total,
        t.ble_conn_ms_total,
        t.epd_energy_mj_total,
        t.epd_full_count,
        t.epd_partial_count,
        t.audio_pa_ms_total,
        t.free_heap_kb,
        t.ble_mtu,
    )


def decode_hello_ack_telemetry(data: bytes) -> HelloAckTelemetry:
    if len(data) != HELLO_ACK_TELEMETRY_VALUE_SIZE:
        raise ProtocolError(f"invalid HelloAckTelemetry length: {len(data)}")
    vals = _HELLO_ACK_TELEMETRY_STRUCT.unpack_from(data, 0)
    if vals[0] != TELEMETRY_TLV_VERSION:
        raise ProtocolError(f"unsupported HelloAckTelemetry version: {vals[0]}")
    return HelloAckTelemetry(*vals)


def parse_hub_psk(raw: str | bytes | bytearray | None) -> bytes | None:
    """Validate and decode an optional 32-byte (64-hex-char) Hub PSK without leaking it."""
    if raw is None:
        return None
    if isinstance(raw, (bytes, bytearray)):
        if len(raw) == 0:
            return None
        if len(raw) != HUB_PSK_SIZE:
            raise ValueError(f"hub_psk must be {HUB_PSK_SIZE} bytes")
        return bytes(raw)
    if isinstance(raw, str):
        cleaned = raw.strip()
        if not cleaned:
            return None
        if len(cleaned) != HUB_PSK_SIZE * 2:
            raise ValueError(
                f"hub_psk must be {HUB_PSK_SIZE * 2} hexadecimal characters"
            )
        try:
            decoded = bytes.fromhex(cleaned)
        except ValueError:
            raise ValueError(
                f"hub_psk must be {HUB_PSK_SIZE * 2} hexadecimal characters"
            ) from None
        if len(decoded) != HUB_PSK_SIZE:
            raise ValueError(f"hub_psk must be {HUB_PSK_SIZE} bytes")
        return decoded
    raise ValueError("hub_psk must be a 64-character hexadecimal string or 32 bytes")


def compute_hub_hmac(
    hub_psk: bytes,
    note4_mac: str,
    boot_nonce: int,
    companion_id: bytes,
    unix_milliseconds: int,
) -> bytes:
    """Compute the 36-byte N4-HAB v1 Hello Hub HMAC TLV value.

    Returns ``struct.pack("<I", boot_nonce) + HMAC-SHA256(hub_psk, M)``, where
    ``M`` (40 bytes exact) is:
      - M[0..5]   = b"N4HAB1"
      - M[6..11]  = canonical big-endian 6-byte Note4 BLE MAC
      - M[12..15] = boot_nonce (uint32 LE)
      - M[16..31] = companion_id (16 bytes)
      - M[32..39] = unix_milliseconds (int64 LE)
    """
    if len(hub_psk) != HUB_PSK_SIZE:
        raise ProtocolError(f"hub_psk must be {HUB_PSK_SIZE} bytes")
    mac_hex = note4_mac.strip().replace(":", "").replace("-", "")
    try:
        mac_bytes = bytes.fromhex(mac_hex)
    except ValueError as exc:
        raise ProtocolError(f"invalid note4_mac: {note4_mac}") from exc
    if len(mac_bytes) != 6:
        raise ProtocolError(f"note4_mac must decode to 6 bytes: {note4_mac}")
    if not (0 <= boot_nonce <= 0xFFFFFFFF):
        raise ProtocolError(f"invalid boot_nonce: {boot_nonce}")
    if len(companion_id) != 16:
        raise ProtocolError(f"companion_id must be 16 bytes, got {len(companion_id)}")
    if not (-(1 << 63) <= unix_milliseconds <= (1 << 63) - 1):
        raise ProtocolError(f"unix_milliseconds out of int64 range: {unix_milliseconds}")

    nonce_le = struct.pack("<I", boot_nonce)
    message = (
        N4HAB_HMAC_DOMAIN
        + mac_bytes
        + nonce_le
        + bytes(companion_id)
        + struct.pack("<q", unix_milliseconds)
    )
    assert len(message) == 40
    tag = hmac.new(hub_psk, message, hashlib.sha256).digest()
    return nonce_le + tag


@dataclass(frozen=True)
class SyncCursor:
    key: int
    outbound_acknowledged: int = 0
    inbound_applied: int = 0
    pending_revision: int = 0


def encode_sync_cursors(cursors: list[SyncCursor]) -> bytes:
    if len(cursors) > DURABLE_KEY_CAPACITY:
        raise ProtocolError(f"too many sync cursors: {len(cursors)}")
    seen_keys: set[int] = set()
    out = bytearray(struct.pack("<BBBB", 1, len(cursors), 0, 0))
    for c in cursors:
        if c.key == 0 or c.key > 0xFFFF or c.key in seen_keys:
            raise ProtocolError(f"invalid or duplicate cursor key: {c.key}")
        if c.pending_revision != 0 and c.pending_revision <= c.outbound_acknowledged:
            raise ProtocolError(
                f"pending_revision ({c.pending_revision}) must exceed outbound_acknowledged ({c.outbound_acknowledged})"
            )
        seen_keys.add(c.key)
        out.extend(
            struct.pack(
                "<HIII",
                c.key,
                c.outbound_acknowledged,
                c.inbound_applied,
                c.pending_revision,
            )
        )
    return bytes(out)


def decode_sync_cursors(value: bytes) -> list[SyncCursor]:
    if len(value) < 4:
        raise ProtocolError("truncated sync cursors")
    version, count, r0, r1 = struct.unpack_from("<BBBB", value, 0)
    if (
        version != 1
        or count > DURABLE_KEY_CAPACITY
        or r0 != 0
        or r1 != 0
        or len(value) != 4 + 14 * count
    ):
        raise ProtocolError("malformed sync cursors")
    cursors: list[SyncCursor] = []
    seen_keys: set[int] = set()
    for i in range(count):
        key, out_ack, in_app, pending = struct.unpack_from("<HIII", value, 4 + 14 * i)
        if key == 0 or key in seen_keys:
            raise ProtocolError(f"invalid or duplicate cursor key: {key}")
        if pending != 0 and pending <= out_ack:
            raise ProtocolError("invalid cursor pending_revision")
        seen_keys.add(key)
        cursors.append(
            SyncCursor(
                key=key,
                outbound_acknowledged=out_ack,
                inbound_applied=in_app,
                pending_revision=pending,
            )
        )
    return cursors


@dataclass(frozen=True)
class HelloAck:
    status: int
    peer_authorized: bool
    error_reason: int
    cursors: list[SyncCursor] = field(default_factory=list)
    telemetry: HelloAckTelemetry | None = None


def build_hello_frame(
    request_id: int,
    companion_id: bytes,
    cursors: list[SyncCursor],
    clock_sample: ClockSample | None = None,
    enrollment_proof: tuple[int, bytes] | None = None,
    hub_hmac: bytes | None = None,
) -> bytes:
    """Build a Control::Hello frame (sequence=1, flags=0)."""
    if request_id == 0:
        raise ProtocolError("Hello request_id must be non-zero")
    parts: list[bytes] = []
    if enrollment_proof is not None:
        generation, token = enrollment_proof
        parts.append(
            encode_tlv(
                HELLO_ENROLLMENT_PROOF_TYPE,
                encode_enrollment_proof(generation, token, companion_id),
                required=True,
            )
        )
    else:
        parts.append(
            encode_tlv(
                HELLO_COMPANION_IDENTITY_TYPE,
                encode_companion_identity(companion_id),
                required=True,
            )
        )
    parts.append(
        encode_tlv(
            HELLO_SYNC_CURSORS_TYPE,
            encode_sync_cursors(cursors),
            required=True,
        )
    )
    if clock_sample is not None:
        parts.append(
            encode_tlv(
                HELLO_CLOCK_SAMPLE_TYPE,
                encode_clock_sample(clock_sample),
                required=False,
            )
        )
    if hub_hmac is not None:
        if len(hub_hmac) != HELLO_HUB_HMAC_VALUE_SIZE:
            raise ProtocolError(
                f"hub_hmac must be {HELLO_HUB_HMAC_VALUE_SIZE} bytes, got {len(hub_hmac)}"
            )
        parts.append(
            encode_tlv(
                HELLO_HUB_HMAC_TYPE,
                hub_hmac,
                required=True,
            )
        )
    header = FrameHeader(
        message_class=MessageClass.CONTROL,
        flags=int(FrameFlag.NONE),
        message_type=int(ControlMessage.HELLO),
        request_id=request_id,
        sequence=1,
    )
    return encode_frame(header, b"".join(parts))


def parse_hello_ack(frame: Frame, expected_request_id: int) -> HelloAck:
    """Validate and parse a Control::HelloAck frame."""
    h = frame.header
    if (
        h.message_class != MessageClass.CONTROL
        or h.message_type != int(ControlMessage.HELLO_ACK)
        or h.flags != int(FrameFlag.RESPONSE)
        or h.request_id != expected_request_id
        or h.sequence != 1
    ):
        raise ProtocolError("frame is not a matching HelloAck")

    status_bytes: bytes | None = None
    cursors: list[SyncCursor] = []
    telemetry: HelloAckTelemetry | None = None
    for tlv in decode_tlvs(frame.payload):
        if tlv.field_type == HELLO_ACK_STATUS_TYPE:
            status_bytes = tlv.value
        elif tlv.field_type == HELLO_SYNC_CURSORS_TYPE:
            cursors = decode_sync_cursors(tlv.value)
        elif tlv.field_type == HELLO_ACK_TELEMETRY_TYPE:
            try:
                telemetry = decode_hello_ack_telemetry(tlv.value)
            except ProtocolError:
                telemetry = None
        elif tlv.required:
            raise ProtocolError(f"unknown required HelloAck TLV: {tlv.field_type}")

    if status_bytes is None or len(status_bytes) != HELLO_ACK_STATUS_VALUE_SIZE:
        raise ProtocolError("missing or malformed HelloAck status TLV")
    status, flags, error_reason = struct.unpack("<BBH", status_bytes)
    if (
        status > HELLO_ACK_STATUS_REJECTED
        or (flags & ~HELLO_ACK_PEER_AUTHORIZED_FLAG) != 0
        or (status == HELLO_ACK_STATUS_REJECTED and flags != 0)
        or (status == HELLO_ACK_STATUS_OK and error_reason != 0)
    ):
        raise ProtocolError("invalid HelloAck status value")
    return HelloAck(
        status=status,
        peer_authorized=bool(flags & HELLO_ACK_PEER_AUTHORIZED_FLAG),
        error_reason=error_reason,
        cursors=cursors,
        telemetry=telemetry,
    )


# ---------------------------------------------------------------------------
# DurableStatePut & DurableAck
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class DurableAck:
    key: int
    revision: int
    result: SyncReply
    sequence: int


def build_durable_state_put_frame(
    key: int, revision: int, value: bytes, sequence: int
) -> bytes:
    """Build a DurableState put frame matching note4_sync_session.cc."""
    if key == 0 or key > 0xFFFF:
        raise ProtocolError(f"invalid durable key: {key}")
    if revision == 0 or revision > 0xFFFFFFFF:
        raise ProtocolError(f"invalid durable revision: {revision}")
    if len(value) > DURABLE_VALUE_CAPACITY:
        raise ProtocolError(
            f"durable value too large: {len(value)} > {DURABLE_VALUE_CAPACITY}"
        )
    if sequence == 0 or sequence > 0xFFFFFFFF:
        raise ProtocolError(f"invalid sequence: {sequence}")

    payload = (
        encode_tlv(SYNC_TLV_KEY, struct.pack("<H", key), required=True)
        + encode_tlv(SYNC_TLV_REVISION, struct.pack("<I", revision), required=True)
        + encode_tlv(SYNC_TLV_VALUE, value, required=True)
    )
    header = FrameHeader(
        message_class=MessageClass.DURABLE_STATE,
        flags=int(FrameFlag.ACK_REQUESTED | FrameFlag.RETRIABLE),
        message_type=DURABLE_STATE_MESSAGE_TYPE,
        request_id=sequence,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def parse_durable_ack(frame: Frame) -> DurableAck:
    """Validate and parse a Control::DurableAck frame."""
    h = frame.header
    if (
        h.message_class != MessageClass.CONTROL
        or h.message_type != DURABLE_ACK_MESSAGE_TYPE
        or h.flags != int(FrameFlag.RESPONSE)
        or h.sequence == 0
        or h.request_id != h.sequence
    ):
        raise ProtocolError("frame is not a valid DurableAck")

    key: int | None = None
    revision: int | None = None
    result: SyncReply | None = None
    for tlv in decode_tlvs(frame.payload):
        if tlv.field_type == SYNC_TLV_KEY and len(tlv.value) == 2 and key is None:
            (key,) = struct.unpack("<H", tlv.value)
        elif (
            tlv.field_type == SYNC_TLV_REVISION
            and len(tlv.value) == 4
            and revision is None
        ):
            (revision,) = struct.unpack("<I", tlv.value)
        elif (
            tlv.field_type == SYNC_TLV_RESULT
            and len(tlv.value) == 1
            and result is None
        ):
            code = tlv.value[0]
            if code > int(SyncReply.CAPACITY):
                raise ProtocolError(f"invalid SyncReply code: {code}")
            result = SyncReply(code)
        elif tlv.required or (SYNC_TLV_KEY <= tlv.field_type <= SYNC_TLV_RESULT):
            raise ProtocolError(f"unexpected DurableAck TLV: {tlv.field_type}")

    if key is None or key == 0 or revision is None or revision == 0 or result is None:
        raise ProtocolError("incomplete DurableAck payload")
    return DurableAck(key=key, revision=revision, result=result, sequence=h.sequence)


# ---------------------------------------------------------------------------
# UTF-8 sanitization & safe codepoint-boundary truncation
# ---------------------------------------------------------------------------
def sanitize_utf8_text(text: str, max_bytes: int) -> bytes:
    """Strip control chars, collapse whitespace, and truncate cleanly on UTF-8 boundary."""
    if max_bytes <= 0:
        return b""
    cleaned_chars: list[str] = []
    for ch in text:
        code = ord(ch)
        if ch in ("\r", "\n", "\t"):
            cleaned_chars.append(" ")
            continue
        if code < 0x20 or code == 0x7F:
            continue
        cat = unicodedata.category(ch)
        if cat.startswith("C"):  # Cc, Cf, Cs, Co, Cn
            continue
        cleaned_chars.append(ch)
    cleaned = " ".join("".join(cleaned_chars).split())
    if not cleaned:
        return b""

    out = bytearray()
    for ch in cleaned:
        encoded = ch.encode("utf-8")
        if len(out) + len(encoded) > max_bytes:
            break
        out.extend(encoded)
    return bytes(out)


def _validate_utf8_no_controls(raw: bytes) -> str:
    for b in raw:
        if b < 0x20 or b == 0x7F:
            raise ProtocolError(f"control byte 0x{b:02x} not allowed in text")
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise ProtocolError(f"invalid UTF-8 text: {exc}") from exc


def sanitize_utf8_multiline(text: str, max_bytes: int) -> bytes:
    """Strip control chars except '\\n', normalize line endings, and truncate safely on UTF-8 boundary."""
    if max_bytes <= 0:
        return b""
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    cleaned_lines: list[str] = []
    for raw_line in normalized.split("\n"):
        line_chars: list[str] = []
        for ch in raw_line:
            code = ord(ch)
            if ch == "\t":
                line_chars.append(" ")
                continue
            if code < 0x20 or code == 0x7F:
                continue
            if unicodedata.category(ch).startswith("C"):  # Cc, Cf, Cs, Co, Cn
                continue
            line_chars.append(ch)
        line_clean = " ".join("".join(line_chars).split())
        if line_clean:
            cleaned_lines.append(line_clean)
    cleaned = "\n".join(cleaned_lines)
    if not cleaned:
        return b""

    out = bytearray()
    for ch in cleaned:
        encoded = ch.encode("utf-8")
        if len(out) + len(encoded) > max_bytes:
            break
        out.extend(encoded)
    return bytes(out).rstrip(b"\n")


def _validate_utf8_multiline(raw: bytes) -> str:
    for b in raw:
        if (b < 0x20 and b != 0x0A) or b == 0x7F:
            raise ProtocolError(f"control byte 0x{b:02x} not allowed in multiline text")
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise ProtocolError(f"invalid UTF-8 multiline text: {exc}") from exc


# ---------------------------------------------------------------------------
# TodoSnapshot (durable key 0x0103)
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class TodoItem:
    text: str
    completed: bool = False
    priority: int = 0  # 0..3


@dataclass(frozen=True)
class TodoSnapshot:
    items: list[TodoItem]
    updated_at: int
    expires_at: int = 0
    has_more_items: bool = False


_TODO_HEADER_STRUCT = struct.Struct("<BBIIB")  # 11 bytes


def encode_todo_snapshot(snapshot: TodoSnapshot) -> bytes:
    """Encode TodoSnapshot (0x0103) into <= 256 bytes."""
    if not (0 <= snapshot.updated_at <= 0xFFFFFFFF):
        raise ProtocolError(f"invalid updated_at: {snapshot.updated_at}")
    if not (0 <= snapshot.expires_at <= 0xFFFFFFFF):
        raise ProtocolError(f"invalid expires_at: {snapshot.expires_at}")

    encoded_items: list[bytes] = []
    total_size = _TODO_HEADER_STRUCT.size
    has_more = bool(snapshot.has_more_items)

    for item in snapshot.items:
        text_bytes = sanitize_utf8_text(item.text, TODO_MAX_TEXT_BYTES)
        if not text_bytes:
            continue
        if len(encoded_items) >= TODO_MAX_ITEMS:
            has_more = True
            break
        entry_size = 2 + len(text_bytes)
        if total_size + entry_size > DURABLE_VALUE_CAPACITY:
            has_more = True
            break
        priority = max(0, min(3, int(item.priority)))
        item_flags = (TODO_ITEM_FLAG_COMPLETED if item.completed else 0) | (
            (priority & TODO_ITEM_PRIORITY_MASK) << TODO_ITEM_PRIORITY_SHIFT
        )
        encoded_items.append(bytes([item_flags, len(text_bytes)]) + text_bytes)
        total_size += entry_size

    flags = TODO_FLAG_HAS_MORE if has_more else 0
    header = _TODO_HEADER_STRUCT.pack(
        TODO_VERSION,
        flags,
        snapshot.updated_at,
        snapshot.expires_at,
        len(encoded_items),
    )
    result = header + b"".join(encoded_items)
    assert len(result) <= DURABLE_VALUE_CAPACITY
    return result


def decode_todo_snapshot(data: bytes) -> TodoSnapshot:
    """Decode and validate TodoSnapshot (0x0103) bytes."""
    if len(data) < _TODO_HEADER_STRUCT.size or len(data) > DURABLE_VALUE_CAPACITY:
        raise ProtocolError(f"invalid TodoSnapshot length: {len(data)}")
    version, flags, updated_at, expires_at, item_count = (
        _TODO_HEADER_STRUCT.unpack_from(data, 0)
    )
    if version != TODO_VERSION:
        raise ProtocolError(f"unsupported TodoSnapshot version: {version}")
    if flags & ~TODO_FLAG_HAS_MORE:
        raise ProtocolError(f"unknown TodoSnapshot flags: 0x{flags:02x}")
    if item_count > TODO_MAX_ITEMS:
        raise ProtocolError(f"too many todo items: {item_count}")

    items: list[TodoItem] = []
    offset = _TODO_HEADER_STRUCT.size
    for _ in range(item_count):
        if offset + 2 > len(data):
            raise ProtocolError("truncated todo item header")
        item_flags = data[offset]
        text_len = data[offset + 1]
        offset += 2
        if text_len < 1 or text_len > TODO_MAX_TEXT_BYTES:
            raise ProtocolError(f"invalid todo item text_len: {text_len}")
        if offset + text_len > len(data):
            raise ProtocolError("truncated todo item text")
        if item_flags & ~0x07:
            raise ProtocolError(f"unknown todo item flags: 0x{item_flags:02x}")
        text = _validate_utf8_no_controls(data[offset : offset + text_len])
        offset += text_len
        items.append(
            TodoItem(
                text=text,
                completed=bool(item_flags & TODO_ITEM_FLAG_COMPLETED),
                priority=(item_flags >> TODO_ITEM_PRIORITY_SHIFT)
                & TODO_ITEM_PRIORITY_MASK,
            )
        )
    if offset != len(data):
        raise ProtocolError("trailing bytes in TodoSnapshot")

    return TodoSnapshot(
        items=items,
        updated_at=updated_at,
        expires_at=expires_at,
        has_more_items=bool(flags & TODO_FLAG_HAS_MORE),
    )


# ---------------------------------------------------------------------------
# WeatherSnapshot (durable key 0x0102)
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class WeatherSnapshot:
    place: str
    deci_celsius: int
    code: int
    observed_at: int
    expires_at: int


_WEATHER_HEADER_STRUCT = struct.Struct("<BBhIIB")  # 13 bytes

HA_CONDITION_TO_WMO: dict[str, int] = {
    "clear-night": 0,
    "sunny": 0,
    "partlycloudy": 2,
    "cloudy": 3,
    "fog": 45,
    "rainy": 61,
    "pouring": 65,
    "snowy": 73,
    "snowy-rainy": 66,
    "hail": 96,
    "lightning": 95,
    "lightning-rainy": 95,
    "windy": 2,
    "windy-variant": 3,
    "exceptional": 3,
}


def ha_condition_to_wmo(condition: str) -> int:
    """Map a Home Assistant weather entity state to a valid Note4 WMO code."""
    return HA_CONDITION_TO_WMO.get(condition.strip().lower(), 3)


def encode_weather_snapshot(snapshot: WeatherSnapshot) -> bytes:
    """Encode WeatherSnapshot (0x0102) matching note4_weather_sync.h."""
    if snapshot.code not in VALID_WMO_CODES:
        raise ProtocolError(f"invalid WMO weather code: {snapshot.code}")
    if not (WEATHER_MIN_DECI_CELSIUS <= snapshot.deci_celsius <= WEATHER_MAX_DECI_CELSIUS):
        raise ProtocolError(f"deci_celsius out of range: {snapshot.deci_celsius}")
    if snapshot.observed_at < WEATHER_MIN_OBSERVED_AT:
        raise ProtocolError(f"observed_at too early: {snapshot.observed_at}")
    if (
        snapshot.expires_at <= snapshot.observed_at
        or snapshot.expires_at > WEATHER_MAX_EXPIRES_AT
        or snapshot.expires_at - snapshot.observed_at > WEATHER_MAX_TTL_SECONDS
    ):
        raise ProtocolError(
            f"invalid weather expiry window: observed={snapshot.observed_at}, expires={snapshot.expires_at}"
        )
    place_bytes = sanitize_utf8_text(snapshot.place, WEATHER_MAX_PLACE_BYTES)
    if not place_bytes:
        raise ProtocolError("weather place label must not be empty")
    return (
        _WEATHER_HEADER_STRUCT.pack(
            WEATHER_VERSION,
            snapshot.code,
            snapshot.deci_celsius,
            snapshot.observed_at,
            snapshot.expires_at,
            len(place_bytes),
        )
        + place_bytes
    )


def decode_weather_snapshot(data: bytes) -> WeatherSnapshot:
    """Decode and validate WeatherSnapshot (0x0102) matching note4_weather_sync.h."""
    if len(data) < 14 or len(data) > 61:
        raise ProtocolError(f"invalid WeatherSnapshot length: {len(data)}")
    version, code, deci_c, observed_at, expires_at, place_len = (
        _WEATHER_HEADER_STRUCT.unpack_from(data, 0)
    )
    if version != WEATHER_VERSION or place_len != len(data) - 13 or place_len == 0:
        raise ProtocolError("malformed WeatherSnapshot header")
    if code not in VALID_WMO_CODES:
        raise ProtocolError(f"invalid WMO weather code: {code}")
    if not (WEATHER_MIN_DECI_CELSIUS <= deci_c <= WEATHER_MAX_DECI_CELSIUS):
        raise ProtocolError(f"deci_celsius out of range: {deci_c}")
    if (
        observed_at < WEATHER_MIN_OBSERVED_AT
        or expires_at <= observed_at
        or expires_at > WEATHER_MAX_EXPIRES_AT
        or expires_at - observed_at > WEATHER_MAX_TTL_SECONDS
    ):
        raise ProtocolError("invalid WeatherSnapshot timestamps")
    place = _validate_utf8_no_controls(data[13:])
    return WeatherSnapshot(
        place=place,
        deci_celsius=deci_c,
        code=code,
        observed_at=observed_at,
        expires_at=expires_at,
    )


# ---------------------------------------------------------------------------
# AlertSnapshot (durable key 0x0104)
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class AlertSnapshot:
    severity: int = ALERT_SEVERITY_NONE  # 0=none, 1=info, 2=advisory, 3=storm
    wmo_code: int = 0
    auto_focus: bool = False
    issued_at: int = 0
    expires_at: int = 0  # 0 = no expiry
    title: str = ""
    body: str = ""

    def is_active(self, now: int) -> bool:
        if self.severity <= ALERT_SEVERITY_NONE:
            return False
        if self.issued_at != 0 and now < self.issued_at - 300:
            return False
        if self.expires_at != 0 and now >= self.expires_at:
            return False
        return True

    def should_auto_focus(self, now: int) -> bool:
        return self.auto_focus and self.is_active(now)


_ALERT_HEADER_STRUCT = struct.Struct("<BBBBIIBB")  # 14 bytes


def encode_alert_snapshot(snapshot: AlertSnapshot) -> bytes:
    """Encode AlertSnapshot (0x0104) matching note4_alert_sync.h byte-for-byte."""
    if isinstance(snapshot.severity, bool) or not (
        ALERT_SEVERITY_NONE <= snapshot.severity <= ALERT_MAX_SEVERITY
    ):
        raise ProtocolError(f"invalid alert severity: {snapshot.severity}")
    if isinstance(snapshot.wmo_code, bool) or snapshot.wmo_code not in VALID_WMO_CODES:
        raise ProtocolError(f"invalid alert WMO code: {snapshot.wmo_code}")
    if isinstance(snapshot.issued_at, bool) or not (0 <= snapshot.issued_at <= 0xFFFFFFFF):
        raise ProtocolError(f"invalid alert issued_at: {snapshot.issued_at}")
    if isinstance(snapshot.expires_at, bool) or not (0 <= snapshot.expires_at <= 0xFFFFFFFF):
        raise ProtocolError(f"invalid alert expires_at: {snapshot.expires_at}")
    if snapshot.expires_at != 0 and snapshot.expires_at <= snapshot.issued_at:
        raise ProtocolError(
            f"alert expires_at ({snapshot.expires_at}) must exceed issued_at ({snapshot.issued_at})"
        )

    title_bytes = sanitize_utf8_text(snapshot.title, ALERT_MAX_TITLE_BYTES)
    body_bytes = sanitize_utf8_multiline(snapshot.body, ALERT_MAX_BODY_BYTES)
    flags = ALERT_FLAG_AUTO_FOCUS if snapshot.auto_focus else 0
    header = _ALERT_HEADER_STRUCT.pack(
        ALERT_VERSION,
        snapshot.severity,
        snapshot.wmo_code,
        flags,
        snapshot.issued_at,
        snapshot.expires_at,
        len(title_bytes),
        len(body_bytes),
    )
    result = header + title_bytes + body_bytes
    assert len(result) <= ALERT_MAX_PAYLOAD_BYTES
    return result


def decode_alert_snapshot(data: bytes) -> AlertSnapshot:
    """Decode and validate AlertSnapshot (0x0104) matching note4_alert_sync.h byte-for-byte."""
    if len(data) < ALERT_HEADER_BYTES or len(data) > ALERT_MAX_PAYLOAD_BYTES:
        raise ProtocolError(f"invalid AlertSnapshot length: {len(data)}")
    (
        version,
        severity,
        wmo_code,
        flags,
        issued_at,
        expires_at,
        title_len,
        body_len,
    ) = _ALERT_HEADER_STRUCT.unpack_from(data, 0)

    if version != ALERT_VERSION:
        raise ProtocolError(f"unsupported AlertSnapshot version: {version}")
    if severity > ALERT_MAX_SEVERITY:
        raise ProtocolError(f"invalid AlertSnapshot severity: {severity}")
    if wmo_code not in VALID_WMO_CODES:
        raise ProtocolError(f"invalid AlertSnapshot WMO code: {wmo_code}")
    if flags & ~ALERT_FLAG_AUTO_FOCUS:
        raise ProtocolError(f"unknown AlertSnapshot flags: 0x{flags:02x}")
    if expires_at != 0 and expires_at <= issued_at:
        raise ProtocolError(
            f"invalid AlertSnapshot timestamps: issued={issued_at}, expires={expires_at}"
        )
    if title_len > ALERT_MAX_TITLE_BYTES:
        raise ProtocolError(f"invalid AlertSnapshot title_len: {title_len}")
    if body_len > ALERT_MAX_BODY_BYTES:
        raise ProtocolError(f"invalid AlertSnapshot body_len: {body_len}")
    if len(data) != ALERT_HEADER_BYTES + title_len + body_len:
        raise ProtocolError(
            f"AlertSnapshot length mismatch: expected {ALERT_HEADER_BYTES + title_len + body_len}, got {len(data)}"
        )

    title_end = ALERT_HEADER_BYTES + title_len
    title = _validate_utf8_no_controls(data[ALERT_HEADER_BYTES:title_end])
    body = _validate_utf8_multiline(data[title_end:])
    return AlertSnapshot(
        severity=severity,
        wmo_code=wmo_code,
        auto_focus=bool(flags & ALERT_FLAG_AUTO_FOCUS),
        issued_at=issued_at,
        expires_at=expires_at,
        title=title,
        body=body,
    )


# ---------------------------------------------------------------------------
# StatusPillSnapshot (durable key 0x0105, matching note4_status_pill_sync.h)
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class StatusPillSnapshot:
    text: str = ""
    inverted: bool = True
    has_timer: bool = False
    chime_on_expire: bool = True
    icon_id: int = 0
    updated_at: int = 0
    expires_at: int = 0
    timer_end_unix: int = 0
    timer_total_seconds: int = 0


_STATUS_PILL_HEADER_STRUCT = struct.Struct("<BBBBIIII")  # 20 bytes


def encode_status_pill_snapshot(snapshot: StatusPillSnapshot) -> bytes:
    """Encode StatusPillSnapshot (0x0105) matching note4_status_pill_sync.h byte-for-byte."""
    if not (0 <= snapshot.icon_id <= STATUS_PILL_MAX_ICON_ID):
        raise ProtocolError(f"invalid status pill icon_id: {snapshot.icon_id}")
    if snapshot.expires_at != 0 and snapshot.updated_at != 0 and snapshot.expires_at <= snapshot.updated_at:
        raise ProtocolError("status pill expires_at must exceed updated_at")
    if snapshot.has_timer and snapshot.timer_end_unix == 0:
        raise ProtocolError("timer_end_unix must be non-zero when has_timer=True")
    text_bytes = sanitize_utf8_text(snapshot.text, STATUS_PILL_MAX_TEXT_BYTES)
    flags = 0
    if snapshot.inverted:
        flags |= STATUS_PILL_FLAG_INVERTED
    if snapshot.has_timer:
        flags |= STATUS_PILL_FLAG_HAS_TIMER
    if snapshot.chime_on_expire:
        flags |= STATUS_PILL_FLAG_CHIME_ON_EXPIRE
    header = _STATUS_PILL_HEADER_STRUCT.pack(
        STATUS_PILL_VERSION,
        flags,
        snapshot.icon_id,
        len(text_bytes),
        snapshot.updated_at,
        snapshot.expires_at,
        snapshot.timer_end_unix,
        snapshot.timer_total_seconds,
    )
    return header + text_bytes


def decode_status_pill_snapshot(data: bytes) -> StatusPillSnapshot:
    """Decode StatusPillSnapshot (0x0105) matching note4_status_pill_sync.h byte-for-byte."""
    if len(data) < STATUS_PILL_HEADER_BYTES or len(data) > STATUS_PILL_MAX_PAYLOAD_BYTES:
        raise ProtocolError(f"invalid StatusPillSnapshot length: {len(data)}")
    (
        version,
        flags,
        icon_id,
        text_len,
        updated_at,
        expires_at,
        timer_end_unix,
        timer_total_seconds,
    ) = _STATUS_PILL_HEADER_STRUCT.unpack_from(data, 0)
    if version != STATUS_PILL_VERSION:
        raise ProtocolError(f"unsupported StatusPillSnapshot version: {version}")
    if flags & ~STATUS_PILL_ALLOWED_FLAGS:
        raise ProtocolError(f"unknown StatusPillSnapshot flags: 0x{flags:02x}")
    if icon_id > STATUS_PILL_MAX_ICON_ID:
        raise ProtocolError(f"invalid StatusPillSnapshot icon_id: {icon_id}")
    if text_len > STATUS_PILL_MAX_TEXT_BYTES or len(data) != STATUS_PILL_HEADER_BYTES + text_len:
        raise ProtocolError("StatusPillSnapshot text_len mismatch")
    if expires_at != 0 and updated_at != 0 and expires_at <= updated_at:
        raise ProtocolError("invalid StatusPillSnapshot timestamps")
    has_timer = bool(flags & STATUS_PILL_FLAG_HAS_TIMER)
    if has_timer and timer_end_unix == 0:
        raise ProtocolError("StatusPillSnapshot missing timer_end_unix")
    text = _validate_utf8_no_controls(data[STATUS_PILL_HEADER_BYTES:])
    return StatusPillSnapshot(
        text=text,
        inverted=bool(flags & STATUS_PILL_FLAG_INVERTED),
        has_timer=has_timer,
        chime_on_expire=bool(flags & STATUS_PILL_FLAG_CHIME_ON_EXPIRE),
        icon_id=icon_id,
        updated_at=updated_at,
        expires_at=expires_at,
        timer_end_unix=timer_end_unix,
        timer_total_seconds=timer_total_seconds,
    )


# ---------------------------------------------------------------------------
# Ambient Audio Commands (MessageClass.COMMAND) & BLE ADPCM Stream (STREAM)
# ---------------------------------------------------------------------------
def build_play_chime_frame(
    *,
    chime_id: int,
    volume: int = 70,
    ignore_quiet_hours: bool = False,
    request_id: int = 1,
    sequence: int = 2,
) -> bytes:
    payload = struct.pack(
        "<BBBB",
        1,
        max(1, min(5, int(chime_id))),
        max(0, min(100, int(volume))),
        1 if ignore_quiet_hours else 0,
    )
    header = FrameHeader(
        message_class=MessageClass.COMMAND,
        flags=int(FrameFlag.ACK_REQUESTED),
        message_type=COMMAND_PLAY_CHIME_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def build_audio_mute_frame(
    *,
    muted: bool,
    request_id: int = 1,
    sequence: int = 2,
) -> bytes:
    payload = struct.pack("<BB", 1, 1 if muted else 0)
    header = FrameHeader(
        message_class=MessageClass.COMMAND,
        flags=int(FrameFlag.ACK_REQUESTED),
        message_type=COMMAND_AUDIO_MUTE_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def parse_command_status_reply(
    frame: Frame, expected_message_type: int, expected_sequence: int
) -> int:
    h = frame.header
    if (
        h.message_class != MessageClass.COMMAND
        or h.message_type != expected_message_type
        or h.flags != int(FrameFlag.RESPONSE)
        or h.sequence != expected_sequence
        or len(frame.payload) < 1
    ):
        raise ProtocolError("unexpected command reply frame")
    return frame.payload[0]


def build_audio_stream_begin_frame(
    *,
    stream_id: int,
    total_bytes: int,
    crc32: int,
    volume: int = 75,
    ignore_quiet_hours: bool = False,
    request_id: int = 1,
    sequence: int = 2,
) -> bytes:
    payload = struct.pack(
        "<BBBBHII",
        1,
        AUDIO_STREAM_CODEC_IMA_ADPCM_8K,
        max(0, min(100, int(volume))),
        1 if ignore_quiet_hours else 0,
        stream_id & 0xFFFF,
        total_bytes,
        crc32 & 0xFFFFFFFF,
    )
    header = FrameHeader(
        message_class=MessageClass.STREAM,
        flags=int(FrameFlag.ACK_REQUESTED),
        message_type=STREAM_AUDIO_BEGIN_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def build_audio_stream_chunk_frame(
    *,
    stream_id: int,
    offset: int,
    chunk: bytes,
    request_ack: bool = False,
    request_id: int = 1,
    sequence: int = 3,
) -> bytes:
    payload = struct.pack("<HI", stream_id & 0xFFFF, offset) + chunk
    header = FrameHeader(
        message_class=MessageClass.STREAM,
        flags=int(FrameFlag.ACK_REQUESTED) if request_ack else int(FrameFlag.NONE),
        message_type=STREAM_AUDIO_CHUNK_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def build_audio_stream_end_frame(
    *,
    stream_id: int,
    crc32: int,
    request_id: int = 1,
    sequence: int = 4,
) -> bytes:
    payload = struct.pack("<HI", stream_id & 0xFFFF, crc32 & 0xFFFFFFFF)
    header = FrameHeader(
        message_class=MessageClass.STREAM,
        flags=int(FrameFlag.ACK_REQUESTED),
        message_type=STREAM_AUDIO_END_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


@dataclass(frozen=True)
class AudioStreamAck:
    stream_id: int
    status: int
    received_bytes: int


def parse_audio_stream_ack(frame: Frame, expected_stream_id: int) -> AudioStreamAck:
    h = frame.header
    if (
        h.message_class != MessageClass.STREAM
        or h.message_type != STREAM_AUDIO_ACK_MESSAGE_TYPE
        or h.flags != int(FrameFlag.RESPONSE)
        or len(frame.payload) != 7
    ):
        raise ProtocolError("unexpected audio stream ack frame")
    stream_id, status, received = struct.unpack("<HBI", frame.payload)
    if stream_id != (expected_stream_id & 0xFFFF):
        raise ProtocolError(f"audio stream ack id mismatch: {stream_id} != {expected_stream_id}")
    return AudioStreamAck(stream_id=stream_id, status=status, received_bytes=received)


# ---------------------------------------------------------------------------
# Intel/DVI 4-bit IMA-ADPCM 8 kHz Encoder/Decoder (matching note4_ima_adpcm.h)
# ---------------------------------------------------------------------------
_IMA_INDEX_TABLE = (
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
)
_IMA_STEP_TABLE = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
)


def encode_ima_adpcm_8k(pcm_s16le: bytes, *, max_bytes: int = MAX_AUDIO_STREAM_BYTES) -> bytes:
    """Encode signed 16-bit LE mono 8 kHz PCM into Note4 IMA-ADPCM bytes."""
    n_samples = len(pcm_s16le) // 2
    if n_samples < 2:
        raise ProtocolError("PCM input too short for IMA-ADPCM")
    max_nibbles = max(0, (max_bytes - 4) * 2)
    usable = min(n_samples - 1, max_nibbles)
    if usable % 2 == 1:
        usable -= 1
    if usable <= 0:
        raise ProtocolError("max_bytes too small for IMA-ADPCM")

    samples = struct.unpack(f"<{usable + 1}h", pcm_s16le[: (usable + 1) * 2])
    predictor = samples[0]
    step_index = 0
    out = bytearray(struct.pack("<hBB", predictor, step_index, 0))

    for i in range(1, len(samples), 2):
        packed = 0
        for shift, sample in ((0, samples[i]), (4, samples[i + 1])):
            step = _IMA_STEP_TABLE[step_index]
            diff = sample - predictor
            nibble = 0
            if diff < 0:
                nibble = 8
                diff = -diff
            delta = step >> 3
            if diff >= step:
                nibble |= 4
                diff -= step
                delta += step
            step_half = step >> 1
            if diff >= step_half:
                nibble |= 2
                diff -= step_half
                delta += step_half
            step_qtr = step >> 2
            if diff >= step_qtr:
                nibble |= 1
                delta += step_qtr
            if nibble & 8:
                predictor -= delta
            else:
                predictor += delta
            if predictor > 32767:
                predictor = 32767
            elif predictor < -32768:
                predictor = -32768
            step_index += _IMA_INDEX_TABLE[nibble]
            if step_index < 0:
                step_index = 0
            elif step_index > 88:
                step_index = 88
            packed |= nibble << shift
        out.append(packed)
    return bytes(out)


def decode_ima_adpcm_8k_to_16k(adpcm: bytes) -> list[int]:
    """Reference decoder matching note4_ima_adpcm.h byte-for-byte."""
    if len(adpcm) <= 4:
        raise ProtocolError("ADPCM stream too short")
    predictor, step_index, reserved = struct.unpack_from("<hBB", adpcm, 0)
    if step_index > 88 or reserved != 0:
        raise ProtocolError("invalid ADPCM header")
    prev = predictor
    out: list[int] = []
    for byte in adpcm[4:]:
        for nibble in (byte & 0x0F, (byte >> 4) & 0x0F):
            step = _IMA_STEP_TABLE[step_index]
            diff = step >> 3
            if nibble & 1:
                diff += step >> 2
            if nibble & 2:
                diff += step >> 1
            if nibble & 4:
                diff += step
            if nibble & 8:
                predictor -= diff
            else:
                predictor += diff
            predictor = max(-32768, min(32767, predictor))
            step_index = max(0, min(88, step_index + _IMA_INDEX_TABLE[nibble]))
            out.append(int((prev + predictor) / 2))  # matches C++ signed trunc-toward-zero / 2
            out.append(predictor)
            prev = predictor
    return out


# ---------------------------------------------------------------------------
# PackBits RLE 1bpp Bitmap Card Codec & BLE Stream Framing (matching note4_bitmap_rle.h)
# ---------------------------------------------------------------------------
def encode_packbits_rle(data: bytes) -> bytes:
    """PackBits RLE encoder matching note4_bitmap_rle.h byte-for-byte."""
    out = bytearray()
    n = len(data)
    i = 0
    while i < n:
        run = 1
        while i + run < n and run < 128 and data[i + run] == data[i]:
            run += 1
        if run >= 3:
            out.append((257 - run) & 0xFF)
            out.append(data[i])
            i += run
            continue
        lit_start = i
        lit_len = 0
        while i < n and lit_len < 128:
            if i + 2 < n and data[i] == data[i + 1] == data[i + 2]:
                break
            i += 1
            lit_len += 1
        if lit_len == 0:
            lit_len = 1
            i += 1
        out.append(lit_len - 1)
        out.extend(data[lit_start : lit_start + lit_len])
    return bytes(out)


def decode_packbits_rle(data: bytes, *, max_out: int = CARD_BITMAP_BYTES) -> bytes:
    """PackBits RLE decoder matching note4_bitmap_rle.h byte-for-byte."""
    out = bytearray()
    i = 0
    n = len(data)
    while i < n:
        hdr = data[i]
        i += 1
        if hdr < 128:
            count = hdr + 1
            if i + count > n or len(out) + count > max_out:
                raise ProtocolError("PackBits literal overflow")
            out.extend(data[i : i + count])
            i += count
        elif hdr > 128:
            count = 257 - hdr
            if i >= n or len(out) + count > max_out:
                raise ProtocolError("PackBits run overflow")
            out.extend(bytes([data[i]]) * count)
            i += 1
    return bytes(out)


def build_card_stream_begin_frame(
    *,
    stream_id: int,
    revision: int,
    total_bytes: int,
    crc32: int,
    auto_focus: bool = True,
    clear: bool = False,
    width: int = CARD_BITMAP_WIDTH,
    height: int = CARD_BITMAP_HEIGHT,
    request_id: int = 1,
    sequence: int = 2,
) -> bytes:
    flags = 0
    if auto_focus:
        flags |= CARD_STREAM_FLAG_AUTO_FOCUS
    if clear:
        flags |= CARD_STREAM_FLAG_CLEAR
    payload = struct.pack(
        "<BBBBHHHIII",
        1,
        CARD_STREAM_CODEC_PACKBITS_1BPP,
        flags,
        0,
        stream_id & 0xFFFF,
        width & 0xFFFF,
        height & 0xFFFF,
        revision & 0xFFFFFFFF,
        total_bytes & 0xFFFFFFFF,
        crc32 & 0xFFFFFFFF,
    )
    header = FrameHeader(
        message_class=MessageClass.STREAM,
        flags=int(FrameFlag.ACK_REQUESTED),
        message_type=STREAM_CARD_BEGIN_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def build_card_stream_chunk_frame(
    *,
    stream_id: int,
    offset: int,
    chunk: bytes,
    request_ack: bool = False,
    request_id: int = 1,
    sequence: int = 3,
) -> bytes:
    payload = struct.pack("<HI", stream_id & 0xFFFF, offset) + chunk
    header = FrameHeader(
        message_class=MessageClass.STREAM,
        flags=int(FrameFlag.ACK_REQUESTED) if request_ack else int(FrameFlag.NONE),
        message_type=STREAM_CARD_CHUNK_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def build_card_stream_end_frame(
    *,
    stream_id: int,
    crc32: int,
    request_id: int = 1,
    sequence: int = 4,
) -> bytes:
    payload = struct.pack("<HI", stream_id & 0xFFFF, crc32 & 0xFFFFFFFF)
    header = FrameHeader(
        message_class=MessageClass.STREAM,
        flags=int(FrameFlag.ACK_REQUESTED),
        message_type=STREAM_CARD_END_MESSAGE_TYPE,
        request_id=request_id,
        sequence=sequence,
    )
    return encode_frame(header, payload)


def parse_card_stream_ack(frame: Frame, expected_stream_id: int) -> AudioStreamAck:
    h = frame.header
    if (
        h.message_class != MessageClass.STREAM
        or h.message_type != STREAM_CARD_ACK_MESSAGE_TYPE
        or h.flags != int(FrameFlag.RESPONSE)
        or len(frame.payload) != 7
    ):
        raise ProtocolError("unexpected card stream ack frame")
    stream_id, status, received = struct.unpack("<HBI", frame.payload)
    if stream_id != (expected_stream_id & 0xFFFF):
        raise ProtocolError(f"card stream ack id mismatch: {stream_id} != {expected_stream_id}")
    return AudioStreamAck(stream_id=stream_id, status=status, received_bytes=received)
