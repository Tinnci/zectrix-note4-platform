#include "ui_engine.h"

#include <cstdio>

#include "note4_locale.h"
#include "note4_quick_inspector.h"
#include "ui_flex.h"
#include "ui_widgets.h"

using note4::i18n::Text;
using note4::i18n::Tr;

namespace {

const char* FilterLabel(note4::app::QuickLogFilter filter) {
    switch (filter) {
        case note4::app::QuickLogFilter::Sync: return Tr(Text::FilterSync);
        case note4::app::QuickLogFilter::WarnErr: return Tr(Text::FilterWarnErr);
        default: return Tr(Text::FilterAll);
    }
}

void FormatAge(uint32_t age_s, bool valid, char* out, std::size_t out_size) {
    if (!valid) {
        std::snprintf(out, out_size, "--");
        return;
    }
    if (age_s < 60) {
        std::snprintf(out, out_size, "%lus", static_cast<unsigned long>(age_s));
    } else if (age_s < 3600) {
        std::snprintf(out, out_size, "%lum", static_cast<unsigned long>(age_s / 60));
    } else {
        std::snprintf(out, out_size, "%luh", static_cast<unsigned long>(age_s / 3600));
    }
}

}  // namespace

esp_err_t UiEngine::ShowQuickInspector(const note4::app::QuickInspectorController& controller,
                                       const note4::app::QuickInspectorSnapshot& snap,
                                       bool full_refresh) {
    if (display_ == nullptr) return ESP_ERR_INVALID_STATE;
    const bool portrait = display_->portrait();
    const bool previous_portrait = canvas_.portrait();
    gray_frame_.reset();
    UseCanvasMode(portrait);
    struct RestoreCanvas {
        UiEngine& ui;
        bool previous;
        ~RestoreCanvas() { ui.UseCanvasMode(previous); }
    } restore{*this, previous_portrait};

    canvas_.ResetClip();
    canvas_.Clear();

    const note4::ui::Rect screen{0, 0, canvas_.width(), canvas_.height()};
    const note4::ui::Rect outer = screen.Inset(10, 8);
    const auto rows = note4::ui::FlexLayout::Column(outer, 6, {
        note4::ui::FlexItem::Fixed(30),   // Top 4-pill quick action strip
        note4::ui::FlexItem::Fixed(66),   // 2-column BLE v2 & power telemetry card
        note4::ui::FlexItem::Weight(1),   // Scrollable live LogBuffer tail
        note4::ui::FlexItem::Fixed(18),   // Footer hint / transient toast
    });

    // 1. Top 4-pill horizontal quick action bar.
    const bool in_bar = !controller.scrolling_logs();
    const note4::ui::widgets::PillSpec pills[4] = {
        {Tr(Text::QuickSyncNow),
         in_bar && controller.selected_action() == note4::app::QuickAction::SyncNow,
         snap.ble_connected},
        {Tr(snap.audio_muted ? Text::QuickUnmute : Text::QuickMute),
         in_bar && controller.selected_action() == note4::app::QuickAction::ToggleMute,
         snap.audio_muted},
        {Tr(Text::QuickClean),
         in_bar && controller.selected_action() == note4::app::QuickAction::FullRefresh,
         false},
        {Tr(Text::QuickApps),
         in_bar && controller.selected_action() == note4::app::QuickAction::OpenApps,
         false},
    };
    note4::ui::widgets::DrawActionPillBar(canvas_, rows.At(0), pills, 4, 6);

    // 2. Compact 2-column N4-HAB v2 + Power Telemetry Card.
    char left1[64]{}, left2[64]{}, left3[72]{};
    char right1[64]{}, right2[64]{}, right3[64]{};

    if (snap.ble_state_label[0] != '\0') {
        std::snprintf(left1, sizeof(left1), "%s", snap.ble_state_label.data());
    } else if (snap.ble_connected) {
        std::snprintf(left1, sizeof(left1), "%s", Tr(Text::HaConnected));
    } else if (snap.ble_advertising) {
        std::snprintf(left1, sizeof(left1), "%s",
                      Tr(snap.hub_psk_provisioned ? Text::HaAdvertising : Text::HaNotProvisioned));
    } else {
        std::snprintf(left1, sizeof(left1), "%s", Tr(Text::HaStopped));
    }

    char age_buf[12]{};
    FormatAge(snap.last_sync_age_s, snap.has_last_sync, age_buf, sizeof(age_buf));
    if (snap.ble_rssi_dbm != 0) {
        std::snprintf(left2, sizeof(left2), "MTU %u  %ddBm  %s",
                      static_cast<unsigned>(snap.ble_mtu ? snap.ble_mtu : 23),
                      static_cast<int>(snap.ble_rssi_dbm), age_buf);
    } else {
        std::snprintf(left2, sizeof(left2), "MTU %u  Sync %s",
                      static_cast<unsigned>(snap.ble_mtu ? snap.ble_mtu : 23), age_buf);
    }
    if (snap.rev_card > 0) {
        std::snprintf(left3, sizeof(left3), "W:%lu T:%lu A:%lu P:%lu C:%lu",
                      static_cast<unsigned long>(snap.rev_weather),
                      static_cast<unsigned long>(snap.rev_todo),
                      static_cast<unsigned long>(snap.rev_alert),
                      static_cast<unsigned long>(snap.rev_pill),
                      static_cast<unsigned long>(snap.rev_card));
    } else {
        std::snprintf(left3, sizeof(left3), "W:%lu T:%lu A:%lu P:%lu",
                      static_cast<unsigned long>(snap.rev_weather),
                      static_cast<unsigned long>(snap.rev_todo),
                      static_cast<unsigned long>(snap.rev_alert),
                      static_cast<unsigned long>(snap.rev_pill));
    }

    if (snap.battery_valid) {
        if (snap.panel_temp_deci_c > -30000) {
            const int temp_c = (snap.panel_temp_deci_c >= 0
                                    ? (snap.panel_temp_deci_c + 5)
                                    : (snap.panel_temp_deci_c - 5)) / 10;
            std::snprintf(right1, sizeof(right1), "%u.%02uV %u%%%s %dC",
                          static_cast<unsigned>(snap.battery_mv / 1000),
                          static_cast<unsigned>((snap.battery_mv % 1000) / 10),
                          static_cast<unsigned>(snap.battery_percent),
                          snap.charging ? "+" : "", temp_c);
        } else {
            std::snprintf(right1, sizeof(right1), "%u.%02uV %u%%%s",
                          static_cast<unsigned>(snap.battery_mv / 1000),
                          static_cast<unsigned>((snap.battery_mv % 1000) / 10),
                          static_cast<unsigned>(snap.battery_percent),
                          snap.charging ? "+" : "");
        }
    } else {
        std::snprintf(right1, sizeof(right1), "PWR --");
    }
    std::snprintf(right2, sizeof(right2), "%lumJ  Heap %luK",
                  static_cast<unsigned long>(snap.daily_energy_mj),
                  static_cast<unsigned long>(snap.free_heap_kb));
    std::snprintf(right3, sizeof(right3), "EPD P:%lu F:%lu  W:%lu",
                  static_cast<unsigned long>(snap.epd_partial_count),
                  static_cast<unsigned long>(snap.epd_full_count),
                  static_cast<unsigned long>(snap.wake_count));

    note4::ui::widgets::DrawMetricCard(canvas_, rows.At(1),
                                       {left1, left2, left3},
                                       {right1, right2, right3});

    // 3. Live non-destructive LogBuffer tail viewer.
    note4::ui::widgets::LogTailSpec log_spec{};
    log_spec.title = Tr(Text::QuickLogsTitle);
    log_spec.filter_label = FilterLabel(controller.log_filter());
    log_spec.empty_text = Tr(Text::QuickLogsEmpty);
    log_spec.logs = snap.logs.data();
    log_spec.log_count = snap.log_count;
    log_spec.scroll_from_bottom = controller.scroll_from_bottom();
    log_spec.visible_lines = portrait ? 8 : note4::app::QuickInspectorController::kVisibleLogLines;
    log_spec.focused = in_bar && controller.selected_action() == note4::app::QuickAction::LogPane;
    log_spec.scrolling = controller.scrolling_logs();
    log_spec.dropped = snap.dropped_logs;
    note4::ui::widgets::DrawLogTailView(canvas_, rows.At(2), log_spec);

    // 4. Footer hint or transient toast confirmation.
    const note4::ui::Rect footer = rows.At(3);
    if (snap.toast[0] != '\0') {
        note4::ui::widgets::DrawToastPill(canvas_, footer, snap.toast.data());
    } else {
        const char* hint = Tr(controller.scrolling_logs()
                                  ? Text::QuickFooterScroll
                                  : Text::QuickFooterNav);
        const int hw = std::min(canvas_.UiTextWidth(hint, Canvas::UiFace::Micro), footer.width);
        canvas_.UiText(footer.x + (footer.width - hw) / 2, footer.y + 1,
                       hint, footer.width, Canvas::UiFace::Micro, false);
    }

    sleep_surface_ = true;  // Full-bleed overlay; suppress legacy top bar compositing.
    const auto intent = full_refresh
        ? note4::display::DisplayIntent::FullClean
        : note4::display::DisplayIntent::Auto;
    return portrait
        ? display_->PresentPortrait1Bpp(intent, canvas_.data(), canvas_.size())
        : display_->Present1Bpp(intent, canvas_.data(), canvas_.size());
}
