"""Note4 E-Ink BLE Home Assistant custom integration."""

from __future__ import annotations

import logging
from typing import Any

import voluptuous as vol
from homeassistant import config_entries
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import Platform
from homeassistant.core import HomeAssistant, ServiceCall
from homeassistant.helpers import config_validation as cv

from .const import (
    ATTR_AUTO_FOCUS,
    ATTR_BODY,
    ATTR_CHIME_ID,
    ATTR_CHIME_ON_EXPIRE,
    ATTR_CLEAR,
    ATTR_FORCE,
    ATTR_GENERATION,
    ATTR_ICON_ID,
    ATTR_IGNORE_QUIET_HOURS,
    ATTR_IMAGE_PATH,
    ATTR_INVERTED,
    ATTR_MESSAGE,
    ATTR_MODE,
    ATTR_MUTED,
    ATTR_SEVERITY,
    ATTR_TEXT,
    ATTR_TIMER_SECONDS,
    ATTR_TITLE,
    ATTR_TOKEN_HEX,
    ATTR_TTL_MINUTES,
    ATTR_VOICE,
    ATTR_VOLUME,
    ATTR_WMO_CODE,
    CONF_CLOCK_SYNC_INTERVAL,
    CONF_HUB_PSK,
    CONF_MAC,
    CONF_TODO_ENTITIES,
    CONF_WEATHER_ENTITY,
    CONF_WEATHER_PLACE,
    CONF_WEATHER_TTL,
    DEFAULT_ALERT_TTL_MINUTES,
    DEFAULT_CLOCK_SYNC_INTERVAL_S,
    DEFAULT_MAC,
    DEFAULT_WEATHER_TTL_S,
    DOMAIN,
    SERVICE_ENROLL,
    SERVICE_PLAY_CHIME,
    SERVICE_PUSH_CARD_IMAGE,
    SERVICE_SEND_ALERT,
    SERVICE_SET_AUDIO_MUTE,
    SERVICE_SET_STATUS_PILL,
    SERVICE_SPEAK,
    SERVICE_SYNC_NOW,
)
from .protocol import VALID_WMO_CODES, parse_hub_psk
from .sync_manager import Note4BleSyncManager

_LOGGER = logging.getLogger(__name__)
PLATFORMS: list[Platform] = [Platform.SENSOR]


def _validate_hub_psk(value: Any) -> str:
    """Validate optional 64-hex-char Hub PSK without logging or echoing its value."""
    text = cv.string(value).strip()
    if not text:
        return ""
    try:
        psk = parse_hub_psk(text)
    except ValueError as exc:
        raise vol.Invalid(str(exc)) from None
    return psk.hex() if psk is not None else ""


CONFIG_SCHEMA = vol.Schema(
    {
        DOMAIN: vol.Schema(
            {
                vol.Optional(CONF_MAC, default=DEFAULT_MAC): cv.string,
                vol.Optional(CONF_TODO_ENTITIES, default=[]): vol.All(
                    cv.ensure_list, [cv.entity_id]
                ),
                vol.Optional(CONF_WEATHER_ENTITY): cv.entity_id,
                vol.Optional(CONF_WEATHER_PLACE): cv.string,
                vol.Optional(
                    CONF_CLOCK_SYNC_INTERVAL, default=DEFAULT_CLOCK_SYNC_INTERVAL_S
                ): vol.All(vol.Coerce(int), vol.Range(min=300, max=86400)),
                vol.Optional(
                    CONF_WEATHER_TTL, default=DEFAULT_WEATHER_TTL_S
                ): vol.All(vol.Coerce(int), vol.Range(min=300, max=21600)),
                vol.Optional(CONF_HUB_PSK): _validate_hub_psk,
            }
        )
    },
    extra=vol.ALLOW_EXTRA,
)


async def async_setup(hass: HomeAssistant, config: dict[str, Any]) -> bool:
    """Import optional YAML `note4_ble:` configuration into a ConfigEntry."""
    hass.data.setdefault(DOMAIN, {})
    yaml_cfg = config.get(DOMAIN)
    if yaml_cfg:
        hass.async_create_task(
            hass.config_entries.flow.async_init(
                DOMAIN,
                context={"source": config_entries.SOURCE_IMPORT},
                data=dict(yaml_cfg),
            )
        )
    return True


def _register_services(hass: HomeAssistant) -> None:
    async def _handle_sync_now(call: ServiceCall) -> None:
        force = bool(call.data.get(ATTR_FORCE, False))
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                await manager.async_sync(force=force, trigger_reason="service")

    async def _handle_enroll(call: ServiceCall) -> None:
        generation = int(call.data[ATTR_GENERATION])
        token_hex = str(call.data[ATTR_TOKEN_HEX])
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                manager.set_enrollment_proof(generation, token_hex)
                await manager.async_sync(force=True, trigger_reason="enroll")

    async def _handle_send_alert(call: ServiceCall) -> None:
        title = str(call.data.get(ATTR_TITLE, ""))
        body = str(call.data.get(ATTR_BODY, ""))
        severity = int(call.data.get(ATTR_SEVERITY, 2))
        wmo_code = int(call.data.get(ATTR_WMO_CODE, 95))
        ttl_minutes = int(call.data.get(ATTR_TTL_MINUTES, DEFAULT_ALERT_TTL_MINUTES))
        auto_focus = bool(call.data.get(ATTR_AUTO_FOCUS, True))
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                await manager.async_send_alert(
                    title=title,
                    body=body,
                    severity=severity,
                    wmo_code=wmo_code,
                    ttl_minutes=ttl_minutes,
                    auto_focus=auto_focus,
                )

    async def _handle_set_status_pill(call: ServiceCall) -> None:
        text = str(call.data.get(ATTR_TEXT, ""))
        inverted = bool(call.data.get(ATTR_INVERTED, True))
        icon_id = int(call.data.get(ATTR_ICON_ID, 0))
        ttl_minutes = int(call.data.get(ATTR_TTL_MINUTES, 60))
        timer_seconds = int(call.data.get(ATTR_TIMER_SECONDS, 0))
        chime_on_expire = bool(call.data.get(ATTR_CHIME_ON_EXPIRE, True))
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                await manager.async_set_status_pill(
                    text=text,
                    inverted=inverted,
                    icon_id=icon_id,
                    ttl_minutes=ttl_minutes,
                    timer_seconds=timer_seconds,
                    chime_on_expire=chime_on_expire,
                )

    async def _handle_play_chime(call: ServiceCall) -> None:
        chime_id = int(call.data.get(ATTR_CHIME_ID, 1))
        volume = int(call.data.get(ATTR_VOLUME, 70))
        ignore_quiet = bool(call.data.get(ATTR_IGNORE_QUIET_HOURS, False))
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                await manager.async_play_chime(
                    chime_id=chime_id,
                    volume=volume,
                    ignore_quiet_hours=ignore_quiet,
                )

    async def _handle_speak(call: ServiceCall) -> None:
        message = str(call.data.get(ATTR_MESSAGE, ""))
        voice = str(call.data.get(ATTR_VOICE, "zh-CN-XiaoxiaoNeural"))
        volume = int(call.data.get(ATTR_VOLUME, 75))
        ignore_quiet = bool(call.data.get(ATTR_IGNORE_QUIET_HOURS, False))
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                await manager.async_speak(
                    message=message,
                    voice=voice,
                    volume=volume,
                    ignore_quiet_hours=ignore_quiet,
                )

    async def _handle_set_audio_mute(call: ServiceCall) -> None:
        muted = bool(call.data[ATTR_MUTED])
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                await manager.async_set_audio_mute(muted=muted)

    async def _handle_push_card_image(call: ServiceCall) -> None:
        mode = str(call.data.get(ATTR_MODE, "climate_24h"))
        image_path = str(call.data.get(ATTR_IMAGE_PATH, ""))
        title = str(call.data.get(ATTR_TITLE, ""))
        clear = bool(call.data.get(ATTR_CLEAR, False))
        auto_focus = bool(call.data.get(ATTR_AUTO_FOCUS, True))
        for manager in list(hass.data.get(DOMAIN, {}).values()):
            if isinstance(manager, Note4BleSyncManager):
                await manager.async_push_card_image(
                    mode=mode,
                    image_path=image_path,
                    title=title,
                    clear=clear,
                    auto_focus=auto_focus,
                )

    if not hass.services.has_service(DOMAIN, SERVICE_SYNC_NOW):
        hass.services.async_register(
            DOMAIN,
            SERVICE_SYNC_NOW,
            _handle_sync_now,
            schema=vol.Schema({vol.Optional(ATTR_FORCE, default=False): cv.boolean}),
        )
    if not hass.services.has_service(DOMAIN, SERVICE_ENROLL):
        hass.services.async_register(
            DOMAIN,
            SERVICE_ENROLL,
            _handle_enroll,
            schema=vol.Schema(
                {
                    vol.Required(ATTR_GENERATION): vol.All(
                        vol.Coerce(int), vol.Range(min=1, max=0xFFFFFFFF)
                    ),
                    vol.Required(ATTR_TOKEN_HEX): cv.string,
                }
            ),
        )
    if not hass.services.has_service(DOMAIN, SERVICE_SEND_ALERT):
        hass.services.async_register(
            DOMAIN,
            SERVICE_SEND_ALERT,
            _handle_send_alert,
            schema=vol.Schema(
                {
                    vol.Optional(ATTR_TITLE, default=""): cv.string,
                    vol.Optional(ATTR_BODY, default=""): cv.string,
                    vol.Optional(ATTR_SEVERITY, default=2): vol.All(
                        vol.Coerce(int), vol.Range(min=0, max=3)
                    ),
                    vol.Optional(ATTR_WMO_CODE, default=95): vol.All(
                        vol.Coerce(int), vol.In(VALID_WMO_CODES)
                    ),
                    vol.Optional(
                        ATTR_TTL_MINUTES, default=DEFAULT_ALERT_TTL_MINUTES
                    ): vol.All(vol.Coerce(int), vol.Range(min=0, max=10080)),
                    vol.Optional(ATTR_AUTO_FOCUS, default=True): cv.boolean,
                }
            ),
        )
    if not hass.services.has_service(DOMAIN, SERVICE_SET_STATUS_PILL):
        hass.services.async_register(
            DOMAIN,
            SERVICE_SET_STATUS_PILL,
            _handle_set_status_pill,
            schema=vol.Schema(
                {
                    vol.Optional(ATTR_TEXT, default=""): cv.string,
                    vol.Optional(ATTR_INVERTED, default=True): cv.boolean,
                    vol.Optional(ATTR_ICON_ID, default=0): vol.All(
                        vol.Coerce(int), vol.Range(min=0, max=5)
                    ),
                    vol.Optional(ATTR_TTL_MINUTES, default=60): vol.All(
                        vol.Coerce(int), vol.Range(min=0, max=10080)
                    ),
                    vol.Optional(ATTR_TIMER_SECONDS, default=0): vol.All(
                        vol.Coerce(int), vol.Range(min=0, max=86400)
                    ),
                    vol.Optional(ATTR_CHIME_ON_EXPIRE, default=True): cv.boolean,
                }
            ),
        )
    if not hass.services.has_service(DOMAIN, SERVICE_PLAY_CHIME):
        hass.services.async_register(
            DOMAIN,
            SERVICE_PLAY_CHIME,
            _handle_play_chime,
            schema=vol.Schema(
                {
                    vol.Optional(ATTR_CHIME_ID, default=1): vol.All(
                        vol.Coerce(int), vol.Range(min=1, max=5)
                    ),
                    vol.Optional(ATTR_VOLUME, default=70): vol.All(
                        vol.Coerce(int), vol.Range(min=0, max=100)
                    ),
                    vol.Optional(ATTR_IGNORE_QUIET_HOURS, default=False): cv.boolean,
                }
            ),
        )
    if not hass.services.has_service(DOMAIN, SERVICE_SPEAK):
        hass.services.async_register(
            DOMAIN,
            SERVICE_SPEAK,
            _handle_speak,
            schema=vol.Schema(
                {
                    vol.Required(ATTR_MESSAGE): cv.string,
                    vol.Optional(ATTR_VOICE, default="zh-CN-XiaoxiaoNeural"): cv.string,
                    vol.Optional(ATTR_VOLUME, default=75): vol.All(
                        vol.Coerce(int), vol.Range(min=0, max=100)
                    ),
                    vol.Optional(ATTR_IGNORE_QUIET_HOURS, default=False): cv.boolean,
                }
            ),
        )
    if not hass.services.has_service(DOMAIN, SERVICE_SET_AUDIO_MUTE):
        hass.services.async_register(
            DOMAIN,
            SERVICE_SET_AUDIO_MUTE,
            _handle_set_audio_mute,
            schema=vol.Schema({vol.Required(ATTR_MUTED): cv.boolean}),
        )
    if not hass.services.has_service(DOMAIN, SERVICE_PUSH_CARD_IMAGE):
        hass.services.async_register(
            DOMAIN,
            SERVICE_PUSH_CARD_IMAGE,
            _handle_push_card_image,
            schema=vol.Schema(
                {
                    vol.Optional(ATTR_MODE, default="climate_24h"): vol.In(
                        ("climate_24h", "image")
                    ),
                    vol.Optional(ATTR_IMAGE_PATH, default=""): cv.string,
                    vol.Optional(ATTR_TITLE, default=""): cv.string,
                    vol.Optional(ATTR_CLEAR, default=False): cv.boolean,
                    vol.Optional(ATTR_AUTO_FOCUS, default=True): cv.boolean,
                }
            ),
        )


async def async_setup_entry(hass: HomeAssistant, entry: ConfigEntry) -> bool:
    """Set up Note4 E-Ink BLE from a config entry."""
    hass.data.setdefault(DOMAIN, {})
    manager = Note4BleSyncManager(
        hass,
        entry_id=entry.entry_id,
        mac=entry.data[CONF_MAC],
        todo_entities=entry.data.get(CONF_TODO_ENTITIES, []),
        weather_entity=entry.data.get(CONF_WEATHER_ENTITY),
        weather_place=entry.data.get(CONF_WEATHER_PLACE),
        clock_sync_interval=entry.data.get(
            CONF_CLOCK_SYNC_INTERVAL, DEFAULT_CLOCK_SYNC_INTERVAL_S
        ),
        weather_ttl=entry.data.get(CONF_WEATHER_TTL, DEFAULT_WEATHER_TTL_S),
        hub_psk=entry.data.get(CONF_HUB_PSK),
    )
    hass.data[DOMAIN][entry.entry_id] = manager
    await manager.async_start()
    _register_services(hass)
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    return True


async def async_unload_entry(hass: HomeAssistant, entry: ConfigEntry) -> bool:
    """Unload a Note4 E-Ink BLE config entry cleanly."""
    unload_ok = await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
    manager: Note4BleSyncManager | None = hass.data.get(DOMAIN, {}).pop(entry.entry_id, None)
    if manager is not None:
        await manager.async_stop()
    if not hass.data.get(DOMAIN):
        hass.services.async_remove(DOMAIN, SERVICE_SYNC_NOW)
        hass.services.async_remove(DOMAIN, SERVICE_ENROLL)
        hass.services.async_remove(DOMAIN, SERVICE_SEND_ALERT)
        hass.services.async_remove(DOMAIN, SERVICE_SET_STATUS_PILL)
        hass.services.async_remove(DOMAIN, SERVICE_PLAY_CHIME)
        hass.services.async_remove(DOMAIN, SERVICE_SPEAK)
        hass.services.async_remove(DOMAIN, SERVICE_SET_AUDIO_MUTE)
        hass.services.async_remove(DOMAIN, SERVICE_PUSH_CARD_IMAGE)
    return unload_ok
