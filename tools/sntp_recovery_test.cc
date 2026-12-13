#include "note4_sntp_sync.h"
#include "note4_storage_service.h"

#include <cassert>

namespace note4::storage {
struct StorageService::Impl {};
esp_err_t StorageService::Create(StorageService** output) {
    *output = new StorageService(nullptr);
    return ESP_OK;
}
StorageService::~StorageService() = default;
}  // namespace note4::storage

namespace {

using note4::connectivity::IsLowBatteryPowerOff;
using note4::connectivity::kRecoveryRetryWakeDelayUs;
using note4::connectivity::RecoveryWakeDelayUs;
using note4::connectivity::RunSntpSync;
using note4::connectivity::SetHostSntpStubResult;
using note4::connectivity::ShouldRunRecoverySync;
using note4::connectivity::SntpSyncResult;
using note4::power::PowerSnapshot;

void TestLowBatteryDetection() {
    PowerSnapshot p{};
    assert(!IsLowBatteryPowerOff(p));

    p.battery_valid = true;
    p.battery_percent = 5;
    p.external_power_present = false;
    assert(IsLowBatteryPowerOff(p));

    p.battery_percent = 0;
    assert(IsLowBatteryPowerOff(p));

    p.external_power_present = true;
    assert(!IsLowBatteryPowerOff(p));

    p.external_power_present = false;
    p.battery_percent = 6;
    assert(!IsLowBatteryPowerOff(p));
}

void TestRecoverySyncPolicy() {
    PowerSnapshot p{};
    p.battery_valid = true;
    p.battery_percent = 100;
    p.external_power_present = true;

    // Healthy clock and no low_batt_rec flag -> never trigger recovery.
    assert(!ShouldRunRecoverySync(p, /*clock_valid=*/true, /*low_batt_flag=*/false));

    // Invalid clock on battery below 20% without external power -> blocked.
    p.external_power_present = false;
    p.battery_percent = 5;
    assert(!ShouldRunRecoverySync(p, false, true));
    p.battery_percent = 19;
    assert(!ShouldRunRecoverySync(p, false, false));
    assert(!ShouldRunRecoverySync(p, true, true));

    // Recharged to 20% on battery -> allowed for invalid clock or low_batt_flag.
    p.battery_percent = 20;
    assert(ShouldRunRecoverySync(p, false, false));
    assert(ShouldRunRecoverySync(p, true, true));
    assert(ShouldRunRecoverySync(p, false, true));
    assert(!ShouldRunRecoverySync(p, true, false));

    // External power (USB-C plugged in) -> allowed even if battery <= 5% or absent.
    p.external_power_present = true;
    p.battery_percent = 2;
    assert(ShouldRunRecoverySync(p, false, true));
    assert(ShouldRunRecoverySync(p, true, true));
    p.battery_absent = true;
    assert(ShouldRunRecoverySync(p, false, false));

    // Battery absent without external power -> blocked.
    p.external_power_present = false;
    p.battery_percent = 80;
    assert(!ShouldRunRecoverySync(p, false, true));
}

void TestInvalidClockWakeScheduling() {
    const uint64_t six_hours = 6ULL * 3600 * 1000000ULL;
    const uint64_t five_min = 5ULL * 60 * 1000000ULL;

    // Critically low battery always returns 0 (safe power-off).
    PowerSnapshot low{};
    low.battery_valid = true;
    low.battery_percent = 4;
    low.external_power_present = false;
    assert(RecoveryWakeDelayUs(low, false, true, six_hours) == 0);

    // Deadlock break: invalid clock + sufficient power + 0 scheduled delay -> 15 min retry.
    PowerSnapshot ok{};
    ok.battery_valid = true;
    ok.battery_percent = 50;
    ok.external_power_present = false;
    assert(RecoveryWakeDelayUs(ok, false, false, 0) == kRecoveryRetryWakeDelayUs);
    assert(RecoveryWakeDelayUs(ok, false, false, six_hours) == kRecoveryRetryWakeDelayUs);
    assert(RecoveryWakeDelayUs(ok, false, false, five_min) == five_min);

    // Post-charge recovery pending with valid clock also schedules bounded wake.
    assert(RecoveryWakeDelayUs(ok, true, true, 0) == kRecoveryRetryWakeDelayUs);

    // Valid clock with no pending recovery preserves scheduled delay.
    assert(RecoveryWakeDelayUs(ok, true, false, 0) == 0);
    assert(RecoveryWakeDelayUs(ok, true, false, six_hours) == six_hours);

    // Insufficient battery (10%, no external power) does not force a wake loop.
    PowerSnapshot mid_low{};
    mid_low.battery_valid = true;
    mid_low.battery_percent = 10;
    mid_low.external_power_present = false;
    assert(RecoveryWakeDelayUs(mid_low, false, true, 0) == 0);

    // External power breaks deadlock even at low battery.
    mid_low.external_power_present = true;
    assert(RecoveryWakeDelayUs(mid_low, false, true, 0) == kRecoveryRetryWakeDelayUs);
}

void TestHostSntpStub() {
    note4::storage::StorageService* storage = nullptr;
    assert(note4::storage::StorageService::Create(&storage) == ESP_OK);

    int64_t unix_ms = 123;
    assert(RunSntpSync(nullptr, &unix_ms) == SntpSyncResult::kUnavailable && unix_ms == 0);
    assert(RunSntpSync(storage, nullptr) == SntpSyncResult::kUnavailable);

    SetHostSntpStubResult(SntpSyncResult::kNoCredentials, 0);
    assert(RunSntpSync(storage, &unix_ms) == SntpSyncResult::kNoCredentials && unix_ms == 0);

    SetHostSntpStubResult(SntpSyncResult::kSynced, 1709179200000LL);
    assert(RunSntpSync(storage, &unix_ms) == SntpSyncResult::kSynced && unix_ms == 1709179200000LL);

    bool cancelled = true;
    const auto cancel_cb = [](void* ctx) -> bool { return *static_cast<bool*>(ctx); };
    assert(RunSntpSync(storage, &unix_ms, 12000, cancel_cb, &cancelled) == SntpSyncResult::kCancelled);
    assert(unix_ms == 0);

    delete storage;
}

}  // namespace

int main() {
    TestLowBatteryDetection();
    TestRecoverySyncPolicy();
    TestInvalidClockWakeScheduling();
    TestHostSntpStub();
    return 0;
}
