# Note4 E-Ink BLE Home Assistant Custom Integration (`custom_components/note4_ble`)

In-process Home Assistant integration that shares Home Assistant's `habluetooth`
passive scanning stream and `bleak-retry-connector` connection-slot arbiter so it
**never conflicts** with existing BLE sensor integrations (`xiaomi_ble`, `bthome`, etc.)
and requires **no long-lived HA API token**.

## Features
- **Zero extra BLE scanning**: Registers a passive callback via
  `homeassistant.components.bluetooth.async_register_callback(..., PASSIVE)` with
  event-loop thread-safe marshaling (`loop.call_soon_threadsafe`) for HA 2026.12+.
- **N4-HAB v1 Smart `0xFC4E` Beacon & Zero-Connection Idle**: Parses the 10-byte
  `0000fc4e-0000-1000-8000-00805f9b34fb` service-data beacon (`flags`, `battery_pct`,
  `todo_rev_lo`, `weather_rev_lo`, `boot_nonce`) and skips connecting completely when
  Note4's clock is valid and revisions already match. Automatically self-heals
  (`acked_revision = 0`) if Note4 reports `rev_lo == 0` after a flash or reset.
- **Zero-Touch Hub HMAC-SHA256 Auth**: Optional 32-byte (`64` hex chars) `hub_psk`
  authenticates `Hello` via `HELLO_HUB_HMAC_TYPE (6)` (`boot_nonce` LE + 32-byte
  HMAC-SHA256 over `"N4HAB1" || mac_be || boot_nonce_le || companion_id || unix_ms_le`)
  without requiring manual BLE bonding or ever logging the PSK in plaintext.
- **Safe HCI slot coexistence**: Connects through `bleak_retry_connector.establish_connection()`
  with single-flight locking, 30 s cooldown, and exponential backoff up to 600 s.
- **Zero-token local data access**: Reads `todo.*` lists (`todo.get_items`), `weather.*`
  states, and local timezone directly inside Home Assistant.
- **Automatic Weather/Storm Alert Interrupt (`0x0104`)**: Synthesizes durable alert
  snapshots (`ALERT_SYNC_KEY = 0x0104`) from HA `weather.*` warnings/alerts,
  thunderstorms/heavy rain (severity `3`), rain/drizzle/snow (severity `2`), and
  rapid temperature drops (`>= 5.0°C`, severity `2`), automatically clearing
  (`severity = 0`) when weather clears so Note4 returns cleanly to Card 0 Clock.
  Pending alerts also trigger an immediate BLE connect on Note4's next `0xFC4E` beacon.
- **Diagnostic sensor attributes (`sensor.note4_ble_status`)**: Exposes
  `battery_pct`, `clock_invalid`, `hub_psk_configured`, beacon `rev_lo` values,
  `alert_active`, `alert_severity`, `alert_title`, `alert_revision`,
  `alert_acked_revision`, and sync revisions/timestamps.
- **Services**:
  - `note4_ble.sync_now`: trigger an immediate sync (optional `force: true`).
  - `note4_ble.enroll`: supply a one-time pairing `generation` + 32-hex `token_hex`.
  - `note4_ble.send_alert`: push a custom fridge/weather alert (`title`, `body`,
    `severity=2`, `wmo_code=95`, `ttl_minutes=120`, `auto_focus=true`) to Note4
    immediately (preserved against auto-synthesis until expiry), or pass
    `severity: 0` to clear any active alert.

## YAML Package Example (`config/packages/note4_ble.yaml`)
```yaml
note4_ble:
  mac: "44:B1:76:AF:F2:42"
  hub_psk: !secret note4_hub_psk   # optional 64-hex-char (32-byte) N4-HAB v1 PSK
  todo_entities:
    - todo.dai_ban_shi_xiang
    - todo.gou_wu_qing_dan
  weather_entity: weather.jingan
  weather_place: "静安"
  clock_sync_interval: 1800
```

## Custom Alert Service Example
```yaml
service: note4_ble.send_alert
data:
  title: "雷阵雨提醒 · 静安 11°C"
  body: |-
    出门请带伞
    睡前请关好门窗
  severity: 3
  wmo_code: 95
  ttl_minutes: 120
  auto_focus: true
```

To clear an active alert manually:
```yaml
service: note4_ble.send_alert
data:
  severity: 0
```

## Unit Tests
```bash
uv run tools/ha-note4-ble/test_note4_ble.py -v
```
