#pragma once

#include <cstdint>

#include "note4_power_service.h"

namespace note4::storage { class StorageService; }

namespace note4::connectivity {

inline constexpr char kLowBatteryRecoveryKey[] = "low_batt_rec";
inline constexpr uint8_t kLowBatteryPowerOffPercent = 5;
inline constexpr uint8_t kRecoveryMinBatteryPercent = 20;
inline constexpr uint32_t kRecoveryBleWindowMs = 20000;
inline constexpr uint32_t kRecoveryBlePostSyncGraceMs = 1500;
inline constexpr uint32_t kSntpSyncBudgetMs = 12000;
inline constexpr uint64_t kRecoveryRetryWakeDelayUs = 15ULL * 60 * 1000000ULL;

enum class SntpSyncResult : uint8_t {
    kSynced = 0,
    kNoCredentials,
    kConnectFailed,
    kTimeout,
    kCancelled,
    kUnavailable,
};

using SntpCancelCallback = bool (*)(void* context);

// Returns true when battery is critically low without external power and the
// device must persist low_batt_rec = 1 before shutting down.
inline bool IsLowBatteryPowerOff(const power::PowerSnapshot& power) {
    return power.battery_valid && !power.external_power_present &&
           power.battery_percent <= kLowBatteryPowerOffPercent;
}

// Policy helper: returns true when the device needs clock or post-charge
// recovery AND has sufficient power (external power or battery >= 20%).
inline bool ShouldRunRecoverySync(const power::PowerSnapshot& power,
                                  bool clock_valid,
                                  bool low_batt_flag) {
    if (clock_valid && !low_batt_flag) return false;
    return power.external_power_present ||
           (power.battery_valid && !power.battery_absent &&
            power.battery_percent >= kRecoveryMinBatteryPercent);
}

// Breaks the utc_offset_known / invalid-clock wake deadlock: when the clock is
// invalid (or post-charge recovery is pending) and power permits recovery,
// ensures a bounded wake delay is scheduled instead of sleeping indefinitely.
inline uint64_t RecoveryWakeDelayUs(const power::PowerSnapshot& power,
                                    bool clock_valid,
                                    bool low_batt_flag,
                                    uint64_t scheduled_delay_us) {
    if (IsLowBatteryPowerOff(power)) return 0;
    if (!ShouldRunRecoverySync(power, clock_valid, low_batt_flag)) {
        return scheduled_delay_us;
    }
    if (scheduled_delay_us == 0 || scheduled_delay_us > kRecoveryRetryWakeDelayUs) {
        return kRecoveryRetryWakeDelayUs;
    }
    return scheduled_delay_us;
}

// Bounded Wi-Fi STA + SNTP failsafe sync. Connects briefly to saved STA
// credentials (if present), queries pool.ntp.org / ntp.aliyun.com within
// budget_ms (hard capped at 12000 ms), returns unix_ms on sync, and
// immediately tears down SNTP + Wi-Fi. Under host builds (!ESP_PLATFORM),
// acts as a clean testable stub.
SntpSyncResult RunSntpSync(storage::StorageService* storage,
                           int64_t* out_unix_ms,
                           uint32_t budget_ms = kSntpSyncBudgetMs,
                           SntpCancelCallback should_cancel = nullptr,
                           void* cancel_context = nullptr);

#ifndef ESP_PLATFORM
void SetHostSntpStubResult(SntpSyncResult result, int64_t unix_ms);
#endif

}  // namespace note4::connectivity
