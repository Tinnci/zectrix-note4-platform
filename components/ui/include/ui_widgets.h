#pragma once

#include <cstddef>
#include <cstdint>

#include "canvas.h"
#include "note4_log.h"
#include "ui_flex.h"

namespace note4::ui::widgets {

// Crisp 1-pixel chamfered rounded box primitives optimized for 120-PPI 1bpp E-Ink.
void DrawRoundedRect(Canvas& canvas, Rect r, bool black = true);
void FillRoundedRect(Canvas& canvas, Rect r, bool black = true);

struct PillSpec {
    const char* label = nullptr;
    bool focused = false;
    bool active_indicator = false;
};

// Horizontal focusable action pill bar backed by FlexLayout::Row.
void DrawActionPillBar(Canvas& canvas, Rect bounds,
                       const PillSpec* pills, std::size_t count, int gap = 6);

struct MetricColumn {
    const char* line1 = nullptr;
    const char* line2 = nullptr;
    const char* line3 = nullptr;
};

// Rounded hairline 2-column telemetry summary card.
void DrawMetricCard(Canvas& canvas, Rect bounds,
                    const MetricColumn& left, const MetricColumn& right);

struct LogTailSpec {
    const char* title = nullptr;
    const char* filter_label = nullptr;
    const char* empty_text = nullptr;
    const note4::log::LogPreview* logs = nullptr;
    std::size_t log_count = 0;
    std::size_t scroll_from_bottom = 0;
    std::size_t visible_lines = 5;
    bool focused = false;
    bool scrolling = false;
    uint32_t dropped = 0;
};

// Scrollable bordered live log tail widget with proportional scrollbar and filter badge.
void DrawLogTailView(Canvas& canvas, Rect bounds, const LogTailSpec& spec);

using TileIconDrawer = void (*)(Canvas& canvas, int x, int y, int size, bool ink, void* ctx);

struct IconTileSpec {
    const char* label = nullptr;
    const char* status = nullptr;
    bool focused = false;
    bool available = true;
};

// Minimalist Swiss rounded app tile with centered vector icon and inverted focus fill.
void DrawIconTile(Canvas& canvas, Rect cell, const IconTileSpec& spec,
                  TileIconDrawer draw_icon, void* icon_ctx = nullptr);

// Compact centered inverted toast notification pill.
void DrawToastPill(Canvas& canvas, Rect bounds, const char* text);

}  // namespace note4::ui::widgets
