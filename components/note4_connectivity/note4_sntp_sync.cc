#include "note4_sntp_sync.h"

#ifdef ESP_PLATFORM

#include <atomic>
#include <sys/time.h>

#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "note4_log_event.h"
#include "note4_wifi_credentials.h"
#include "note4_wifi_esp_driver.h"
#include "sdkconfig.h"

namespace note4::connectivity {
namespace {

constexpr char kTag[] = "sntp_sync";
constexpr int64_t kMinValidUnixMs = 1704067200000LL;  // 2024-01-01T00:00:00Z
constexpr uint32_t kPollIntervalMs = 50;
constexpr int64_t kFallbackSwitchUs = 4000000LL;

std::atomic<bool> g_sntp_waiting{false};
std::atomic<bool> g_sntp_synced{false};
std::atomic<int64_t> g_sntp_unix_ms{0};

void OnSntpTimeSync(struct timeval* tv) {
    if (!g_sntp_waiting.load(std::memory_order_acquire) || tv == nullptr) return;
    const int64_t unix_ms = static_cast<int64_t>(tv->tv_sec) * 1000LL +
                            static_cast<int64_t>(tv->tv_usec) / 1000LL;
    if (unix_ms >= kMinValidUnixMs) {
        g_sntp_unix_ms.store(unix_ms, std::memory_order_release);
        g_sntp_synced.store(true, std::memory_order_release);
    }
}

void StopSntp() {
    g_sntp_waiting.store(false, std::memory_order_release);
    esp_sntp_set_time_sync_notification_cb(nullptr);
    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }
}

void StartSntpServer(const char* primary, const char* secondary) {
    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    esp_sntp_set_time_sync_notification_cb(&OnSntpTimeSync);
    esp_sntp_setservername(0, primary);
#if CONFIG_LWIP_SNTP_MAX_SERVERS > 1
    if (secondary != nullptr) {
        esp_sntp_setservername(1, secondary);
    }
#else
    (void)secondary;
#endif
    esp_sntp_init();
}

}  // namespace

SntpSyncResult RunSntpSync(storage::StorageService* storage,
                           int64_t* out_unix_ms,
                           uint32_t budget_ms,
                           SntpCancelCallback should_cancel,
                           void* cancel_context) {
    if (out_unix_ms == nullptr) return SntpSyncResult::kUnavailable;
    *out_unix_ms = 0;
    if (storage == nullptr) return SntpSyncResult::kUnavailable;

    if (budget_ms == 0 || budget_ms > kSntpSyncBudgetMs) {
        budget_ms = kSntpSyncBudgetMs;
    }

    WifiCredentials credentials{};
    if (StoredWifiCredentials(storage).Load(&credentials) != WifiCredentialResult::kAvailable) {
        ClearWifiCredentials(&credentials);
        NOTE4_LOGI(kTag, "sntp_skipped", "reason=no_credentials");
        return SntpSyncResult::kNoCredentials;
    }

    EspWifiBackendDriver driver;
    const auto start = driver.StartStation(credentials);
    ClearWifiCredentials(&credentials);
    if (start != WifiDriverResult::kPending && start != WifiDriverResult::kReady) {
        driver.StopStation();
        NOTE4_LOGW(kTag, "sntp_wifi_start_failed", "result=%u", static_cast<unsigned>(start));
        return SntpSyncResult::kUnavailable;
    }

    struct Cleanup {
        EspWifiBackendDriver& driver;
        ~Cleanup() {
            StopSntp();
            driver.StopStation();
        }
    } cleanup{driver};

    const int64_t start_us = esp_timer_get_time();
    const int64_t deadline_us = start_us + static_cast<int64_t>(budget_ms) * 1000LL;
    const auto is_cancelled = [&]() {
        return should_cancel != nullptr && should_cancel(cancel_context);
    };
    const auto is_expired = [&]() {
        return esp_timer_get_time() >= deadline_us;
    };

    // Wait for Wi-Fi association.
    WifiDriverResult link = driver.PollAssociation();
    while (link == WifiDriverResult::kPending) {
        if (is_cancelled()) return SntpSyncResult::kCancelled;
        if (is_expired()) return SntpSyncResult::kTimeout;
        vTaskDelay(pdMS_TO_TICKS(kPollIntervalMs));
        link = driver.PollAssociation();
    }
    if (link != WifiDriverResult::kReady) {
        NOTE4_LOGW(kTag, "sntp_assoc_failed", "result=%u", static_cast<unsigned>(link));
        return SntpSyncResult::kConnectFailed;
    }

    // Wait for DHCP IPv4 address.
    link = driver.PollIp();
    while (link == WifiDriverResult::kPending) {
        if (is_cancelled()) return SntpSyncResult::kCancelled;
        if (is_expired()) return SntpSyncResult::kTimeout;
        vTaskDelay(pdMS_TO_TICKS(kPollIntervalMs));
        link = driver.PollIp();
    }
    if (link != WifiDriverResult::kReady) {
        NOTE4_LOGW(kTag, "sntp_ip_failed", "result=%u", static_cast<unsigned>(link));
        return SntpSyncResult::kConnectFailed;
    }

    // Query SNTP servers within the remaining budget.
    g_sntp_synced.store(false, std::memory_order_release);
    g_sntp_unix_ms.store(0, std::memory_order_release);
    g_sntp_waiting.store(true, std::memory_order_release);

    const int64_t sntp_start_us = esp_timer_get_time();
    StartSntpServer("pool.ntp.org", "ntp.aliyun.com");
    bool switched_fallback = false;

    while (true) {
        if (g_sntp_synced.load(std::memory_order_acquire)) {
            const int64_t unix_ms = g_sntp_unix_ms.load(std::memory_order_acquire);
            if (unix_ms >= kMinValidUnixMs) {
                *out_unix_ms = unix_ms;
                NOTE4_LOGI(kTag, "sntp_synced", "elapsed_ms=%lld",
                           static_cast<long long>((esp_timer_get_time() - start_us) / 1000));
                return SntpSyncResult::kSynced;
            }
        }
        if (esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            timeval tv{};
            if (gettimeofday(&tv, nullptr) == 0) {
                const int64_t unix_ms = static_cast<int64_t>(tv.tv_sec) * 1000LL +
                                        static_cast<int64_t>(tv.tv_usec) / 1000LL;
                if (unix_ms >= kMinValidUnixMs) {
                    *out_unix_ms = unix_ms;
                    NOTE4_LOGI(kTag, "sntp_synced", "elapsed_ms=%lld",
                               static_cast<long long>((esp_timer_get_time() - start_us) / 1000));
                    return SntpSyncResult::kSynced;
                }
            }
        }
        if (is_cancelled()) return SntpSyncResult::kCancelled;
        if (is_expired()) {
            NOTE4_LOGW(kTag, "sntp_timeout", "budget_ms=%lu",
                       static_cast<unsigned long>(budget_ms));
            return SntpSyncResult::kTimeout;
        }
#if CONFIG_LWIP_SNTP_MAX_SERVERS <= 1
        if (!switched_fallback && esp_timer_get_time() - sntp_start_us >= kFallbackSwitchUs) {
            switched_fallback = true;
            StartSntpServer("ntp.aliyun.com", nullptr);
        }
#else
        (void)sntp_start_us;
        (void)switched_fallback;
#endif
        vTaskDelay(pdMS_TO_TICKS(kPollIntervalMs));
    }
}

}  // namespace note4::connectivity

#else

namespace note4::connectivity {
namespace {
SntpSyncResult g_host_stub_result = SntpSyncResult::kNoCredentials;
int64_t g_host_stub_unix_ms = 0;
}  // namespace

void SetHostSntpStubResult(SntpSyncResult result, int64_t unix_ms) {
    g_host_stub_result = result;
    g_host_stub_unix_ms = unix_ms;
}

SntpSyncResult RunSntpSync(storage::StorageService* storage,
                           int64_t* out_unix_ms,
                           uint32_t budget_ms,
                           SntpCancelCallback should_cancel,
                           void* cancel_context) {
    (void)budget_ms;
    if (out_unix_ms == nullptr) return SntpSyncResult::kUnavailable;
    *out_unix_ms = 0;
    if (storage == nullptr) return SntpSyncResult::kUnavailable;
    if (should_cancel != nullptr && should_cancel(cancel_context)) {
        return SntpSyncResult::kCancelled;
    }
    if (g_host_stub_result == SntpSyncResult::kSynced) {
        *out_unix_ms = g_host_stub_unix_ms;
    }
    return g_host_stub_result;
}

}  // namespace note4::connectivity

#endif
