#include "layout.h"
#include "page_shell.h"
#include "ui_flex.h"
#include "note4_bitmap_rle.h"
#include "note4_log.h"
#include "note4_quick_inspector.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <climits>
#include <cstring>
#include <type_traits>

static_assert(std::is_move_constructible_v<note4::ui::PageShell>);
static_assert(!std::is_move_assignable_v<note4::ui::PageShell>);

using note4::ui::Insets;
using note4::ui::Rect;
using note4::ui::UniformGrid;

void TestRectBasics() {
    Rect r(10, 20, 100, 200);
    assert(!r.IsEmpty());
    assert(r.right() == 110);
    assert(r.bottom() == 220);
    assert(r.center_x() == 60);
    assert(r.center_y() == 120);

    Rect empty;
    assert(empty.IsEmpty());
}

void TestInsetsAndCutting() {
    Rect r(0, 0, 400, 300);

    Rect inset = r.Inset(10);
    assert(inset.x == 10 && inset.y == 10 && inset.width == 380 && inset.height == 280);

    Rect inset_hv = r.Inset(20, 30);
    assert(inset_hv.x == 20 && inset_hv.y == 30 && inset_hv.width == 360 && inset_hv.height == 240);

    // CutTop
    auto [top, rem_top] = r.CutTop(50, 10);
    assert(top.x == 0 && top.y == 0 && top.width == 400 && top.height == 50);
    assert(rem_top.x == 0 && rem_top.y == 60 && rem_top.width == 400 && rem_top.height == 240);

    // CutBottom
    auto [bottom, rem_bot] = r.CutBottom(40, 5);
    assert(bottom.x == 0 && bottom.y == 260 && bottom.width == 400 && bottom.height == 40);
    assert(rem_bot.x == 0 && rem_bot.y == 0 && rem_bot.width == 400 && rem_bot.height == 255);

    // CutLeft
    auto [left, rem_left] = r.CutLeft(80, 15);
    assert(left.x == 0 && left.y == 0 && left.width == 80 && left.height == 300);
    assert(rem_left.x == 95 && rem_left.y == 0 && rem_left.width == 305 && rem_left.height == 300);

    // CutRight
    auto [right, rem_right] = r.CutRight(70, 10);
    assert(right.x == 330 && right.y == 0 && right.width == 70 && right.height == 300);
    assert(rem_right.x == 0 && rem_right.y == 0 && rem_right.width == 320 && rem_right.height == 300);

    // Cut more than available
    auto [over_top, over_rem] = r.CutTop(500);
    assert(over_top.height == 300);
    assert(over_rem.height == 0);
}

void TestUniformGrid() {
    // Landscape container: 384 px wide, accommodates 2 columns with preferred 160px
    Rect landscape_area(12, 138, 384, 126);
    auto grid_land = UniformGrid::Fit(landscape_area, 6, /*min_cell_width=*/160, /*gap_x=*/8, /*gap_y=*/6);
    assert(grid_land.columns() == 2);
    assert(grid_land.rows() == 3);
    assert(grid_land.cell_width() == (384 - 8) / 2); // 188
    assert(grid_land.cell_height() == (126 - 12) / 3); // 38
    auto c0 = grid_land.CellAt(0);
    assert(c0.x == 12 && c0.y == 138);
    auto c1 = grid_land.CellAt(1);
    assert(c1.x == 12 + 188 + 8 && c1.y == 138);
    auto c2 = grid_land.CellAt(2);
    assert(c2.x == 12 && c2.y == 138 + 38 + 6);

    // Portrait container: 276 px wide, drops to 1 column with preferred 160px
    Rect portrait_area(12, 170, 276, 180);
    auto grid_port = UniformGrid::Fit(portrait_area, 6, /*min_cell_width=*/160, /*gap_x=*/8, /*gap_y=*/4);
    assert(grid_port.columns() == 1);
    assert(grid_port.rows() == 6);
    assert(grid_port.cell_width() == 276);
    assert(grid_port.cell_height() == (180 - 20) / 6);
    auto p0 = grid_port.CellAt(0);
    assert(p0.x == 12 && p0.y == 170 && p0.width == 276);
}

void TestLayoutBoundaries() {
    const Rect r(10, 20, 30, 40);
    const auto [top, after_top] = r.CutTop(15, 100);
    assert(top.height == 15 && after_top.height == 0 && after_top.y == r.bottom());
    const auto [left, after_left] = r.CutLeft(15, -5);
    assert(left.width == 15 && after_left.x == 25 && after_left.width == 15);
    const auto [bottom, after_bottom] = r.CutBottom(-5, -5);
    assert(bottom.height == 0 && after_bottom.height == 40);
    const auto [right, after_right] = r.CutRight(15, 100);
    assert(right.width == 15 && after_right.width == 0);
    const Rect invalid(10, 20, -30, -40);
    assert(invalid.CutTop(1).first.height == 0);
    assert(invalid.CutBottom(1).second.height == 0);
    assert(invalid.CutLeft(1).first.width == 0);
    assert(invalid.CutRight(1).second.width == 0);

    const UniformGrid cramped(r, 4, 4, 100, 100);
    for (int i = 0; i < 16; ++i) {
        const auto cell = cramped.CellAt(i);
        assert(cell.width >= 0 && cell.height >= 0);
        assert(cell.x >= r.x && cell.y >= r.y);
        assert(cell.right() <= r.right() && cell.bottom() <= r.bottom());
    }
    assert(cramped.CellAt(16).IsEmpty());
    assert(cramped.CellAt(-1, 0).IsEmpty());
    assert(cramped.CellAt(0, 4).IsEmpty());
    const UniformGrid negative_gap(r, 2, 2, -10, -20);
    assert(negative_gap.CellAt(0).width == 15);
    assert(negative_gap.CellAt(1).x == 25);
    assert(UniformGrid(invalid, 2, 2).CellAt(0).IsEmpty());
    const auto large = UniformGrid::Fit({0, 0, INT_MAX, 40}, INT_MAX, 1, INT_MAX);
    assert(large.columns() == 1 && large.rows() == INT_MAX);
    assert(large.CellAt(0).height >= 0);
}

void TestPageSpec() {
    using note4::ui::PageSpec;
    PageSpec spec = PageSpec()
        .Title("Test Title")
        .CenterTitle()
        .Footer("Test Footer")
        .Badge("1/3")
        .Portrait(true);
    assert(spec.title != nullptr);
    assert(spec.center_title == true);
    assert(spec.footer != nullptr);
    assert(spec.badge != nullptr);
    assert(spec.portrait_capable == true);
}

void TestFlexLayoutAndAlignBox() {
    using note4::ui::AlignBox;
    using note4::ui::FlexItem;
    using note4::ui::FlexLayout;
    using note4::ui::HAlign;
    using note4::ui::VAlign;

    // Column with fixed header/footer + weighted body leaves zero rounding gap.
    const Rect screen(10, 8, 380, 284);
    const auto col = FlexLayout::Column(screen, 6, {
        FlexItem::Fixed(30),
        FlexItem::Fixed(66),
        FlexItem::Weight(1),
        FlexItem::Fixed(18),
    });
    assert(col.count() == 4);
    assert(col.At(0).y == 8 && col.At(0).height == 30);
    assert(col.At(1).y == 44 && col.At(1).height == 66);
    assert(col.At(2).y == 116 && col.At(2).height == 152);
    assert(col.At(3).y == 274 && col.At(3).height == 18);
    assert(col.At(3).bottom() == screen.bottom());

    // Row with unequal weights (13:10:10:10) spans exact width.
    const auto row = FlexLayout::Row({0, 0, 380, 30}, 6, {
        FlexItem::Weight(13), FlexItem::Weight(10),
        FlexItem::Weight(10), FlexItem::Weight(10),
    });
    assert(row.count() == 4);
    assert(row.At(0).x == 0);
    assert(row.At(3).right() == 380);
    assert(row.At(0).width > row.At(1).width);

    // AlignBox centers and clamps cleanly.
    const Rect centered = AlignBox({10, 20, 100, 40}, 40, 20, HAlign::Center, VAlign::Center);
    assert(centered.x == 40 && centered.y == 30 && centered.width == 40 && centered.height == 20);
    const Rect clamped = AlignBox({10, 20, 50, 10}, 200, 50, HAlign::End, VAlign::End);
    assert(clamped.width == 50 && clamped.height == 10 && clamped.x == 10 && clamped.y == 20);
}

void TestLogBufferHistoryAndQuickInspector() {
    using namespace note4::log;
    LogBuffer logs;
    logs.Push(LogLevel::kInfo, "I (1200) ble: hub_hmac_ok mtu=256");
    logs.Push(LogLevel::kInfo, "I (1500) reader: page=3");
    logs.Push(LogLevel::kWarn, "W (2100) epd: partial_slow ms=920");
    logs.Push(LogLevel::kError, "E (3000) sync: timeout");

    // Draining Pop() (USB CLI path) must NOT erase the non-destructive display history!
    LogRecord popped{};
    assert(logs.Pop(&popped));
    assert(logs.Pop(&popped));

    std::array<LogPreview, 8> all{};
    const std::size_t n_all = logs.CopyRecent(all.data(), all.size(), LogLevel::kVerbose, false);
    assert(n_all == 4);
    assert(std::strcmp(all[0].tag.data(), "ble") == 0);
    assert(std::strcmp(all[0].text.data(), "hub_hmac_ok mtu=256") == 0);
    assert(std::strcmp(all[3].tag.data(), "sync") == 0);

    std::array<LogPreview, 8> sync_only{};
    const std::size_t n_sync = logs.CopyRecent(sync_only.data(), sync_only.size(), LogLevel::kVerbose, true);
    assert(n_sync == 3);  // ble, epd, sync (reader excluded)

    std::array<LogPreview, 8> warns{};
    const std::size_t n_warn = logs.CopyRecent(warns.data(), warns.size(), LogLevel::kWarn, false);
    assert(n_warn == 2);
    assert(warns[0].level == LogLevel::kWarn && warns[1].level == LogLevel::kError);

    // QuickInspectorController state transitions
    using namespace note4::app;
    using note4::sdk::Button;
    using note4::sdk::InputAction;
    QuickInspectorController qc;
    qc.Open();
    assert(qc.is_open() && qc.selected_action() == QuickAction::SyncNow);
    assert(qc.Handle({Button::Ok, InputAction::Click}, 12) == QuickInspectorDecision::SyncNow);
    assert(qc.Handle({Button::Down, InputAction::Click}, 12) == QuickInspectorDecision::RenderFast);
    assert(qc.selected_action() == QuickAction::ToggleMute);
    assert(qc.Handle({Button::Ok, InputAction::Click}, 12) == QuickInspectorDecision::ToggleMute);
    assert(qc.Handle({Button::Down, InputAction::Click}, 12) == QuickInspectorDecision::RenderFast);
    assert(qc.selected_action() == QuickAction::FullRefresh);
    assert(qc.Handle({Button::Down, InputAction::Click}, 12) == QuickInspectorDecision::RenderFast);
    assert(qc.selected_action() == QuickAction::OpenApps);
    assert(qc.Handle({Button::Down, InputAction::Click}, 12) == QuickInspectorDecision::RenderFast);
    assert(qc.selected_action() == QuickAction::LogPane);
    // Enter log scroll mode -> scroll up -> cycle filter -> exit scroll -> close via Hold UP.
    assert(qc.Handle({Button::Ok, InputAction::Click}, 12) == QuickInspectorDecision::RenderFast);
    assert(qc.scrolling_logs());
    assert(qc.Handle({Button::Up, InputAction::Click}, 12) == QuickInspectorDecision::RenderFast);
    assert(qc.scroll_from_bottom() == 3);
    assert(qc.Handle({Button::Ok, InputAction::Click}, 12) == QuickInspectorDecision::RenderFast);
    assert(qc.log_filter() == QuickLogFilter::Sync && qc.scroll_from_bottom() == 0);
    assert(qc.Handle({Button::Ok, InputAction::LongPress}, 12) == QuickInspectorDecision::RenderFast);
    assert(!qc.scrolling_logs());
    assert(qc.Handle({Button::Up, InputAction::LongPress}, 12) == QuickInspectorDecision::Close);
    assert(!qc.is_open());
}

void TestPackBitsRleCodec() {
    using namespace note4::companion;
    std::array<uint8_t, kCardBitmapBytes> src{};
    src.fill(0xFF);
    // Synthesize horizontal dividers, vertical ticks, and textured patches.
    for (std::size_t x = 0; x < 50; ++x) src[32 * 50 + x] = 0x00;
    for (std::size_t y = 50; y < 180; ++y) src[y * 50 + (y % 48)] = static_cast<uint8_t>(y & 0xFF);

    std::array<uint8_t, 16384> encoded{};
    std::size_t enc_len = 0;
    assert(EncodePackBitsRle(src.data(), src.size(), encoded.data(), encoded.size(), &enc_len));
    assert(enc_len > 0 && enc_len < 2048);  // High compression on E-Ink UI cards!

    std::array<uint8_t, kCardBitmapBytes> decoded{};
    std::size_t dec_len = 0;
    assert(DecodePackBitsRle(encoded.data(), enc_len, decoded.data(), decoded.size(), &dec_len));
    assert(dec_len == kCardBitmapBytes);
    assert(decoded == src);

    // Truncated stream must fail cleanly.
    const uint8_t bad_run[1] = {0xFE};
    assert(!DecodePackBitsRle(bad_run, sizeof(bad_run), decoded.data(), decoded.size(), &dec_len));
}

int main() {
    TestRectBasics();
    TestInsetsAndCutting();
    TestUniformGrid();
    TestLayoutBoundaries();
    TestPageSpec();
    TestFlexLayoutAndAlignBox();
    TestLogBufferHistoryAndQuickInspector();
    TestPackBitsRleCodec();
    std::printf("PASS: zero-allocation layout, flex, inspector, log history, and PackBits RLE tests.\n");
    return 0;
}
