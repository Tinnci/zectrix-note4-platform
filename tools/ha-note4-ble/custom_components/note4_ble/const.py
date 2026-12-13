"""Constants for the Note4 E-Ink BLE Home Assistant integration."""

from __future__ import annotations

DOMAIN = "note4_ble"
STORAGE_VERSION = 1

CONF_MAC = "mac"
CONF_TODO_ENTITIES = "todo_entities"
CONF_WEATHER_ENTITY = "weather_entity"
CONF_WEATHER_PLACE = "weather_place"
CONF_CLOCK_SYNC_INTERVAL = "clock_sync_interval"
CONF_WEATHER_TTL = "weather_ttl"
CONF_HUB_PSK = "hub_psk"

DEFAULT_MAC = "44:B1:76:AF:F2:42"
DEFAULT_CLOCK_SYNC_INTERVAL_S = 1800  # 30 min
DEFAULT_WEATHER_TTL_S = 3 * 3600      # 3 hours (<= 6h Note4 max)
DEFAULT_ALERT_TTL_S = 2 * 3600        # 2 hours
DEFAULT_ALERT_TTL_MINUTES = 120
MIN_SYNC_COOLDOWN_S = 30.0
INITIAL_BACKOFF_S = 60.0
MAX_BACKOFF_S = 600.0
GATT_FRAME_TIMEOUT_S = 5.0
CONNECT_TIMEOUT_S = 10.0

SERVICE_SYNC_NOW = "sync_now"
SERVICE_ENROLL = "enroll"
SERVICE_SEND_ALERT = "send_alert"

ATTR_GENERATION = "generation"
ATTR_TOKEN_HEX = "token_hex"
ATTR_FORCE = "force"
ATTR_TITLE = "title"
ATTR_BODY = "body"
ATTR_SEVERITY = "severity"
ATTR_WMO_CODE = "wmo_code"
ATTR_TTL_MINUTES = "ttl_minutes"
ATTR_AUTO_FOCUS = "auto_focus"
