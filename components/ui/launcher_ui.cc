#include "note4_locale.h"
#include "ui_engine.h"
#include "layout.h"
#include "ui_flex.h"
#include "ui_widgets.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "note4_launcher_controller.h"
#include "note4_reading_overview.h"
#include "unicode_text.h"

using note4::i18n::Tr;
using note4::i18n::Text;

namespace {
const char* EntryStatus(note4::app::LauncherEntryState state) {
    using State = note4::app::LauncherEntryState;
    return state == State::Opening ? Tr(Text::LauncherOpening) :
        state == State::Unavailable ? Tr(Text::LauncherUnavailable) : nullptr;
}

using Icon = note4::app::ApplicationIcon;
using IconGlyph = std::array<uint16_t, 16>;

// Original 16x16 glyphs. Rows are MSB-first; set bits use the tile's ink color.
constexpr IconGlyph kAppIcon = {
    0x0000, 0x0000, 0x3e7c, 0x3e7c, 0x366c, 0x3e7c, 0x3e7c, 0x0000,
    0x0000, 0x3e7c, 0x3e7c, 0x366c, 0x3e7c, 0x3e7c, 0x0000, 0x0000,
};
constexpr IconGlyph kBookIcon = {
    0x0000, 0x0000, 0xfe3f, 0xff7f, 0xc1c3, 0xc083, 0xcc9b, 0xc083,
    0xc083, 0xcc9b, 0xc083, 0xc083, 0xfcbf, 0xffff, 0x0080, 0x0000,
};
constexpr IconGlyph kTransferIcon = {
    0x0000, 0x0000, 0x1818, 0x3c18, 0x3c18, 0x7e18, 0x1818, 0x1818,
    0x1818, 0x1818, 0x187e, 0x183c, 0x183c, 0x1818, 0x0000, 0x0000,
};
constexpr IconGlyph kClockIcon = {
    0x0000, 0x03c0, 0x0ff0, 0x1c38, 0x318c, 0x318c, 0x6186, 0x6186,
    0x61f6, 0x61f6, 0x300c, 0x300c, 0x1c38, 0x0ff0, 0x03c0, 0x0000,
};
constexpr IconGlyph kSleepIcon = {
    0x0000, 0x0200, 0x0c00, 0x1c00, 0x3c00, 0x3c00, 0x7c00, 0x7e00,
    0x7f00, 0x7f80, 0x3fc0, 0x3ffc, 0x1ff8, 0x0ff0, 0x03c0, 0x0000,
};
constexpr IconGlyph kSettingsIcon = {
    0x0000, 0x0f00, 0x79fe, 0x79fe, 0x0f00, 0x0000, 0x0078, 0x7fce,
    0x7fce, 0x0078, 0x0000, 0x0f00, 0x79fe, 0x79fe, 0x0f00, 0x0000,
};
constexpr IconGlyph kToolsIcon = {
    0x0000, 0x01e0, 0x03c0, 0x0780, 0x07c2, 0x07e6, 0x07fc, 0x03fc,
    0x07f0, 0x0fe0, 0x1f00, 0x3e00, 0x7c00, 0x5800, 0x7000, 0x0000,
};
// Terminal + sync arrows glyph for Sync & Logs / Connectivity tile.
constexpr IconGlyph kSyncIcon = {
    0x0000, 0x7ffe, 0x4002, 0x5002, 0x4802, 0x4402, 0x4832, 0x5002,
    0x4002, 0x7e3e, 0x0060, 0x03f8, 0x0404, 0x03f0, 0x00c0, 0x0000,
};

const IconGlyph& GlyphForIcon(Icon icon) {
    switch (icon) {
        case Icon::Book: return kBookIcon;
        case Icon::Transfer: return kTransferIcon;
        case Icon::Clock: return kClockIcon;
        case Icon::Sleep: return kSleepIcon;
        case Icon::Settings: return kSettingsIcon;
        case Icon::Tools: return kToolsIcon;
        case Icon::Sync: return kSyncIcon;
        case Icon::App: return kAppIcon;
    }
    return kAppIcon;
}

void DrawIcon(Canvas& canvas, note4::app::ApplicationIcon icon, int x, int y, int side, bool black) {
    const auto& glyph = GlyphForIcon(icon);
    for (int row = 0; row < side; ++row) {
        for (int col = 0; col < side; ++col) {
            if (glyph[row * 16 / side] & (0x8000U >> (col * 16 / side)))
                canvas.Pixel(x + col, y + row, black);
        }
    }
}

void DrawTileIconCallback(Canvas& canvas, int x, int y, int size, bool ink, void* ctx) {
    const auto icon = *static_cast<const Icon*>(ctx);
    DrawIcon(canvas, icon, x, y, size, ink);
}

// Compact single-row reading strip replacing the old 100px PDA hero banner,
// preserving full keyboard access to Continue Reading while giving 80%+ of
// the 4:3 screen back to the minimalist 2x3 Swiss App Deck.
void DrawCompactReadingStrip(Canvas& canvas, note4::ui::Rect strip,
                             const note4::app::ReadingOverview& reading,
                             bool active) {
    if (strip.IsEmpty()) return;
    if (active) {
        note4::ui::widgets::FillRoundedRect(canvas, strip, true);
    } else {
        note4::ui::widgets::FillRoundedRect(canvas, strip, false);
        note4::ui::widgets::DrawRoundedRect(canvas, strip, true);
    }

    const int icon_size = 16;
    DrawIcon(canvas, Icon::Book, strip.x + 8, strip.center_y() - icon_size / 2, icon_size, !active);

    using State = note4::app::ReadingOverview::State;
    char right_label[24]{};
    const char* primary = Tr(Text::OpenLibrary);
    auto title_copy = reading.book_id;
    title_copy.back() = '\0';
    if (reading.state == State::Saved && title_copy[0] != '\0') {
        primary = title_copy.data();
        const unsigned progress = std::min<unsigned>(reading.progress_per_mille, 1000);
        std::snprintf(right_label, sizeof(right_label), "%u.%u%%", progress / 10, progress % 10);
    } else if (reading.state == State::Error) {
        primary = Tr(Text::ProgressUnavailable);
    } else if (reading.state == State::Unavailable) {
        primary = Tr(Text::PocketTerminal);
    }

    const int right_w = right_label[0]
        ? canvas.UiTextWidth(right_label, Canvas::UiFace::Micro) + 8
        : 0;
    const int text_x = strip.x + 30;
    const int avail_w = std::max(0, strip.width - 38 - right_w);
    const auto face = active ? Canvas::UiFace::Selected : Canvas::UiFace::Caption;
    const int ty = strip.y + std::max(0, (strip.height - Canvas::UiTextHeight(face)) / 2);
    canvas.UiText(text_x, ty, primary, avail_w, face, active);
    if (right_label[0]) {
        const int rw = canvas.UiTextWidth(right_label, Canvas::UiFace::Micro);
        const int ry = strip.y + std::max(0, (strip.height - Canvas::UiTextHeight(Canvas::UiFace::Micro)) / 2);
        canvas.UiText(strip.right() - 8 - rw, ry, right_label, rw, Canvas::UiFace::Micro, active);
    }
}
}  // namespace

esp_err_t UiEngine::ShowLauncher(const note4::app::LauncherController& launcher,
                                 const note4::time::ClockSnapshot& clock,
                                 const note4::app::ReadingOverview& reading, bool full_refresh) {
    (void)clock;
    using Scene = note4::app::LauncherScene;
    const auto count = launcher.count();
    if (launcher.scene() == Scene::Tools) {
        std::array<const char*, note4::app::ApplicationCatalog::kCapacity> labels{};
        std::array<UiEngine::MenuRowState, note4::app::ApplicationCatalog::kCapacity> states{};
        for (std::size_t i = 0; i < count; ++i) {
            const auto entry = launcher.EntryAt(i);
            labels[i] = Tr(entry.label_text, entry.label);
            states[i] = {EntryStatus(entry.state), entry.state != note4::app::LauncherEntryState::Unavailable};
        }
        return ShowMenu(Tr(Text::Tools), labels.data(), count, launcher.selected(),
                        Tr(Text::NavOpenBack), full_refresh, states.data());
    }
    if (launcher.scene() != Scene::Home) return ESP_ERR_INVALID_STATE;

    const char* footer = Tr(Text::AppDeckFooter);
    if (launcher.overview_selected()) {
        footer = reading.state == note4::app::ReadingOverview::State::Saved
            ? Tr(Text::NavReadOff) : Tr(Text::NavLibraryOff);
    }

    constexpr auto per_page = note4::app::LauncherController::kTilesPerPage;
    const auto tiles = count - launcher.tile_offset();
    const auto page = launcher.tile_page();

    char pages_str[24] = {};
    if (tiles > per_page) {
        std::snprintf(pages_str, sizeof(pages_str), "%u/%u", static_cast<unsigned>(page + 1),
                      static_cast<unsigned>((tiles + per_page - 1) / per_page));
    }

    auto shell = EnterPage(note4::ui::PageSpec()
        .Title(Tr(Text::AppDeckTitle))
        .QuietTitle()
        .Footer(footer)
        .Badge(pages_str[0] ? pages_str : nullptr));

    const note4::ui::Rect content = shell.body().Inset(12, 4);
    note4::ui::Rect grid_bounds = content;

    if (launcher.has_reading_overview()) {
        const auto rows = note4::ui::FlexLayout::Column(content, 6, {
            note4::ui::FlexItem::Fixed(28),
            note4::ui::FlexItem::Weight(1),
        });
        DrawCompactReadingStrip(canvas_, rows.At(0), reading, launcher.overview_selected());
        grid_bounds = rows.At(1);
    }

    if (tiles == 0) {
        canvas_.TextCentered(grid_bounds.center_y() - 8, Tr(Text::NoApps));
    } else {
        const auto first = launcher.tile_offset() + page * per_page;
        const auto visible = std::min(per_page, count - first);

        // Minimalist Swiss App Deck: 3x2 in 4:3 landscape, 2x3 in 3:4 portrait.
        const int cols = shell.portrait() ? 2 : 3;
        const int rows_n = shell.portrait() ? 3 : 2;
        const note4::ui::UniformGrid grid(grid_bounds, cols, rows_n, 8, 8);

        for (std::size_t slot = 0; slot < visible; ++slot) {
            const auto index = first + slot;
            const auto entry = launcher.EntryAt(index);
            const auto cell = grid.Cell(static_cast<int>(slot));
            Icon icon = entry.icon;
            note4::ui::widgets::IconTileSpec tile{};
            tile.label = Tr(entry.label_text, entry.label);
            tile.status = EntryStatus(entry.state);
            tile.focused = index == launcher.selected();
            tile.available = entry.state != note4::app::LauncherEntryState::Unavailable;
            note4::ui::widgets::DrawIconTile(canvas_, cell, tile, DrawTileIconCallback, &icon);
        }
    }
    return shell.Commit(full_refresh);
}
