#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "note4/sdk/input.h"
#include "note4_log.h"

namespace note4::app {

enum class QuickAction : uint8_t {
    SyncNow = 0,
    ToggleMute = 1,
    FullRefresh = 2,
    OpenApps = 3,
    LogPane = 4,
};

enum class QuickLogFilter : uint8_t {
    All = 0,
    Sync = 1,
    WarnErr = 2,
};

enum class QuickInspectorDecision : uint8_t {
    None = 0,
    RenderFast,
    RenderQuality,
    SyncNow,
    ToggleMute,
    FullRefresh,
    OpenApps,
    Close,
    Shutdown,
};

struct QuickInspectorSnapshot {
    static constexpr std::size_t kMaxLogs = 32;

    // BLE / Home Assistant N4-HAB v2 link telemetry
    bool ble_connected = false;
    bool ble_advertising = false;
    bool hub_psk_provisioned = false;
    bool peer_authorized = false;
    bool sync_converged = false;
    uint16_t ble_mtu = 0;
    int8_t ble_rssi_dbm = 0;  // 0 = unavailable
    uint32_t last_sync_age_s = 0;
    bool has_last_sync = false;
    std::array<char, 28> ble_state_label{};

    // Synced durable state revisions
    uint32_t rev_weather = 0;
    uint32_t rev_todo = 0;
    uint32_t rev_alert = 0;
    uint32_t rev_pill = 0;
    uint32_t rev_card = 0;

    // Power / thermal / display / heap telemetry
    uint16_t battery_mv = 0;
    uint8_t battery_percent = 0;
    bool battery_valid = false;
    bool charging = false;
    int16_t panel_temp_deci_c = -32768;  // -32768 = unavailable
    uint32_t daily_energy_mj = 0;
    uint32_t free_heap_kb = 0;
    uint32_t epd_partial_count = 0;
    uint32_t epd_full_count = 0;
    uint32_t wake_count = 0;
    bool audio_muted = false;
    bool quiet_hours_active = false;

    // Optional transient action confirmation message
    std::array<char, 48> toast{};

    // Non-destructive ring buffer log snapshot (oldest..newest)
    std::array<note4::log::LogPreview, kMaxLogs> logs{};
    std::size_t log_count = 0;
    uint32_t dropped_logs = 0;
    uint64_t latest_log_seq = 0;
};

class QuickInspectorController {
public:
    static constexpr std::size_t kActionCount = 5;
    static constexpr std::size_t kVisibleLogLines = 5;

    void Open();
    void Close();
    bool is_open() const { return open_; }

    QuickInspectorDecision Handle(const sdk::InputEvent& input, std::size_t total_logs);
    void ClampScroll(std::size_t total_logs);

    QuickAction selected_action() const { return static_cast<QuickAction>(selected_); }
    std::size_t selected_index() const { return selected_; }
    bool scrolling_logs() const { return scrolling_logs_; }
    QuickLogFilter log_filter() const { return filter_; }
    // Number of lines scrolled UP from the newest bottom record (0 = pinned to newest).
    std::size_t scroll_from_bottom() const { return scroll_from_bottom_; }

private:
    bool open_ = false;
    std::size_t selected_ = 0;
    bool scrolling_logs_ = false;
    QuickLogFilter filter_ = QuickLogFilter::All;
    std::size_t scroll_from_bottom_ = 0;
};

}  // namespace note4::app
