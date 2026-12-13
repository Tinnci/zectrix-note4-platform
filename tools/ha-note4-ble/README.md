# Note4 E-Ink BLE Home Assistant Custom Integration (`custom_components/note4_ble`)

In-process Home Assistant integration that shares Home Assistant's `habluetooth`
passive scanning stream and `bleak-retry-connector` connection-slot arbiter so it
**never conflicts** with existing BLE sensor integrations (`xiaomi_ble`, `bthome`, etc.)
and requires **no long-lived HA API token**.

## Features
- **Zero extra BLE scanning**: Registers a passive callback via
  `homeassistant.components.bluetooth.async_register_callback(..., PASSIVE)`.
- **Safe HCI slot coexistence**: Connects through `bleak_retry_connector.establish_connection()`
  with single-flight locking, 30 s cooldown, and exponential backoff up to 600 s.
- **Zero-token local data access**: Reads `todo.*` lists (`todo.get_items`), `weather.*`
  states, and local timezone directly inside Home Assistant.
- **Services**:
  - `note4_ble.sync_now`: trigger an immediate sync (optional `force: true`).
  - `note4_ble.enroll`: supply a one-time pairing `generation` + 32-hex `token_hex`.

## YAML Package Example (`config/packages/note4_ble.yaml`)
```yaml
note4_ble:
  mac: "44:B1:76:AF:F2:42"
  todo_entities:
    - todo.dai_ban_shi_xiang
    - todo.gou_wu_qing_dan
  weather_entity: weather.jingan
  weather_place: "静安"
  clock_sync_interval: 1800
```

## Unit Tests
```bash
uv run tools/ha-note4-ble/test_note4_ble.py -v
```
