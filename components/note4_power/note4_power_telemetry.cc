#include "note4_power_telemetry.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#endif

#ifndef RTC_DATA_ATTR
#define RTC_DATA_ATTR
#endif

namespace note4::power {
namespace {

constexpr uint32_t kTelemetryMagic = 0x4E34544DU;  // "N4TM"

struct PersistentCounters {
    uint32_t magic;
    uint32_t wake_count;
    uint32_t active_ms_total;
    uint32_t ble_conn_ms_total;
    uint32_t audio_pa_ms_total;
    uint32_t epd_energy_mj_total;
    uint16_t epd_full_count;
    uint16_t epd_partial_count;
    int16_t panel_temp_deci_c;
    uint8_t last_wake_reason;
};

RTC_DATA_ATTR PersistentCounters g_rtc_counters{};
std::atomic<uint32_t> g_ble_conn_delta_ms{0};
std::atomic<uint32_t> g_audio_pa_delta_ms{0};
std::atomic<int16_t> g_panel_temp_deci_c{kPanelTempUnknown};
bool g_boot_recorded = false;

uint32_t SaturatingAdd32(uint32_t base, uint32_t delta) {
    return delta > (std::numeric_limits<uint32_t>::max() - base)
        ? std::numeric_limits<uint32_t>::max()
        : (base + delta);
}

uint16_t SaturatingInc16(uint16_t base) {
    return base == std::numeric_limits<uint16_t>::max() ? base : static_cast<uint16_t>(base + 1U);
}

void EnsureInitialized() {
    if (g_rtc_counters.magic != kTelemetryMagic) {
        g_rtc_counters = {};
        g_rtc_counters.magic = kTelemetryMagic;
        g_rtc_counters.panel_temp_deci_c = kPanelTempUnknown;
        g_panel_temp_deci_c.store(kPanelTempUnknown, std::memory_order_release);
    } else if (g_panel_temp_deci_c.load(std::memory_order_acquire) == kPanelTempUnknown &&
               g_rtc_counters.panel_temp_deci_c != kPanelTempUnknown) {
        g_panel_temp_deci_c.store(g_rtc_counters.panel_temp_deci_c, std::memory_order_release);
    }
}

void FlushAtomicsToRtc() {
    const uint32_t ble_ms = g_ble_conn_delta_ms.exchange(0, std::memory_order_acq_rel);
    if (ble_ms != 0) {
        g_rtc_counters.ble_conn_ms_total = SaturatingAdd32(g_rtc_counters.ble_conn_ms_total, ble_ms);
    }
    const uint32_t audio_ms = g_audio_pa_delta_ms.exchange(0, std::memory_order_acq_rel);
    if (audio_ms != 0) {
        g_rtc_counters.audio_pa_ms_total = SaturatingAdd32(g_rtc_counters.audio_pa_ms_total, audio_ms);
    }
    const int16_t temp = g_panel_temp_deci_c.load(std::memory_order_acquire);
    if (temp != kPanelTempUnknown) {
        g_rtc_counters.panel_temp_deci_c = temp;
    }
}

}  // namespace

void RecordBootWake(WakeReason reason) {
    if (reason == WakeReason::PowerOn) {
        g_rtc_counters = {};
        g_rtc_counters.magic = kTelemetryMagic;
        g_rtc_counters.panel_temp_deci_c = kPanelTempUnknown;
        g_ble_conn_delta_ms.store(0, std::memory_order_release);
        g_audio_pa_delta_ms.store(0, std::memory_order_release);
        g_panel_temp_deci_c.store(kPanelTempUnknown, std::memory_order_release);
    } else {
        EnsureInitialized();
    }
    if (!g_boot_recorded) {
        g_rtc_counters.wake_count = SaturatingAdd32(g_rtc_counters.wake_count, 1);
        g_rtc_counters.last_wake_reason = static_cast<uint8_t>(reason);
        g_boot_recorded = true;
    }
}

void AddActiveMs(uint32_t delta_ms) {
    EnsureInitialized();
    FlushAtomicsToRtc();
    g_rtc_counters.active_ms_total = SaturatingAdd32(g_rtc_counters.active_ms_total, delta_ms);
}

void AddBleConnMs(uint32_t delta_ms) {
    if (delta_ms == 0) return;
    g_ble_conn_delta_ms.fetch_add(delta_ms, std::memory_order_acq_rel);
}

void AddAudioPaMs(uint32_t delta_ms) {
    if (delta_ms == 0) return;
    g_audio_pa_delta_ms.fetch_add(delta_ms, std::memory_order_acq_rel);
}

void RecordEpdRefresh(bool full, uint32_t energy_mj, int16_t panel_temp_deci_c) {
    EnsureInitialized();
    if (full) {
        g_rtc_counters.epd_full_count = SaturatingInc16(g_rtc_counters.epd_full_count);
    } else {
        g_rtc_counters.epd_partial_count = SaturatingInc16(g_rtc_counters.epd_partial_count);
    }
    g_rtc_counters.epd_energy_mj_total =
        SaturatingAdd32(g_rtc_counters.epd_energy_mj_total, energy_mj);
    if (panel_temp_deci_c != kPanelTempUnknown &&
        panel_temp_deci_c >= -400 && panel_temp_deci_c <= 850) {
        g_rtc_counters.panel_temp_deci_c = panel_temp_deci_c;
        g_panel_temp_deci_c.store(panel_temp_deci_c, std::memory_order_release);
    }
}

void ResetPowerTelemetryForTest() {
    g_rtc_counters = {};
    g_rtc_counters.magic = kTelemetryMagic;
    g_rtc_counters.panel_temp_deci_c = kPanelTempUnknown;
    g_ble_conn_delta_ms.store(0, std::memory_order_release);
    g_audio_pa_delta_ms.store(0, std::memory_order_release);
    g_panel_temp_deci_c.store(kPanelTempUnknown, std::memory_order_release);
    g_boot_recorded = false;
}

PowerTelemetrySnapshot ReadPowerTelemetry(uint32_t current_boot_active_ms) {
    EnsureInitialized();
    PowerTelemetrySnapshot out{};
    out.wake_count = g_rtc_counters.wake_count;
    out.active_ms_total = SaturatingAdd32(g_rtc_counters.active_ms_total, current_boot_active_ms);
    out.ble_conn_ms_total = SaturatingAdd32(
        g_rtc_counters.ble_conn_ms_total,
        g_ble_conn_delta_ms.load(std::memory_order_acquire));
    out.audio_pa_ms_total = SaturatingAdd32(
        g_rtc_counters.audio_pa_ms_total,
        g_audio_pa_delta_ms.load(std::memory_order_acquire));
    out.epd_energy_mj_total = g_rtc_counters.epd_energy_mj_total;
    out.epd_full_count = g_rtc_counters.epd_full_count;
    out.epd_partial_count = g_rtc_counters.epd_partial_count;
    const int16_t live_temp = g_panel_temp_deci_c.load(std::memory_order_acquire);
    out.panel_temp_deci_c =
        live_temp != kPanelTempUnknown ? live_temp : g_rtc_counters.panel_temp_deci_c;
    out.last_wake_reason = static_cast<WakeReason>(g_rtc_counters.last_wake_reason);
    return out;
}

}  // namespace note4::power
