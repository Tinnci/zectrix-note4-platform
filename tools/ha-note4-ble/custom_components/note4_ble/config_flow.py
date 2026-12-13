"""Config flow for Note4 E-Ink BLE integration (UI, Bluetooth discovery, YAML import)."""

from __future__ import annotations

from typing import Any

import voluptuous as vol
from homeassistant import config_entries
from homeassistant.data_entry_flow import FlowResult

from .const import (
    CONF_CLOCK_SYNC_INTERVAL,
    CONF_HUB_PSK,
    CONF_MAC,
    CONF_TODO_ENTITIES,
    CONF_WEATHER_ENTITY,
    CONF_WEATHER_PLACE,
    CONF_WEATHER_TTL,
    DEFAULT_CLOCK_SYNC_INTERVAL_S,
    DEFAULT_MAC,
    DEFAULT_WEATHER_TTL_S,
    DOMAIN,
)
from .protocol import parse_hub_psk
from .sync_manager import normalize_mac


def _parse_todo_entities(raw: Any) -> list[str]:
    if isinstance(raw, list):
        return [str(x).strip() for x in raw if str(x).strip()]
    if isinstance(raw, str):
        return [part.strip() for part in raw.split(",") if part.strip()]
    return []


class Note4BleConfigFlow(config_entries.ConfigFlow, domain=DOMAIN):
    """Handle config flow for Note4 E-Ink BLE."""

    VERSION = 1

    def __init__(self) -> None:
        self._discovered_mac: str | None = None

    async def async_step_user(
        self, user_input: dict[str, Any] | None = None
    ) -> FlowResult:
        errors: dict[str, str] = {}
        if user_input is not None:
            hub_psk_hex: str | None = None
            try:
                psk_bytes = parse_hub_psk(user_input.get(CONF_HUB_PSK))
                if psk_bytes is not None:
                    hub_psk_hex = psk_bytes.hex()
            except ValueError:
                errors[CONF_HUB_PSK] = "invalid_hub_psk"

            if not errors:
                mac = normalize_mac(user_input[CONF_MAC])
                await self.async_set_unique_id(mac)
                self._abort_if_unique_id_configured()
                data = {
                    CONF_MAC: mac,
                    CONF_TODO_ENTITIES: _parse_todo_entities(
                        user_input.get(CONF_TODO_ENTITIES, "")
                    ),
                    CONF_WEATHER_ENTITY: str(
                        user_input.get(CONF_WEATHER_ENTITY, "")
                    ).strip()
                    or None,
                    CONF_WEATHER_PLACE: str(
                        user_input.get(CONF_WEATHER_PLACE, "")
                    ).strip()
                    or None,
                    CONF_CLOCK_SYNC_INTERVAL: int(
                        user_input.get(
                            CONF_CLOCK_SYNC_INTERVAL, DEFAULT_CLOCK_SYNC_INTERVAL_S
                        )
                    ),
                    CONF_HUB_PSK: hub_psk_hex,
                }
                return self.async_create_entry(title=f"Note4 ({mac})", data=data)

        schema = vol.Schema(
            {
                vol.Required(CONF_MAC, default=self._discovered_mac or DEFAULT_MAC): str,
                vol.Optional(CONF_TODO_ENTITIES, default="todo.dai_ban_shi_xiang"): str,
                vol.Optional(CONF_WEATHER_ENTITY, default="weather.jingan"): str,
                vol.Optional(CONF_WEATHER_PLACE, default=""): str,
                vol.Optional(
                    CONF_CLOCK_SYNC_INTERVAL, default=DEFAULT_CLOCK_SYNC_INTERVAL_S
                ): vol.All(vol.Coerce(int), vol.Range(min=300, max=86400)),
                vol.Optional(CONF_HUB_PSK, default=""): str,
            }
        )
        return self.async_show_form(step_id="user", data_schema=schema, errors=errors)

    async def async_step_bluetooth(self, discovery_info: Any) -> FlowResult:
        mac = normalize_mac(getattr(discovery_info, "address", DEFAULT_MAC))
        await self.async_set_unique_id(mac)
        self._abort_if_unique_id_configured()
        self._discovered_mac = mac
        self.context["title_placeholders"] = {"name": f"Note4 ({mac})"}
        return await self.async_step_bluetooth_confirm()

    async def async_step_bluetooth_confirm(
        self, user_input: dict[str, Any] | None = None
    ) -> FlowResult:
        mac = self._discovered_mac or DEFAULT_MAC
        if user_input is not None:
            return self.async_create_entry(
                title=f"Note4 ({mac})",
                data={
                    CONF_MAC: mac,
                    CONF_TODO_ENTITIES: [],
                    CONF_WEATHER_ENTITY: None,
                    CONF_WEATHER_PLACE: None,
                    CONF_CLOCK_SYNC_INTERVAL: DEFAULT_CLOCK_SYNC_INTERVAL_S,
                    CONF_HUB_PSK: None,
                },
            )
        return self.async_show_form(
            step_id="bluetooth_confirm",
            description_placeholders={"mac": mac},
        )

    async def async_step_import(self, import_data: dict[str, Any]) -> FlowResult:
        mac = normalize_mac(import_data.get(CONF_MAC, DEFAULT_MAC))
        await self.async_set_unique_id(mac)
        psk_bytes = parse_hub_psk(import_data.get(CONF_HUB_PSK))
        data = {
            CONF_MAC: mac,
            CONF_TODO_ENTITIES: _parse_todo_entities(import_data.get(CONF_TODO_ENTITIES, [])),
            CONF_WEATHER_ENTITY: import_data.get(CONF_WEATHER_ENTITY) or None,
            CONF_WEATHER_PLACE: import_data.get(CONF_WEATHER_PLACE) or None,
            CONF_CLOCK_SYNC_INTERVAL: int(
                import_data.get(CONF_CLOCK_SYNC_INTERVAL, DEFAULT_CLOCK_SYNC_INTERVAL_S)
            ),
            CONF_WEATHER_TTL: int(
                import_data.get(CONF_WEATHER_TTL, DEFAULT_WEATHER_TTL_S)
            ),
            CONF_HUB_PSK: psk_bytes.hex() if psk_bytes is not None else None,
        }
        self._abort_if_unique_id_configured(updates=data)
        return self.async_create_entry(title=f"Note4 ({mac})", data=data)
