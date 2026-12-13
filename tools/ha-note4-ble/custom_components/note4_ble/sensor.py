"""Diagnostic status sensor for Note4 E-Ink BLE integration."""

from __future__ import annotations

from typing import Any

from homeassistant.components.sensor import SensorEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN
from .protocol import TODO_SYNC_KEY, WEATHER_SYNC_KEY
from .sync_manager import Note4BleSyncManager


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    manager: Note4BleSyncManager = hass.data[DOMAIN][entry.entry_id]
    async_add_entities([Note4BleStatusSensor(manager)])


class Note4BleStatusSensor(SensorEntity):
    """Diagnostic sensor exposing Note4 BLE sync state and revisions."""

    _attr_has_entity_name = True
    _attr_name = "BLE Sync Status"
    _attr_icon = "mdi:bluetooth-transfer"

    def __init__(self, manager: Note4BleSyncManager) -> None:
        self._manager = manager
        self._attr_unique_id = f"note4_ble_{manager.mac.replace(':', '').lower()}_status"
        self._unsub = None

    async def async_added_to_hass(self) -> None:
        self._unsub = self._manager.add_listener(self.async_write_ha_state)

    async def async_will_remove_from_hass(self) -> None:
        if self._unsub is not None:
            self._unsub()
            self._unsub = None

    @property
    def native_value(self) -> str:
        return self._manager.status

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        todo_entry = self._manager.state.keys.get(TODO_SYNC_KEY)
        weather_entry = self._manager.state.keys.get(WEATHER_SYNC_KEY)
        alert_attrs = self._manager.alert_status()
        return {
            "mac": self._manager.mac,
            "companion_id": self._manager.state.companion_id.hex(),
            "hub_psk_configured": self._manager.hub_psk_configured,
            "battery_pct": self._manager.battery_pct,
            "clock_invalid": self._manager.clock_invalid,
            "beacon_todo_rev_lo": self._manager.todo_rev_lo,
            "beacon_weather_rev_lo": self._manager.weather_rev_lo,
            "todo_entities": self._manager.todo_entities,
            "todo_item_count": self._manager.todo_item_count,
            "todo_revision": todo_entry["revision"] if todo_entry else 0,
            "todo_acked_revision": todo_entry["acked_revision"] if todo_entry else 0,
            "weather_entity": self._manager.weather_entity,
            "weather_revision": weather_entry["revision"] if weather_entry else 0,
            "weather_acked_revision": weather_entry["acked_revision"] if weather_entry else 0,
            "alert_active": alert_attrs["alert_active"],
            "alert_severity": alert_attrs["alert_severity"],
            "alert_title": alert_attrs["alert_title"],
            "alert_revision": alert_attrs["alert_revision"],
            "alert_acked_revision": alert_attrs["alert_acked_revision"],
            "last_clock_sync_at": self._manager.state.last_clock_sync_at,
            "last_sync_at": (
                self._manager.last_sync_at.isoformat() if self._manager.last_sync_at else None
            ),
            "last_seen_at": (
                self._manager.last_seen_at.isoformat() if self._manager.last_seen_at else None
            ),
            "last_rssi": self._manager.last_rssi,
            "last_sync_reason": self._manager.last_sync_reason,
            "last_error": self._manager.last_error,
        }
