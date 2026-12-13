"""Home Assistant REST client and monotonic revision state store.

Pure Python stdlib (no external dependencies).
Fetches:
  - todo.* items via POST /api/services/todo/get_items?return_response
  - optional weather.* state via GET /api/states/{entity_id}

Persists monotonic per-key revisions and content SHA-256 hashes in a local
JSON file so unchanged To-Do lists / weather states do not cause redundant
BLE syncs or NVS flash writes on Note4.
"""

from __future__ import annotations

from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import secrets
import time
from typing import Any
import urllib.error
import urllib.parse
import urllib.request

from protocol import (
    TODO_SYNC_KEY,
    WEATHER_MAX_TTL_SECONDS,
    WEATHER_SYNC_KEY,
    SyncCursor,
    TodoItem,
    TodoSnapshot,
    WeatherSnapshot,
    encode_todo_snapshot,
    encode_weather_snapshot,
    ha_condition_to_wmo,
    sanitize_utf8_text,
)

DEFAULT_TIMEOUT_SECONDS = 10.0
DEFAULT_WEATHER_TTL_SECONDS = 3 * 3600  # 3 hours (<= 6h Note4 max)


class HomeAssistantError(RuntimeError):
    """Raised on Home Assistant HTTP or response-format errors."""


def _parse_priority(raw: Any) -> int:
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


def parse_todo_response(data: Any, entity_id: str) -> list[TodoItem]:
    """Parse HA POST /api/services/todo/get_items?return_response JSON.

    Sorts incomplete items first while preserving relative order within
    incomplete and completed groups.
    """
    if not isinstance(data, dict):
        raise HomeAssistantError("unexpected todo/get_items response: expected JSON object")

    container: Any = data.get("service_response", data)
    if not isinstance(container, dict):
        raise HomeAssistantError("unexpected service_response format")

    entity_block = container.get(entity_id)
    if entity_block is None and len(container) == 1:
        entity_block = next(iter(container.values()))
    if not isinstance(entity_block, dict):
        raise HomeAssistantError(f"entity {entity_id!r} missing from todo/get_items response")

    raw_items = entity_block.get("items", [])
    if not isinstance(raw_items, list):
        raise HomeAssistantError(f"items for {entity_id!r} is not a list")

    parsed: list[TodoItem] = []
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
        priority = _parse_priority(entry.get("priority", 0))
        parsed.append(TodoItem(text=summary, completed=completed, priority=priority))

    # Incomplete items first, preserving original HA order within each group.
    parsed.sort(key=lambda item: item.completed)
    return parsed


def todo_content_hash(items: list[TodoItem]) -> str:
    """Stable SHA-256 hash over normalized todo items (excludes timestamps)."""
    canonical = [
        {
            "text": sanitize_utf8_text(i.text, 36).decode("utf-8"),
            "completed": bool(i.completed),
            "priority": max(0, min(3, int(i.priority))),
        }
        for i in items
        if sanitize_utf8_text(i.text, 36)
    ]
    raw = json.dumps(canonical, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()


def parse_weather_state(
    data: Any,
    *,
    place_override: str | None = None,
    ttl_seconds: int = DEFAULT_WEATHER_TTL_SECONDS,
    now: int | None = None,
) -> WeatherSnapshot:
    """Parse HA GET /api/states/{weather.*} JSON into WeatherSnapshot."""
    if not isinstance(data, dict):
        raise HomeAssistantError("unexpected weather state response: expected JSON object")
    state_str = str(data.get("state", "")).strip()
    if not state_str or state_str.lower() in ("unknown", "unavailable"):
        raise HomeAssistantError(f"weather entity unavailable: {state_str!r}")

    attrs = data.get("attributes")
    if not isinstance(attrs, dict):
        raise HomeAssistantError("weather entity missing attributes")

    temp_raw = attrs.get("temperature")
    if temp_raw is None or isinstance(temp_raw, bool):
        raise HomeAssistantError("weather entity missing numeric temperature")
    try:
        temp_val = float(temp_raw)
    except (TypeError, ValueError) as exc:
        raise HomeAssistantError(f"invalid weather temperature: {temp_raw!r}") from exc

    unit = str(attrs.get("temperature_unit", "°C")).strip().upper()
    if "F" in unit:
        temp_val = (temp_val - 32.0) * 5.0 / 9.0

    deci_c = int(round(temp_val * 10.0))
    deci_c = max(-1000, min(1000, deci_c))

    place = place_override or str(attrs.get("friendly_name") or data.get("entity_id") or "Home")
    if not sanitize_utf8_text(place, 48):
        place = "Home"

    observed_at = int(now if now is not None else time.time())
    clamped_ttl = max(60, min(WEATHER_MAX_TTL_SECONDS, int(ttl_seconds)))
    return WeatherSnapshot(
        place=place,
        deci_celsius=deci_c,
        code=ha_condition_to_wmo(state_str),
        observed_at=observed_at,
        expires_at=observed_at + clamped_ttl,
    )


def weather_content_hash(snapshot: WeatherSnapshot) -> str:
    """Stable SHA-256 hash over weather content (place, temp, WMO code)."""
    canonical = {
        "place": sanitize_utf8_text(snapshot.place, 48).decode("utf-8"),
        "deci_celsius": snapshot.deci_celsius,
        "code": snapshot.code,
    }
    raw = json.dumps(canonical, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()


class HomeAssistantClient:
    """Minimal stdlib HTTP client for Home Assistant REST API."""

    def __init__(
        self,
        base_url: str,
        token: str,
        timeout: float = DEFAULT_TIMEOUT_SECONDS,
    ) -> None:
        if not base_url:
            raise ValueError("HA_URL must not be empty")
        if not token:
            raise ValueError("HA_TOKEN must not be empty")
        self.base_url = base_url.rstrip("/")
        self.token = token
        self.timeout = timeout

    def _request_json(
        self, method: str, path: str, body: dict[str, Any] | None = None
    ) -> Any:
        url = f"{self.base_url}{path}"
        headers = {
            "Authorization": f"Bearer {self.token}",
            "Accept": "application/json",
        }
        payload: bytes | None = None
        if body is not None:
            payload = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"

        req = urllib.request.Request(url, data=payload, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                raw = resp.read().decode("utf-8")
        except urllib.error.HTTPError as exc:
            detail = exc.read().decode("utf-8", errors="replace")[:200]
            raise HomeAssistantError(f"HA HTTP {exc.code} on {path}: {detail}") from exc
        except urllib.error.URLError as exc:
            raise HomeAssistantError(f"HA request failed on {path}: {exc.reason}") from exc

        try:
            return json.loads(raw)
        except json.JSONDecodeError as exc:
            raise HomeAssistantError(f"invalid JSON from HA on {path}: {exc}") from exc

    def fetch_todo_items(self, entity_id: str) -> list[TodoItem]:
        data = self._request_json(
            "POST",
            "/api/services/todo/get_items?return_response",
            {"entity_id": entity_id},
        )
        return parse_todo_response(data, entity_id)

    def fetch_weather_snapshot(
        self,
        entity_id: str,
        *,
        place_override: str | None = None,
        ttl_seconds: int = DEFAULT_WEATHER_TTL_SECONDS,
        now: int | None = None,
    ) -> WeatherSnapshot:
        quoted = urllib.parse.quote(entity_id, safe="._-")
        data = self._request_json("GET", f"/api/states/{quoted}")
        return parse_weather_state(
            data, place_override=place_override, ttl_seconds=ttl_seconds, now=now
        )


# ---------------------------------------------------------------------------
# Persistent local sync state (monotonic revision + content hash)
# ---------------------------------------------------------------------------
@dataclass
class KeySyncState:
    revision: int = 0
    acked_revision: int = 0
    content_sha256: str = ""
    payload_hex: str = ""
    updated_at: int = 0
    expires_at: int = 0

    def has_pending(self) -> bool:
        return self.revision > self.acked_revision and bool(self.payload_hex)

    def payload_bytes(self) -> bytes:
        return bytes.fromhex(self.payload_hex) if self.payload_hex else b""


@dataclass
class SyncStateStore:
    """JSON-backed durable state for companion identity and per-key revisions."""

    path: Path
    companion_id: bytes = field(default_factory=lambda: _random_companion_id())
    keys: dict[int, KeySyncState] = field(default_factory=dict)
    last_clock_sync_at: int = 0

    @classmethod
    def load(
        cls, path: Path | str, *, companion_id_override: bytes | None = None
    ) -> "SyncStateStore":
        file_path = Path(path)
        if not file_path.exists():
            store = cls(
                path=file_path,
                companion_id=companion_id_override or _random_companion_id(),
            )
            store.save()
            return store

        raw = json.loads(file_path.read_text(encoding="utf-8"))
        cid_hex = raw.get("companion_id_hex", "")
        if companion_id_override is not None:
            cid = companion_id_override
        elif isinstance(cid_hex, str) and len(cid_hex) == 32:
            cid = bytes.fromhex(cid_hex)
            if cid == b"\x00" * 16:
                cid = _random_companion_id()
        else:
            cid = _random_companion_id()

        keys: dict[int, KeySyncState] = {}
        for k_str, entry in (raw.get("keys") or {}).items():
            key_int = int(k_str, 0)
            keys[key_int] = KeySyncState(
                revision=int(entry.get("revision", 0)),
                acked_revision=int(entry.get("acked_revision", 0)),
                content_sha256=str(entry.get("content_sha256", "")),
                payload_hex=str(entry.get("payload_hex", "")),
                updated_at=int(entry.get("updated_at", 0)),
                expires_at=int(entry.get("expires_at", 0)),
            )

        return cls(
            path=file_path,
            companion_id=cid,
            keys=keys,
            last_clock_sync_at=int(raw.get("last_clock_sync_at", 0)),
        )

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "version": 1,
            "companion_id_hex": self.companion_id.hex(),
            "last_clock_sync_at": self.last_clock_sync_at,
            "keys": {
                f"0x{k:04x}": {
                    "revision": v.revision,
                    "acked_revision": v.acked_revision,
                    "content_sha256": v.content_sha256,
                    "payload_hex": v.payload_hex,
                    "updated_at": v.updated_at,
                    "expires_at": v.expires_at,
                }
                for k, v in sorted(self.keys.items())
            },
        }
        tmp_path = self.path.with_suffix(self.path.suffix + ".tmp")
        tmp_path.write_text(
            json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        os.replace(tmp_path, self.path)

    def update_todo(
        self,
        items: list[TodoItem],
        *,
        now: int | None = None,
        expires_at: int = 0,
        force: bool = False,
    ) -> bool:
        """Update 0x0103 To-Do state if content changed. Returns True if revision bumped."""
        ts = int(now if now is not None else time.time())
        digest = todo_content_hash(items)
        state = self.keys.setdefault(TODO_SYNC_KEY, KeySyncState())
        if not force and state.content_sha256 == digest and state.revision > 0:
            return False

        encoded = encode_todo_snapshot(
            TodoSnapshot(items=items, updated_at=ts, expires_at=expires_at)
        )
        state.revision = max(state.revision, state.acked_revision) + 1
        state.content_sha256 = digest
        state.payload_hex = encoded.hex()
        state.updated_at = ts
        state.expires_at = expires_at
        self.save()
        return True

    def update_weather(
        self,
        snapshot: WeatherSnapshot,
        *,
        now: int | None = None,
        refresh_before_expiry_seconds: int = 1800,
        force: bool = False,
    ) -> bool:
        """Update 0x0102 Weather state if content changed or near expiry. Returns True if bumped."""
        ts = int(now if now is not None else time.time())
        digest = weather_content_hash(snapshot)
        state = self.keys.setdefault(WEATHER_SYNC_KEY, KeySyncState())
        near_expiry = (
            state.expires_at > 0
            and ts >= state.expires_at - refresh_before_expiry_seconds
        )
        if (
            not force
            and not near_expiry
            and state.content_sha256 == digest
            and state.revision > 0
        ):
            return False

        encoded = encode_weather_snapshot(snapshot)
        state.revision = max(state.revision, state.acked_revision) + 1
        state.content_sha256 = digest
        state.payload_hex = encoded.hex()
        state.updated_at = ts
        state.expires_at = snapshot.expires_at
        self.save()
        return True

    def mark_acked(self, key: int, revision: int) -> None:
        state = self.keys.setdefault(key, KeySyncState())
        if revision > state.acked_revision:
            state.acked_revision = revision
        if revision > state.revision:
            state.revision = revision
        self.save()

    def mark_clock_synced(self, now: int | None = None) -> None:
        self.last_clock_sync_at = int(now if now is not None else time.time())
        self.save()

    def pending_items(self) -> list[tuple[int, int, bytes]]:
        """Return list of (key, revision, payload_bytes) awaiting ACK on Note4."""
        result: list[tuple[int, int, bytes]] = []
        for key, state in sorted(self.keys.items()):
            if state.has_pending():
                result.append((key, state.revision, state.payload_bytes()))
        return result

    def build_sync_cursors(self) -> list[SyncCursor]:
        """Build SyncCursor list for Hello TLV 4."""
        cursors: list[SyncCursor] = []
        for key, state in sorted(self.keys.items()):
            if state.revision == 0 and state.acked_revision == 0:
                continue
            pending = state.revision if state.has_pending() else 0
            cursors.append(
                SyncCursor(
                    key=key,
                    outbound_acknowledged=state.acked_revision,
                    inbound_applied=0,
                    pending_revision=pending,
                )
            )
        return cursors


def _random_companion_id() -> bytes:
    while True:
        cid = secrets.token_bytes(16)
        if cid != b"\x00" * 16:
            return cid
