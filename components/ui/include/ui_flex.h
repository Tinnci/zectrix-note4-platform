#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>

#include "layout.h"

namespace note4::ui {

enum class HAlign : uint8_t { Start, Center, End };
enum class VAlign : uint8_t { Start, Center, End };

// Declarative zero-allocation flex item descriptor.
// Either specify a fixed/intrinsic pixel extent or a proportional weight (>=1).
struct FlexItem {
    int fixed = 0;
    uint8_t weight = 0;

    static constexpr FlexItem Fixed(int px) { return {px < 0 ? 0 : px, 0}; }
    static constexpr FlexItem Auto(int measured_px) { return Fixed(measured_px); }
    static constexpr FlexItem Weight(uint8_t w = 1) { return {0, w == 0 ? uint8_t{1} : w}; }
};

// Zero-allocation Row / Column Flexbox solver built on top of note4::ui::Rect.
// Distributes remaining extent proportionally across weighted children without
// leaving 1px rounding gaps at the trailing edge.
class FlexLayout {
public:
    static constexpr std::size_t kMaxItems = 12;

    constexpr FlexLayout() = default;

    static constexpr FlexLayout Row(Rect bounds, int gap,
                                    const FlexItem* items, std::size_t count) {
        return Solve(bounds, gap, items, count, true);
    }

    static constexpr FlexLayout Column(Rect bounds, int gap,
                                       const FlexItem* items, std::size_t count) {
        return Solve(bounds, gap, items, count, false);
    }

    static constexpr FlexLayout Row(Rect bounds, int gap,
                                    std::initializer_list<FlexItem> items) {
        FlexItem buf[kMaxItems]{};
        std::size_t n = 0;
        for (const auto& item : items) {
            if (n >= kMaxItems) break;
            buf[n++] = item;
        }
        return Solve(bounds, gap, buf, n, true);
    }

    static constexpr FlexLayout Column(Rect bounds, int gap,
                                       std::initializer_list<FlexItem> items) {
        FlexItem buf[kMaxItems]{};
        std::size_t n = 0;
        for (const auto& item : items) {
            if (n >= kMaxItems) break;
            buf[n++] = item;
        }
        return Solve(bounds, gap, buf, n, false);
    }

    constexpr std::size_t count() const { return count_; }

    constexpr Rect At(std::size_t index) const {
        return index < count_ ? boxes_[index] : Rect{};
    }

    constexpr Rect operator[](std::size_t index) const { return At(index); }

private:
    static constexpr FlexLayout Solve(Rect bounds, int gap,
                                      const FlexItem* items, std::size_t count,
                                      bool horizontal) {
        FlexLayout out;
        if (!items || count == 0 || bounds.IsEmpty()) return out;
        if (count > kMaxItems) count = kMaxItems;
        out.count_ = count;

        const int total_extent = horizontal ? bounds.width : bounds.height;
        const int clamped_gap = count > 1
            ? std::min(std::max(0, gap), total_extent / static_cast<int>(count - 1))
            : 0;
        const int total_gaps = clamped_gap * static_cast<int>(count - 1);
        const int usable = std::max(0, total_extent - total_gaps);

        int fixed_sum = 0;
        int weight_sum = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (items[i].weight > 0) {
                weight_sum += items[i].weight;
            } else {
                fixed_sum += std::max(0, items[i].fixed);
            }
        }

        const int remaining = std::max(0, usable - fixed_sum);
        int distributed_weight = 0;
        int distributed_px = 0;
        int cursor = horizontal ? bounds.x : bounds.y;
        const int limit = (horizontal ? bounds.x : bounds.y) + total_extent;

        for (std::size_t i = 0; i < count; ++i) {
            int extent = 0;
            if (items[i].weight > 0 && weight_sum > 0) {
                distributed_weight += items[i].weight;
                const int target_cum = (remaining * distributed_weight) / weight_sum;
                extent = std::max(0, target_cum - distributed_px);
                distributed_px = target_cum;
            } else {
                extent = std::max(0, items[i].fixed);
            }
            if (cursor + extent > limit) {
                extent = std::max(0, limit - cursor);
            }
            if (horizontal) {
                out.boxes_[i] = {cursor, bounds.y, extent, bounds.height};
            } else {
                out.boxes_[i] = {bounds.x, cursor, bounds.width, extent};
            }
            cursor += extent + clamped_gap;
            if (cursor > limit) cursor = limit;
        }
        return out;
    }

    std::array<Rect, kMaxItems> boxes_{};
    std::size_t count_ = 0;
};

constexpr Rect AlignBox(Rect container, int content_w, int content_h,
                        HAlign h = HAlign::Center, VAlign v = VAlign::Center) {
    const int w = std::clamp(content_w, 0, std::max(0, container.width));
    const int h_clamped = std::clamp(content_h, 0, std::max(0, container.height));
    int x = container.x;
    if (h == HAlign::Center) x = container.x + (container.width - w) / 2;
    else if (h == HAlign::End) x = container.right() - w;

    int y = container.y;
    if (v == VAlign::Center) y = container.y + (container.height - h_clamped) / 2;
    else if (v == VAlign::End) y = container.bottom() - h_clamped;
    return {x, y, w, h_clamped};
}

}  // namespace note4::ui
