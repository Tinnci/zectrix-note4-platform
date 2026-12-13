#include "note4_power_service.h"
#include "note4_power_telemetry.h"

#include <cstdlib>
#include <new>

#include "esp_attr.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "note4_board.h"
#include "note4_log_event.h"

namespace note4::power {
namespace { RTC_DATA_ATTR bool scheduled_sleep = false; }

esp_err_t PowerService::Attach(Note4Board& board, PowerService** out_service) {
    if (out_service == nullptr) return ESP_ERR_INVALID_ARG;
    auto* created = new (std::nothrow) PowerService(board);
    if (created == nullptr) return ESP_ERR_NO_MEM;
    RecordBootWake(created->GetWakeReason());
    *out_service = created;
    return ESP_OK;
}

PowerService::~PowerService() = default;

PowerSnapshot PowerService::ReadSnapshot() const {
    PowerSnapshot snapshot;
    if (board_ == nullptr) return snapshot;
    const Note4PowerSnapshot board_snapshot =
        board_->ReadPowerSnapshot();
    snapshot.battery_valid = board_snapshot.battery_valid;
    snapshot.battery_mv = board_snapshot.battery_mv;
    snapshot.battery_percent = board_snapshot.battery_percent;
    snapshot.external_power_present = board_snapshot.charge.power_present;
    snapshot.charging = board_snapshot.charge.charging;
    snapshot.charge_full = board_snapshot.charge.full;
    snapshot.charge_fault = board_snapshot.charge.fault;
    snapshot.battery_absent = board_snapshot.charge.no_battery;
    cached_ = snapshot;
    sampled_us_ = esp_timer_get_time();
    return snapshot;
}

WakeReason PowerService::GetWakeReason() const {
    const uint32_t causes = esp_sleep_get_wakeup_causes();
    if (causes == 0U || (causes & (1U << ESP_SLEEP_WAKEUP_UNDEFINED)) != 0U) {
        return WakeReason::PowerOn;
    }
    if ((causes & ((1U << ESP_SLEEP_WAKEUP_EXT0) | (1U << ESP_SLEEP_WAKEUP_EXT1))) != 0U) {
        return WakeReason::ExternalPin;
    }
    if ((causes & (1U << ESP_SLEEP_WAKEUP_TIMER)) != 0U) return WakeReason::Timer;
    if ((causes & (1U << ESP_SLEEP_WAKEUP_TOUCHPAD)) != 0U) return WakeReason::Touch;
    if ((causes & (1U << ESP_SLEEP_WAKEUP_ULP)) != 0U) return WakeReason::ULP;
    return WakeReason::Other;
}

bool PowerService::IsScheduledWake() const {
    return scheduled_sleep && GetWakeReason() == WakeReason::Timer;
}

[[noreturn]] void PowerService::Shutdown(void (*ready)(void*), void* context, uint64_t wake_after_us) {
    scheduled_sleep = false;
    bool button_ready = false;
    if (board_ != nullptr) {
        board_->ShutdownPeripherals();
        board_->SetPowerLed(false);
        board_->SetAudioPower(false);
        vTaskDelay(pdMS_TO_TICKS(100));
        const auto wake = board_->PreparePowerButtonWake();
        button_ready = wake == ESP_OK;
        if (wake != ESP_OK)
            NOTE4_LOGW("power", "button_wake_failed", "error=%s",
                       note4::log::Token(esp_err_to_name(wake)).c_str());
    }
    if (ready != nullptr) ready(context);
    if (wake_after_us != 0 && button_ready) {
        const auto timer = esp_sleep_enable_timer_wakeup(wake_after_us);
        scheduled_sleep = timer == ESP_OK;
        if (!scheduled_sleep)
            NOTE4_LOGW("power", "timer_wake_failed", "error=%s",
                       note4::log::Token(esp_err_to_name(timer)).c_str());
    }
    if (board_ != nullptr && !scheduled_sleep) {
        board_->CutBatteryPower();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    const int64_t boot_us = esp_timer_get_time();
    if (boot_us > 0) {
        AddActiveMs(static_cast<uint32_t>(boot_us / 1000));
    }
    esp_deep_sleep_start();
    abort();
}

}  // namespace note4::power
