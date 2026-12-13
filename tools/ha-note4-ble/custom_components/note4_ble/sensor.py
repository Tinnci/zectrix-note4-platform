"""Diagnostic and power/environmental sensors for Note4 E-Ink BLE integration."""

from __future__ import annotations

from typing import Any

from homeassistant.components.sensor import (
    SensorDeviceClass,
    SensorEntity,
    SensorStateClass,
)
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import (
    PERCENTAGE,
    SIGNAL_STRENGTH_DECIBELS_MILLIWATT,
    UnitOfElectricPotential,
    UnitOfPower,
    UnitOfTemperature,
    UnitOfTime,
)
from homeassistant.core import HomeAssistant
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN
from .protocol import STATUS_PILL_SYNC_KEY, TODO_SYNC_KEY, WEATHER_SYNC_KEY
from .sync_manager import Note4BleSyncManager


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    manager: Note4BleSyncManager = hass.data[DOMAIN][entry.entry_id]
    async_add_entities(
        [
            Note4BleStatusSensor(manager),
            Note4BatterySensor(manager),
            Note4BatteryVoltageSensor(manager),
            Note4PanelTemperatureSensor(manager),
            Note4EstimatedPowerSensor(manager),
            Note4DaysRemainingSensor(manager),
            Note4EpdRefreshesSensor(manager),
            Note4BleRssiSensor(manager),
        ]
    )


class _Note4BaseSensor(SensorEntity):
    """Base entity binding all Note4 sensors to one DeviceInfo dataclass."""

    _attr_has_entity_name = True

    def __init__(self, manager: Note4BleSyncManager, suffix: str) -> None:
        self._manager = manager
        mac_slug = manager.mac.replace(":", "").lower()
        self._attr_unique_id = f"note4_ble_{mac_slug}_{suffix}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, manager.mac)},
            name="Note4",
            manufacturer="Zectrix",
            model="Note4 E-Ink (400×300)",
        )
        self._unsub = None

    async def async_added_to_hass(self) -> None:
        self._unsub = self._manager.add_listener(self.async_write_ha_state)

    async def async_will_remove_from_hass(self) -> None:
        if self._unsub is not None:
            self._unsub()
            self._unsub = None


class Note4BleStatusSensor(_Note4BaseSensor):
    """Diagnostic sensor exposing Note4 BLE sync state, revisions, and telemetry."""

    _attr_name = "BLE Sync Status"
    _attr_icon = "mdi:bluetooth-transfer"

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "status")

    @property
    def native_value(self) -> str:
        return self._manager.status

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        todo_entry = self._manager.state.keys.get(TODO_SYNC_KEY)
        weather_entry = self._manager.state.keys.get(WEATHER_SYNC_KEY)
        pill_entry = self._manager.state.keys.get(STATUS_PILL_SYNC_KEY)
        alert_attrs = self._manager.alert_status()
        telemetry = self._manager.telemetry_attributes()
        return {
            "mac": self._manager.mac,
            "companion_id": self._manager.state.companion_id.hex(),
            "hub_psk_configured": self._manager.hub_psk_configured,
            "battery_pct": self._manager.battery_pct,
            "battery_mv": self._manager.battery_mv,
            "charging": self._manager.charging,
            "charge_full": self._manager.charge_full,
            "panel_temp_c": self._manager.panel_temp_c,
            "audio_muted": self._manager.audio_muted,
            "active_card": self._manager.active_card,
            "timer_active": self._manager.timer_active,
            "ble_mtu": self._manager.last_ble_mtu,
            "clock_invalid": self._manager.clock_invalid,
            "beacon_version": self._manager.beacon_version,
            "beacon_todo_rev_lo": self._manager.todo_rev_lo,
            "beacon_weather_rev_lo": self._manager.weather_rev_lo,
            "beacon_alert_rev_lo": self._manager.alert_rev_lo,
            "beacon_pill_rev_lo": self._manager.pill_rev_lo,
            "todo_entities": self._manager.todo_entities,
            "todo_item_count": self._manager.todo_item_count,
            "todo_revision": todo_entry["revision"] if todo_entry else 0,
            "todo_acked_revision": todo_entry["acked_revision"] if todo_entry else 0,
            "weather_entity": self._manager.weather_entity,
            "weather_revision": weather_entry["revision"] if weather_entry else 0,
            "weather_acked_revision": weather_entry["acked_revision"] if weather_entry else 0,
            "pill_revision": pill_entry["revision"] if pill_entry else 0,
            "pill_acked_revision": pill_entry["acked_revision"] if pill_entry else 0,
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
            **telemetry,
        }


class Note4BatterySensor(_Note4BaseSensor):
    _attr_name = "Battery"
    _attr_device_class = SensorDeviceClass.BATTERY
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_native_unit_of_measurement = PERCENTAGE

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "battery")

    @property
    def native_value(self) -> int | None:
        pct = self._manager.battery_pct
        return pct if pct is not None and 0 <= pct <= 100 else None


class Note4BatteryVoltageSensor(_Note4BaseSensor):
    _attr_name = "Battery Voltage"
    _attr_device_class = SensorDeviceClass.VOLTAGE
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_native_unit_of_measurement = UnitOfElectricPotential.MILLIVOLT

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "battery_voltage")

    @property
    def native_value(self) -> int | None:
        mv = self._manager.battery_mv
        return mv if mv is not None and mv > 0 else None


class Note4PanelTemperatureSensor(_Note4BaseSensor):
    _attr_name = "Panel Temperature"
    _attr_device_class = SensorDeviceClass.TEMPERATURE
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_native_unit_of_measurement = UnitOfTemperature.CELSIUS

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "panel_temperature")

    @property
    def native_value(self) -> float | None:
        return self._manager.panel_temp_c


class Note4EstimatedPowerSensor(_Note4BaseSensor):
    _attr_name = "Estimated Power"
    _attr_device_class = SensorDeviceClass.POWER
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_native_unit_of_measurement = UnitOfPower.MILLIWATT
    _attr_icon = "mdi:flash-outline"

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "estimated_power")

    @property
    def native_value(self) -> float | None:
        return self._manager.estimated_power_mw


class Note4DaysRemainingSensor(_Note4BaseSensor):
    _attr_name = "Estimated Battery Life"
    _attr_device_class = SensorDeviceClass.DURATION
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_native_unit_of_measurement = UnitOfTime.DAYS
    _attr_icon = "mdi:battery-clock-outline"

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "days_remaining")

    @property
    def native_value(self) -> float | None:
        return self._manager.estimated_days_remaining


class Note4EpdRefreshesSensor(_Note4BaseSensor):
    _attr_name = "E-Ink Refreshes"
    _attr_state_class = SensorStateClass.TOTAL_INCREASING
    _attr_icon = "mdi:refresh"

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "epd_refreshes")

    @property
    def native_value(self) -> int | None:
        return self._manager.epd_total_refreshes


class Note4BleRssiSensor(_Note4BaseSensor):
    _attr_name = "BLE Signal"
    _attr_device_class = SensorDeviceClass.SIGNAL_STRENGTH
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_native_unit_of_measurement = SIGNAL_STRENGTH_DECIBELS_MILLIWATT

    def __init__(self, manager: Note4BleSyncManager) -> None:
        super().__init__(manager, "ble_rssi")

    @property
    def native_value(self) -> int | None:
        return self._manager.last_rssi
