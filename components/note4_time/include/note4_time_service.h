#pragma once

#include <cstdint>

#include "esp_err.h"
#include "note4_calendar.h"
#include "note4_time_sync.h"

class Note4Board;
namespace note4::storage { class StorageService; }

namespace note4::time {

inline constexpr char kRtcUtcOffsetKey[] = "rtc_utc_offset";

struct RtcTimerStatus {
    bool interrupt_active = false;
    bool flag_set = false;
};

enum class ClockSource : uint8_t { Rtc, System, Uptime };

struct ClockSnapshot {
    DateTime value{};
    ClockSource source = ClockSource::Uptime;
};

struct ClockStatus {
    int32_t utc_offset_seconds = 0;
    bool utc_offset_known = false;
    bool rtc_persisted = false;
    bool persistence_pending = false;
    esp_err_t last_error = ESP_OK;
};

class TimeService {
public:
    static esp_err_t Attach(Note4Board& board, TimeService** out_service);
    ~TimeService();

    TimeService(const TimeService&) = delete;
    TimeService& operator=(const TimeService&) = delete;

    // The platform owner initializes before connectivity/TLS and polls on its
    // foreground loop. An unset or absent RTC is a recoverable startup result.
    esp_err_t Initialize(storage::StorageService& storage);
    void Poll();
    int64_t MonotonicMicroseconds() const;
    // No I2C or storage work occurs during rendering. Legacy local RTC time
    // without a known offset may be displayed, but cannot initialize UTC/TLS.
    ClockSnapshot Now() const;
    ClockStatus Status() const { return status_; }
    SyncStatus Synchronization() const { return sync_; }
    int64_t UnixSeconds() const;
    // Automatic sources preserve timezone unless they explicitly carry one.
    // Only the foreground owner applies a copied, already authorized sample.
    SyncResult ApplySample(const TimeSample& sample);
    // ESP_OK means UTC was set for this boot. Status reports RTC persistence
    // separately; failed saves are retried by Poll() and must not be shown as
    // durable. Only the foreground owner may calibrate, initialize or poll.
    esp_err_t SetLocalTime(const DateTime& value, int32_t utc_offset_seconds);
    esp_err_t SetUnixTime(int64_t unix_milliseconds, int32_t utc_offset_seconds);
    // Applies an SNTP UTC timestamp using the stored NVS UTC offset if known,
    // otherwise falling back to kDefaultUtcOffsetSeconds (UTC+8). Updates the
    // system clock, PCF8563 RTC, and persisted NVS offset.
    esp_err_t ApplySntpTime(int64_t unix_ms);
    bool RtcAvailable() const;
    esp_err_t ReadRtc(DateTime* value);
    esp_err_t StartRtcCountdown(uint8_t seconds);
    esp_err_t ReadRtcTimerStatus(RtcTimerStatus* status);
    esp_err_t StopRtcCountdown();
    esp_err_t ClearRtcTimerFlag();

private:
    explicit TimeService(Note4Board& board) : board_(&board) {}
    esp_err_t Restore();
    esp_err_t Persist();
    esp_err_t Calibrate(int64_t unix_milliseconds, int32_t utc_offset_seconds, bool offset_known);
    Note4Board* board_;
    storage::StorageService* storage_ = nullptr;
    ClockStatus status_{};
    SyncStatus sync_{};
    ClockSource system_source_ = ClockSource::System;
    int64_t local_rtc_seconds_ = 0;
    int64_t local_rtc_sample_us_ = 0;
    int64_t next_retry_us_ = 0;
    int32_t stored_offset_seconds_ = 0;
    bool stored_offset_known_ = false;
};

}  // namespace note4::time
