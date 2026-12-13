#include "ui_engine.h"

#include <cstdio>

#include "focus_indicator.h"
#include "note4_locale.h"
#include "ui_flex.h"
#include "ui_widgets.h"

using note4::i18n::Text;
using note4::i18n::Tr;

esp_err_t UiEngine::ShowConnectivity(const char* state,
                                     const char* status,
                                     const char* passkey,
                                     size_t selected,
                                     bool full_refresh) {
    auto page = EnterPage(note4::ui::PageSpec()
        .Title(Tr(Text::SyncAndLogs))
        .QuietTitle()
        .Footer(Tr(Text::NavSelectBack)));

    const note4::ui::Rect area = page.body().Inset(14, 4);
    const auto layout = note4::ui::FlexLayout::Column(area, 6, {
        note4::ui::FlexItem::Fixed(passkey ? 56 : 48),  // Live BLE / HA status card
        note4::ui::FlexItem::Weight(1),                 // Action list
        note4::ui::FlexItem::Fixed(20),                 // Live status bar
    });

    // Top rounded BLE status card.
    const note4::ui::Rect card = layout.At(0);
    note4::ui::widgets::DrawRoundedRect(canvas_, card, true);
    const note4::ui::Rect inner = card.Inset(8, 4);
    char ble_line[64]{};
    std::snprintf(ble_line, sizeof(ble_line), "BLE: %s", state ? state : Tr(Text::Unknown));
    canvas_.UiText(inner.x, inner.y, ble_line, inner.width, Canvas::UiFace::Label, false);
    if (passkey != nullptr) {
        char code_line[64]{};
        std::snprintf(code_line, sizeof(code_line), "%s: %s", Tr(Text::EnterCodeOnPhone), passkey);
        canvas_.UiText(inner.x, inner.y + 22, code_line, inner.width, Canvas::UiFace::Selected, false);
    } else {
        canvas_.UiText(inner.x, inner.y + 22, Tr(Text::StickerSyncHint),
                       inner.width, Canvas::UiFace::Caption, false);
    }

    // Focusable actions list via FlexLayout::Column.
    const char* kActions[] = {
        Tr(Text::PairNewPhone),
        Tr(Text::FetchTestDocument),
        Tr(Text::ForgetTrustedPhone),
        Tr(Text::ConnectionSettings),
    };
    const auto action_rows = note4::ui::FlexLayout::Column(layout.At(1), 4, {
        note4::ui::FlexItem::Weight(1),
        note4::ui::FlexItem::Weight(1),
        note4::ui::FlexItem::Weight(1),
        note4::ui::FlexItem::Weight(1),
    });
    for (size_t i = 0; i < std::size(kActions); ++i) {
        const note4::ui::Rect row = action_rows.At(i);
        const bool focused = i == selected;
        note4::ui::DrawFocusRail(canvas_, row, focused);
        const int ty = row.y + std::max(0, (row.height - Canvas::UiTextHeight(note4::ui::FocusTextFace(focused))) / 2);
        canvas_.UiText(row.x + 12, ty, kActions[i], std::max(0, row.width - 20),
                       note4::ui::FocusTextFace(focused));
    }

    // Bottom status line.
    const note4::ui::Rect status_box = layout.At(2);
    canvas_.UiText(status_box.x + 4, status_box.y + 1, status ? status : "",
                   std::max(0, status_box.width - 8), Canvas::UiFace::Caption, false);

    return page.Commit(full_refresh);
}
