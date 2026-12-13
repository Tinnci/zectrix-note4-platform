# Note4 Home Assistant BLE Central Sync Daemon

Lightweight Python BLE central daemon (`tools/ha-ble-central/`) that runs on your Home Assistant Linux/postmarketOS host and pushes:

- **Clock & timezone** (`ClockSample` in `Hello` TLV 5, using host local timezone e.g. `CST+0800` / `+28800 s`)
- **Home Assistant To-Do list** (durable key `0x0103`, `TodoSnapshot` binary format, UTF-8 / CJK safe, `<= 256 B`)
- **Home Assistant Weather** (optional durable key `0x0102`, `WeatherSnapshot` binary format)

directly to Note4 over Note4's GATT companion protocol (~1 s connection window), without waking Wi-Fi on Note4.

## Target Host Reference

Tested/designed for:
- Host: `192.168.31.175` (postmarketOS v25.12 `aarch64`, timezone `CST+0800`)
- BlueZ controller: `EC:5C:68:74:F0:08` (`hci0`)
- Note4 BLE MAC: `44:B1:76:AF:F2:42`
- Home Assistant Docker: `2026.12.2` (`http://127.0.0.1:8123`)

## GATT Service & Wire Protocol

- Service UUID: `10c15e3f-15a9-0895-bb47-e24a678f299d`
- Write (HA -> Note4): `11c15e3f-15a9-0895-bb47-e24a678f299d`
- Notify (Note4 -> HA): `12c15e3f-15a9-0895-bb47-e24a678f299d`

Wire framing (`protocol.py`) is verified byte-for-byte against `protocol/golden-vectors.json` and `components/note4_companion/`.

## Prerequisites on postmarketOS / Linux

1. Ensure BlueZ (`bluetoothd`) is running and `hci0` is powered on:
   ```sh
   rc-service bluetooth status
   bluetoothctl show EC:5C:68:74:F0:08
   ```
2. Pair/bond Note4 with the host BlueZ controller (`bluetoothctl pair 44:B1:76:AF:F2:42 && bluetoothctl trust 44:B1:76:AF:F2:42`), and complete one-time companion enrollment (pass `--enroll-gen` and `--enroll-token` on the first `--once` run, or set `NOTE4_COMPANION_ID` to an already-enrolled 16-byte hex identity).
3. Create a Home Assistant Long-Lived Access Token (Profile -> Security -> Long-Lived Access Tokens).
4. Install `uv` (or Python 3.11+ with `bleak>=0.22.0`). `daemon.py` uses PEP 723 inline script metadata so `uv run` installs `bleak` automatically in an isolated cache.

## Environment Variables

| Variable | Default | Description |
|---|---|---|
| `HA_URL` | `http://127.0.0.1:8123` | Home Assistant REST API base URL |
| `HA_TOKEN` | *(required for HA sync)* | Home Assistant Long-Lived Access Token |
| `HA_TODO_ENTITY` | *(optional)* | HA To-Do entity ID, e.g. `todo.shopping_list` |
| `HA_WEATHER_ENTITY` | *(optional)* | HA Weather entity ID, e.g. `weather.forecast_home` |
| `HA_WEATHER_PLACE` | *(entity `friendly_name`)* | Override weather place label (UTF-8, `<= 48 B`) |
| `HA_WEATHER_TTL_SECONDS` | `10800` (3 h) | Weather snapshot expiry window (max `21600` / 6 h) |
| `NOTE4_BLE_MAC` | `44:B1:76:AF:F2:42` | Note4 BLE MAC address (also matched by service UUID) |
| `NOTE4_STATE_FILE` | `~/.local/state/note4-ha-ble/state.json` | Local JSON store for companion ID, content hashes, and monotonic revisions |
| `NOTE4_COMPANION_ID` | *(auto-generated & persisted)* | Optional 32-hex-char (16-byte) companion identity |
| `NOTE4_ENROLL_GEN` | *(optional)* | One-time enrollment generation (`u32`) |
| `NOTE4_ENROLL_TOKEN` | *(optional)* | One-time 32-hex-char enrollment token |
| `BLE_ADAPTER` | *(auto)* | Optional BlueZ adapter name (e.g. `hci0`) |
| `HA_POLL_INTERVAL_SECONDS` | `30` | Interval between HA REST polls |
| `CLOCK_SYNC_INTERVAL_SECONDS` | `3600` | Interval between periodic clock syncs |
| `BLE_SCAN_TIMEOUT_SECONDS` | `12` | BLE scan window per sync attempt |

## Quick Test & Usage

Dry-run (fetches HA To-Do/Weather, encodes binary snapshots, skips BLE):

```sh
HA_URL=http://127.0.0.1:8123 \
HA_TOKEN="<your-ha-token>" \
HA_TODO_ENTITY=todo.shopping_list \
uv run tools/ha-ble-central/daemon.py --once --dry-run -v
```

Single live BLE sync:

```sh
HA_URL=http://127.0.0.1:8123 \
HA_TOKEN="<your-ha-token>" \
HA_TODO_ENTITY=todo.shopping_list \
HA_WEATHER_ENTITY=weather.forecast_home \
NOTE4_BLE_MAC=44:B1:76:AF:F2:42 \
uv run tools/ha-ble-central/daemon.py --once -v
```

Run unit tests (pure stdlib, no BLE hardware required):

```sh
uv run tools/ha-ble-central/test_ha_ble_central.py -v
```

## OpenRC Background Service (postmarketOS / Alpine)

Create `/etc/conf.d/note4-ha-ble` (chmod `600`):

```sh
HA_URL="http://127.0.0.1:8123"
HA_TOKEN="<your-ha-token>"
HA_TODO_ENTITY="todo.shopping_list"
HA_WEATHER_ENTITY="weather.forecast_home"
NOTE4_BLE_MAC="44:B1:76:AF:F2:42"
NOTE4_STATE_FILE="/var/lib/note4-ha-ble/state.json"
BLE_ADAPTER="hci0"
```

Create `/etc/init.d/note4-ha-ble` (chmod `755`):

```sh
#!/sbin/openrc-run

name="note4-ha-ble"
description="Note4 Home Assistant BLE Central Sync Daemon"
command="/usr/local/bin/uv"
command_args="run /opt/zectrix-note4-platform/tools/ha-ble-central/daemon.py"
command_background="yes"
pidfile="/run/${RC_SVCNAME}.pid"
output_log="/var/log/${RC_SVCNAME}.log"
error_log="/var/log/${RC_SVCNAME}.log"

depend() {
    need net bluetooth
    after docker
}

start_pre() {
    checkpath --directory --mode 0750 /var/lib/note4-ha-ble
    export HA_URL HA_TOKEN HA_TODO_ENTITY HA_WEATHER_ENTITY
    export NOTE4_BLE_MAC NOTE4_STATE_FILE BLE_ADAPTER
}
```

Enable and start:

```sh
rc-update add note4-ha-ble default
rc-service note4-ha-ble start
```
