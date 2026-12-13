#pragma once

#include <cstdint>

#include "note4_power_service.h"

namespace note4::power {

inline constexpr int16_t kPanelTempUnknown = -32768;

struct PowerTelemetrySnapshot {
    uint32_t wake_count = 0;
    uint32_t active_ms_total = 0;
    uint32_t ble_conn_ms_total = 0;
    uint32_t audio_pa_ms_total = 0;
    uint32_t epd_energy_mj_total = 0;
    uint16_t epd_full_count = 0;
    uint16_t epd_partial_count = 0;
    int16_t panel_temp_deci_c = kPanelTempUnknown;
    WakeReason last_wake_reason = WakeReason::Unknown;
};

// Persisted in RTC slow memory across deep sleep (zero NVS flash wear).
void RecordBootWake(WakeReason reason);
void AddActiveMs(uint32_t delta_ms);
void AddBleConnMs(uint32_t delta_ms);
void AddAudioPaMs(uint32_t delta_ms);
void RecordEpdRefresh(bool full, uint32_t energy_mj, int16_t panel_temp_deci_c);
void ResetPowerTelemetryForTest();
PowerTelemetrySnapshot ReadPowerTelemetry(uint32_t current_boot_active_ms = 0);

}  // namespace note4::power
