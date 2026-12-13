#include "ui_widgets.h"

#include <algorithm>
#include <cstdio>

#include "unicode_text.h"

namespace note4::ui::widgets {

void DrawRoundedRect(Canvas& canvas, Rect r, bool black) {
    if (r.width < 4 || r.height < 4) {
        if (!r.IsEmpty()) canvas.Rect(r.x, r.y, r.width, r.height, black);
        return;
    }
    const int x0 = r.x;
    const int y0 = r.y;
    const int x1 = r.right() - 1;
    const int y1 = r.bottom() - 1;
    // Top & bottom edges inset by 2 px for crisp 120-PPI rounded corners.
    canvas.Line(x0 + 2, y0, x1 - 2, y0, black);
    canvas.Line(x0 + 2, y1, x1 - 2, y1, black);
    // Left & right edges inset by 2 px.
    canvas.Line(x0, y0 + 2, x0, y1 - 2, black);
    canvas.Line(x1, y0 + 2, x1, y1 - 2, black);
    // Corner pixels.
    canvas.Pixel(x0 + 1, y0 + 1, black);
    canvas.Pixel(x1 - 1, y0 + 1, black);
    canvas.Pixel(x0 + 1, y1 - 1, black);
    canvas.Pixel(x1 - 1, y1 - 1, black);
}

void FillRoundedRect(Canvas& canvas, Rect r, bool black) {
    if (r.width < 4 || r.height < 4) {
        if (!r.IsEmpty()) canvas.FillRect(r.x, r.y, r.width, r.height, black);
        return;
    }
    canvas.FillRect(r.x + 2, r.y, r.width - 4, r.height, black);
    canvas.FillRect(r.x + 1, r.y + 1, r.width - 2, r.height - 2, black);
    canvas.FillRect(r.x, r.y + 2, r.width, r.height - 4, black);
}

void DrawActionPillBar(Canvas& canvas, Rect bounds,
                       const PillSpec* pills, std::size_t count, int gap) {
    if (!pills || count == 0 || bounds.IsEmpty()) return;
    if (count > FlexLayout::kMaxItems) count = FlexLayout::kMaxItems;

    FlexItem items[FlexLayout::kMaxItems]{};
    for (std::size_t i = 0; i < count; ++i) {
        // Give the first primary action pill slightly more width if 4+ pills share 400px.
        items[i] = FlexItem::Weight(i == 0 && count >= 4 ? 13 : 10);
    }
    const auto row = FlexLayout::Row(bounds, gap, items, count);
    for (std::size_t i = 0; i < row.count(); ++i) {
        const Rect box = row.At(i);
        const auto& pill = pills[i];
        if (pill.focused) {
            FillRoundedRect(canvas, box, true);
        } else {
            FillRoundedRect(canvas, box, false);
            DrawRoundedRect(canvas, box, true);
        }
        const char* label = pill.label ? pill.label : "";
        const auto face = pill.focused ? Canvas::UiFace::Selected : Canvas::UiFace::Navigation;
        const int dot_pad = pill.active_indicator ? 9 : 0;
        const int avail_w = std::max(0, box.width - 10 - dot_pad);
        const int text_w = std::min(canvas.UiTextWidth(label, face), avail_w);
        const int text_h = Canvas::UiTextHeight(face);
        const int total_w = text_w + dot_pad;
        const int start_x = box.x + (box.width - total_w) / 2;
        const int text_y = box.y + (box.height - text_h) / 2;
        if (pill.active_indicator) {
            canvas.FillRect(start_x, box.center_y() - 2, 5, 5, !pill.focused);
        }
        canvas.UiText(start_x + dot_pad, text_y, label, avail_w, face, pill.focused);
    }
}

namespace {
void DrawMetricColumnLines(Canvas& canvas, Rect col, const MetricColumn& data) {
    const Rect inner = col.Inset(8, 5);
    if (inner.IsEmpty()) return;
    const char* lines[3] = {data.line1, data.line2, data.line3};
    const int pitch = std::max(16, inner.height / 3);
    for (int i = 0; i < 3; ++i) {
        if (!lines[i] || !lines[i][0]) continue;
        const auto face = i == 0 ? Canvas::UiFace::Label : Canvas::UiFace::Caption;
        const int y = inner.y + i * pitch;
        canvas.UiText(inner.x, y, lines[i], inner.width, face, false);
    }
}

char LevelGlyph(note4::log::LogLevel level) {
    switch (level) {
        case note4::log::LogLevel::kError: return 'E';
        case note4::log::LogLevel::kWarn: return 'W';
        case note4::log::LogLevel::kInfo: return 'I';
        case note4::log::LogLevel::kDebug: return 'D';
        default: return 'V';
    }
}
}  // namespace

void DrawMetricCard(Canvas& canvas, Rect bounds,
                    const MetricColumn& left, const MetricColumn& right) {
    if (bounds.IsEmpty()) return;
    FillRoundedRect(canvas, bounds, false);
    DrawRoundedRect(canvas, bounds, true);
    const auto cols = FlexLayout::Row(bounds, 1, {FlexItem::Weight(11), FlexItem::Weight(10)});
    const Rect left_box = cols.At(0);
    const Rect right_box = cols.At(1);
    // Clean vertical hairline divider inside card.
    const int div_x = left_box.right();
    if (div_x > bounds.x + 4 && div_x < bounds.right() - 4) {
        canvas.Line(div_x, bounds.y + 7, div_x, bounds.bottom() - 8, true);
    }
    DrawMetricColumnLines(canvas, left_box, left);
    DrawMetricColumnLines(canvas, right_box, right);
}

void DrawLogTailView(Canvas& canvas, Rect bounds, const LogTailSpec& spec) {
    if (bounds.IsEmpty()) return;
    FillRoundedRect(canvas, bounds, false);
    DrawRoundedRect(canvas, bounds, true);
    if (spec.focused || spec.scrolling) {
        // Double border clearly communicates focus / active scroll mode on 1bpp E-Ink.
        DrawRoundedRect(canvas, bounds.Inset(1), true);
    }

    const Rect inner = bounds.Inset(8, 5);
    const auto [header_box, body_box] = inner.CutTop(20, 2);

    // Header row: title left, filter chip + count right.
    const char* title = spec.title ? spec.title : "LOGS";
    const char* filter = spec.filter_label ? spec.filter_label : "ALL";
    char badge[32]{};
    if (spec.dropped > 0) {
        std::snprintf(badge, sizeof(badge), "%s %u (-%u)", filter,
                      static_cast<unsigned>(spec.log_count),
                      static_cast<unsigned>(spec.dropped));
    } else {
        std::snprintf(badge, sizeof(badge), "%s %u", filter,
                      static_cast<unsigned>(spec.log_count));
    }
    const int badge_text_w = canvas.UiTextWidth(badge, Canvas::UiFace::Micro);
    const int badge_w = std::min(header_box.width / 2, badge_text_w + 12);
    const Rect badge_rect{header_box.right() - badge_w, header_box.y, badge_w, 17};
    if (spec.scrolling) {
        FillRoundedRect(canvas, badge_rect, true);
        canvas.UiText(badge_rect.x + 6, badge_rect.y + 1, badge,
                      badge_rect.width - 10, Canvas::UiFace::Micro, true);
    } else {
        DrawRoundedRect(canvas, badge_rect, true);
        canvas.UiText(badge_rect.x + 6, badge_rect.y + 1, badge,
                      badge_rect.width - 10, Canvas::UiFace::Micro, false);
    }

    canvas.UiText(header_box.x, header_box.y, title,
                  std::max(0, header_box.width - badge_w - 8),
                  spec.focused ? Canvas::UiFace::Selected : Canvas::UiFace::Label, false);
    canvas.Line(inner.x, header_box.bottom(), inner.right() - 1, header_box.bottom(), true);

    if (!spec.logs || spec.log_count == 0) {
        const char* empty = spec.empty_text ? spec.empty_text : "No logs";
        const int w = canvas.UiTextWidth(empty, Canvas::UiFace::Caption);
        canvas.UiText(body_box.x + std::max(0, (body_box.width - w) / 2),
                      body_box.y + std::max(0, (body_box.height - 16) / 2),
                      empty, body_box.width, Canvas::UiFace::Caption, false);
        return;
    }

    const std::size_t visible = std::max<std::size_t>(1, spec.visible_lines);
    const bool need_scroll = spec.log_count > visible;
    const int scrollbar_w = need_scroll ? 6 : 0;
    const int text_w = std::max(0, body_box.width - scrollbar_w - (need_scroll ? 4 : 0));

    const std::size_t max_scroll = need_scroll ? spec.log_count - visible : 0;
    const std::size_t clamped_scroll = std::min(spec.scroll_from_bottom, max_scroll);
    const std::size_t end_idx = spec.log_count - clamped_scroll;
    const std::size_t start_idx = end_idx > visible ? end_idx - visible : 0;
    const std::size_t rows = end_idx - start_idx;
    const int row_h = std::max(14, body_box.height / static_cast<int>(visible));

    for (std::size_t i = 0; i < rows; ++i) {
        const auto& rec = spec.logs[start_idx + i];
        const unsigned total_s = static_cast<unsigned>((rec.uptime_ms / 1000ULL) % 86400ULL);
        const unsigned mins = (total_s / 60U) % 60U;
        const unsigned secs = total_s % 60U;
        char line[112]{};
        const char* tag = rec.tag[0] ? rec.tag.data() : "sys";
        const char lvl = LevelGlyph(rec.level);
        if (rec.level == note4::log::LogLevel::kError ||
            rec.level == note4::log::LogLevel::kWarn) {
            std::snprintf(line, sizeof(line), "%02u:%02u !%c %.8s %s",
                          mins, secs, lvl, tag, rec.text.data());
        } else {
            std::snprintf(line, sizeof(line), "%02u:%02u %.8s %s",
                          mins, secs, tag, rec.text.data());
        }
        const int y = body_box.y + static_cast<int>(i) * row_h;
        canvas.UiText(body_box.x, y, line, text_w, Canvas::UiFace::Micro, false);
    }

    if (need_scroll) {
        const int tx = body_box.right() - 4;
        const int ty = body_box.y + 2;
        const int th = std::max(12, body_box.height - 4);
        canvas.Line(tx + 1, ty, tx + 1, ty + th - 1, true);
        const int thumb_h = std::max(12, static_cast<int>((th * visible) / spec.log_count));
        const int travel = std::max(0, th - thumb_h);
        const int thumb_y = ty + static_cast<int>((travel * start_idx) / max_scroll);
        canvas.FillRect(tx, thumb_y, 4, thumb_h, true);
    }
}

void DrawIconTile(Canvas& canvas, Rect cell, const IconTileSpec& spec,
                  TileIconDrawer draw_icon, void* icon_ctx) {
    if (cell.IsEmpty()) return;
    const bool inverted = spec.focused && spec.available;
    if (inverted) {
        FillRoundedRect(canvas, cell, true);
    } else {
        FillRoundedRect(canvas, cell, false);
        DrawRoundedRect(canvas, cell, true);
    }

    const int icon_size = cell.height >= 72 ? 26 : 20;
    const auto face = inverted ? Canvas::UiFace::Selected : Canvas::UiFace::Navigation;
    const char* label = spec.label ? spec.label : "";
    const int label_h = Canvas::UiTextHeight(face);
    const int gap = cell.height >= 72 ? 8 : 4;
    const int group_h = icon_size + gap + label_h;
    const int top_y = cell.y + std::max(4, (cell.height - group_h) / 2);

    if (draw_icon) {
        draw_icon(canvas, cell.center_x() - icon_size / 2, top_y, icon_size, !inverted, icon_ctx);
    }

    const int max_text_w = std::max(0, cell.width - 12);
    const int text_w = std::min(canvas.UiTextWidth(label, face), max_text_w);
    canvas.UiText(cell.x + (cell.width - text_w) / 2, top_y + icon_size + gap,
                  label, max_text_w, face, inverted);

    if (spec.status && spec.status[0]) {
        const int sw = std::min(canvas.UiTextWidth(spec.status, Canvas::UiFace::Micro),
                                std::max(0, cell.width - 10));
        canvas.UiText(cell.right() - 6 - sw, cell.y + 4, spec.status, sw,
                      Canvas::UiFace::Micro, inverted);
    }
}

void DrawToastPill(Canvas& canvas, Rect bounds, const char* text) {
    if (!text || !text[0] || bounds.IsEmpty()) return;
    const int tw = std::min(canvas.UiTextWidth(text, Canvas::UiFace::Micro),
                            std::max(0, bounds.width - 20));
    const int pw = tw + 18;
    const int ph = 20;
    const Rect pill = AlignBox(bounds, pw, ph, HAlign::Center, VAlign::Center);
    FillRoundedRect(canvas, pill, true);
    canvas.UiText(pill.x + 9, pill.y + 2, text, tw, Canvas::UiFace::Micro, true);
}

}  // namespace note4::ui::widgets
