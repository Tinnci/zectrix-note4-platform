#include "note4_quick_inspector.h"

#include <algorithm>

#include "note4_navigation.h"

namespace note4::app {

void QuickInspectorController::Open() {
    open_ = true;
    selected_ = static_cast<std::size_t>(QuickAction::SyncNow);
    scrolling_logs_ = false;
    filter_ = QuickLogFilter::All;
    scroll_from_bottom_ = 0;
}

void QuickInspectorController::Close() {
    open_ = false;
    scrolling_logs_ = false;
    scroll_from_bottom_ = 0;
}

void QuickInspectorController::ClampScroll(std::size_t total_logs) {
    const std::size_t max_scroll =
        total_logs > kVisibleLogLines ? total_logs - kVisibleLogLines : 0;
    if (scroll_from_bottom_ > max_scroll) {
        scroll_from_bottom_ = max_scroll;
    }
}

QuickInspectorDecision QuickInspectorController::Handle(
    const sdk::InputEvent& input, std::size_t total_logs) {
    if (!open_) return QuickInspectorDecision::None;
    const auto nav = MapNavigation(input);
    if (nav == Navigation::Shutdown) {
        return QuickInspectorDecision::Shutdown;
    }
    if (nav == Navigation::QuickPanel) {
        Close();
        return QuickInspectorDecision::Close;
    }
    if (scrolling_logs_) {
        if (nav == Navigation::Back) {
            scrolling_logs_ = false;
            return QuickInspectorDecision::RenderFast;
        }
        if (nav == Navigation::Previous) {
            const std::size_t max_scroll =
                total_logs > kVisibleLogLines ? total_logs - kVisibleLogLines : 0;
            const std::size_t next = std::min(max_scroll, scroll_from_bottom_ + 3);
            if (next != scroll_from_bottom_) {
                scroll_from_bottom_ = next;
                return QuickInspectorDecision::RenderFast;
            }
            return QuickInspectorDecision::None;
        }
        if (nav == Navigation::Next) {
            const std::size_t next = scroll_from_bottom_ > 3 ? scroll_from_bottom_ - 3 : 0;
            if (next != scroll_from_bottom_) {
                scroll_from_bottom_ = next;
                return QuickInspectorDecision::RenderFast;
            }
            return QuickInspectorDecision::None;
        }
        if (nav == Navigation::Confirm) {
            filter_ = static_cast<QuickLogFilter>(
                (static_cast<uint8_t>(filter_) + 1) % 3);
            scroll_from_bottom_ = 0;
            return QuickInspectorDecision::RenderFast;
        }
        return QuickInspectorDecision::None;
    }

    if (nav == Navigation::Back) {
        Close();
        return QuickInspectorDecision::Close;
    }
    if (nav == Navigation::Previous || nav == Navigation::Next) {
        selected_ = MoveSelection(selected_, kActionCount, nav);
        return QuickInspectorDecision::RenderFast;
    }
    if (nav == Navigation::Confirm) {
        switch (selected_action()) {
            case QuickAction::SyncNow:
                return QuickInspectorDecision::SyncNow;
            case QuickAction::ToggleMute:
                return QuickInspectorDecision::ToggleMute;
            case QuickAction::FullRefresh:
                return QuickInspectorDecision::FullRefresh;
            case QuickAction::OpenApps:
                Close();
                return QuickInspectorDecision::OpenApps;
            case QuickAction::LogPane:
                scrolling_logs_ = true;
                ClampScroll(total_logs);
                return QuickInspectorDecision::RenderFast;
        }
    }
    return QuickInspectorDecision::None;
}

}  // namespace note4::app
