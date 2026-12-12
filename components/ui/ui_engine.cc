#include "note4_locale.h"
#include "note4_typography.h"
#include "ui_engine.h"
#include "focus_indicator.h"
#include "note4_first_party_app_controllers.h"
#include "utf8.h"
#include "sdkconfig.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>

using note4::i18n::Tr;
using note4::i18n::Text;

namespace {

constexpr int kHeaderHeight = 52;
constexpr size_t kContentViewPort = 0;
constexpr size_t kStatusViewPort = 1;
constexpr int kStatusHeight = note4::ui::kStatusBarHeight;
constexpr int kTestStripHeight = 42;
constexpr int kTestContentLeft = 16;
constexpr int kTestContentRight = 384;
constexpr int64_t kUpdateThrottleUs = 500000;

// Floor(extent * numerator / denominator), with extent > 0 and 0 <= numerator <= denominator > 0.
// The fallback keeps even host size_t maxima safe without floating-point rounding.
int ScaleFraction(int extent, size_t numerator, size_t denominator) {
    if (numerator <= std::numeric_limits<size_t>::max() / static_cast<size_t>(extent)) {
        return static_cast<int>(static_cast<size_t>(extent) * numerator / denominator);
    }
    size_t remainder = 0;
    int scaled = 0;
    for (int i = 0; i < extent; ++i) {
        if (remainder >= denominator - numerator) {
            remainder -= denominator - numerator;
            ++scaled;
        } else {
            remainder += numerator;
        }
    }
    return scaled;
}

const char* ScreenDirectionName(note4::display::DisplayOrientation orientation) {
    using Orientation = note4::display::DisplayOrientation;
    switch (orientation) {
        case Orientation::Portrait: return Tr(Text::Portrait);
        case Orientation::Inverted: return Tr(Text::LandscapeInverted);
        case Orientation::PortraitInverted: return Tr(Text::PortraitInverted);
        default: return Tr(Text::Landscape);
    }
}

constexpr std::array<Note4TestId, 7> kTestOrder = {
    Note4TestId::kRf, Note4TestId::kAudio, Note4TestId::kRtc,
    Note4TestId::kCharge, Note4TestId::kLed, Note4TestId::kButtons,
    Note4TestId::kNfc};

constexpr std::array<Text, 7> kTestShortNames = {
    Text::TestRf, Text::TestAudio, Text::TestRtc, Text::TestPower,
    Text::TestLed, Text::TestKeys, Text::TestNfc};

bool IsOpeningPunctuation(uint32_t cp) {
    constexpr uint32_t chars[] = {
        '(', '[', '{', 0x2018, 0x201c,
        0x3008, 0x300a, 0x300c, 0x300e, 0x3010, 0x3014,
        0xff08, 0xff3b, 0xff5b,
    };
    for (auto c : chars) if (c == cp) return true;
    return false;
}

bool IsClosingPunctuation(uint32_t cp) {
    constexpr uint32_t chars[] = {
        ')', ']', '}', ',', '.', ':', ';', '!', '?', 0x00b7,
        0x2014, 0x2019, 0x201d, 0x2026,
        0x3001, 0x3002, 0x3009, 0x300b, 0x300d, 0x300f, 0x3011, 0x3015,
        0xff01, 0xff09, 0xff0c, 0xff0e, 0xff1a, 0xff1b, 0xff1f, 0xff3d, 0xff5d,
    };
    for (auto c : chars) if (c == cp) return true;
    return false;
}

bool CanBreakBetween(uint32_t left, uint32_t right) {
    if (IsOpeningPunctuation(left) || IsClosingPunctuation(right) || left == 0xa0 || right == 0xa0)
        return false;
    return left == ' ' || right == ' ' || left == '-' ||
           note4::text::IsCjk(left) || note4::text::IsCjk(right);
}

}  // namespace

void UiEngine::DrawFittedText(Canvas& canvas, int x, int y, const char* text,
                                  int max_width, bool inverted) {
    canvas.TextFitted(x, y, text, max_width, inverted);
}

UiEngine::UiEngine(note4::display::DisplayService* display)
    : display_(display) {
    canvas_.Clear();
    ConfigureViewports();
}

void UiEngine::ConfigureViewports() {
    viewports_.Configure(kContentViewPort, {{0, kStatusHeight, canvas_.width(), canvas_.height() - kStatusHeight},
                                          nullptr, nullptr});
    viewports_.Configure(kStatusViewPort, {{0, 0, canvas_.width(), kStatusHeight},
        [](void* context, Canvas& canvas) {
            note4::ui::DrawStatusBar(canvas, static_cast<UiEngine*>(context)->status_);
        }, this});
}

void UiEngine::UseCanvasMode(bool portrait) {
    if (canvas_.portrait() == portrait) return;
    canvas_.SetPortrait(portrait);
    // Viewport bounds follow the canvas; both regions are redrawn in the new geometry.
    ConfigureViewports();
}

void UiEngine::BeginContent(bool portrait_capable) {
    UseCanvasMode(portrait_capable && display_ != nullptr && display_->portrait());
    sleep_surface_ = false;
    gray_frame_.reset();
    viewports_.Invalidate(kStatusViewPort);
    canvas_.SetClip({0, kStatusHeight, canvas_.width(), canvas_.height() - kStatusHeight});
    canvas_.Clear();
}

void UiEngine::UpdateStatus(const note4::ui::StatusBarState& state) {
    if (status_ == state) return;
    status_ = state;
    viewports_.Invalidate(kStatusViewPort);
}

void UiEngine::DrawFrame(const char* title, const char* footer, bool portrait_capable) {
    BeginContent(portrait_capable);
    const int width = canvas_.width();
    canvas_.UiText(16, kStatusHeight + 2, title, width - 32, Canvas::UiFace::Selected);
    canvas_.Line(16, kHeaderHeight - 1, width - 17, kHeaderHeight - 1);
    const int top = FooterTop();
    canvas_.Line(0, top, width - 1, top);
    // Design: hint groups (separated by two spaces) in the caption face on one line.
    // Leading groups stay left; the final group is pinned to the right edge.
    {
        constexpr auto kFace = Canvas::UiFace::Caption;
        const char* last = nullptr;
        for (const char* p = std::strstr(footer, "  "); p; p = std::strstr(p + 2, "  ")) last = p;
        char head[96] = {};
        const char* tail = nullptr;
        if (last) {
            const size_t length = static_cast<size_t>(last - footer);
            if (length < sizeof(head)) {
                std::memcpy(head, footer, length);
                tail = last;
                while (*tail == ' ') ++tail;
            }
        }
        const char* left = tail ? head : footer;
        const int left_width = canvas_.UiTextWidth(left, kFace);
        const int right_width = tail ? canvas_.UiTextWidth(tail, kFace) : 0;
        if (left_width + right_width + (tail ? 6 : 0) <= width - 16) {
            const int y = top + (canvas_.height() - top - Canvas::UiTextHeight(kFace)) / 2;
            canvas_.UiText(8, y, left, width - 16, kFace);
            if (tail) canvas_.UiText(width - 8 - right_width, y, tail, right_width, kFace);
            return;
        }
    }
    if (!canvas_.portrait() || canvas_.TextWidth(footer) <= width - 16) {
        canvas_.TextFitted(8, top + 8, footer, width - 16);
        return;
    }
    // Split between hint groups (two spaces) when the first part fits; otherwise wrap.
    const char* split = nullptr;
    for (const char* p = std::strstr(footer, "  "); p; p = std::strstr(p + 2, "  ")) {
        char head[96];
        const size_t length = static_cast<size_t>(p - footer);
        if (length >= sizeof(head)) break;
        std::memcpy(head, footer, length);
        head[length] = '\0';
        if (canvas_.TextWidth(head) > width - 16) break;
        split = p;
    }
    if (!split) {
        WrapText(8, top + 3, footer, width - 16, 16, 2);
        return;
    }
    char head[96];
    std::memcpy(head, footer, static_cast<size_t>(split - footer));
    head[split - footer] = '\0';
    canvas_.Text(8, top + 3, head);
    const char* rest = split;
    while (*rest == ' ') ++rest;
    canvas_.TextFitted(8, top + 19, rest, width - 16);
}

note4::ui::Rect UiEngine::BeginPage(const char* title, const char* footer, bool portrait_capable) {
    DrawFrame(title, footer, portrait_capable);
    const int top = FooterTop();
    const note4::ui::Rect body(0, kHeaderHeight, canvas_.width(), top - kHeaderHeight);
    canvas_.SetClip(body);
    return body;
}

namespace note4::ui {

PageShell::PageShell(UiEngine& engine, Canvas& canvas, Rect body, const PageSpec& spec)
    : engine_(&engine), canvas_(canvas), body_(body), committed_(false), quiet_title_(spec.quiet_title),
      badge_tone_(spec.badge_tone), header_height_(spec.compact_title ? 44 : kHeaderHeight) {
    body_ = {body.x, header_height_, body.width, body.bottom() - header_height_};
    const auto saved_clip = body_;
    canvas_.SetClip({0, kStatusHeight, canvas_.width(), kHeaderHeight - kStatusHeight});
    canvas_.FillRect(0, kStatusHeight, canvas_.width(), kHeaderHeight - kStatusHeight, !quiet_title_);
    if (quiet_title_) {
        canvas_.Line(16, header_height_ - 1, canvas_.width() - 17, header_height_ - 1);
    }
    const int padding = badge_tone_ == BadgeTone::Plain ? 0 : 8;
    const auto badge_face = badge_tone_ == BadgeTone::Plain ? Canvas::UiFace::Label : Canvas::UiFace::Caption;
    const int badge_width = spec.badge && spec.badge[0]
        ? std::min(canvas_.UiTextWidth(spec.badge, badge_face) + padding, canvas_.width() / 3) : 0;
    const int margin = quiet_title_ ? 16 : 10;
    const int meter_width = spec.progress_valid ? (canvas_.portrait() ? 52 : 80) : 0;
    const int title_width = canvas_.width() - margin * 2 - (badge_width ? badge_width + 12 : 0) -
        (meter_width ? meter_width + 12 : 0);
    if (spec.title && spec.title[0]) {
        const auto face = spec.compact_title ? Canvas::UiFace::Compact : Canvas::UiFace::Selected;
        const int ink_width = std::min(canvas_.UiTextWidth(spec.title, face), title_width);
        const int x = margin + (spec.center_title ? (title_width - ink_width) / 2 : 0);
        canvas_.UiText(x, spec.compact_title ? 24 : 26, spec.title, title_width, face, !quiet_title_);
    }
    if (meter_width) {
        const int x = margin + title_width + 12;
        const int y = kStatusHeight + (header_height_ - kStatusHeight) / 2;
        canvas_.Line(x, y, x + meter_width - 1, y, quiet_title_);
        canvas_.FillRect(x, y - 1, meter_width * spec.progress_per_mille / 1000, 3, quiet_title_);
    }
    canvas_.SetClip(saved_clip);
    if (spec.badge != nullptr && spec.badge[0] != '\0') {
        DrawBadge(spec.badge);
    }
}

PageShell::PageShell(PageShell&& other) noexcept
    : engine_(other.engine_), canvas_(other.canvas_),
      body_(other.body_), committed_(other.committed_), quiet_title_(other.quiet_title_),
      badge_tone_(other.badge_tone_), header_height_(other.header_height_) {
    other.committed_ = true;
}

PageShell::~PageShell() {
    if (!committed_) {
        canvas_.ResetClip();
    }
}

int PageShell::width() const { return canvas_.width(); }
int PageShell::height() const { return canvas_.height(); }
bool PageShell::portrait() const { return canvas_.portrait(); }
int PageShell::dy() const { return (canvas_.height() - 300) / 2; }
int PageShell::center_y(int landscape_y) const { return landscape_y + dy(); }

void PageShell::DrawBadge(const char* text) {
    if (text == nullptr || text[0] == '\0') return;
    const auto saved_clip = canvas_.clip();
    canvas_.SetClip({0, kStatusHeight, canvas_.width(), header_height_ - kStatusHeight});
    const int max_width = canvas_.width() / 3;
    const int padding = badge_tone_ == BadgeTone::Plain ? 0 : 8;
    // Plain counters ("1/2") use the 16px regular label; outlined/solid badges stay 14px.
    const bool plain = badge_tone_ == BadgeTone::Plain;
    const auto face = plain ? Canvas::UiFace::Label : Canvas::UiFace::Caption;
    const int text_w = std::min(canvas_.UiTextWidth(text, face), max_width - padding);
    const int x = canvas_.width() - (quiet_title_ ? 16 : 12) - text_w - padding;
    const bool warning = badge_tone_ == BadgeTone::Warning;
    const int badge_y = header_height_ == 44 ? 25 : 29;
    const int badge_height = header_height_ == 44 ? 18 : 20;
    if (badge_tone_ != BadgeTone::Plain) {
        canvas_.FillRect(x, badge_y, text_w + padding, badge_height, warning);
        canvas_.Rect(x, badge_y, text_w + padding, badge_height, true);
    }
    // Label and Selected/Compact titles share a baseline: Label sits 2px above Caption.
    const int text_y = badge_y + (plain ? -1 : 1);
    canvas_.UiText(x + padding / 2, text_y, text, text_w, face, plain ? !quiet_title_ : warning);
    canvas_.SetClip(saved_clip);
}

void PageShell::DrawScrollbar(size_t visible_count, size_t total_count, size_t first_index,
                              int start_y, int track_height) {
    if (total_count <= visible_count || visible_count == 0 || body_.IsEmpty()) return;
    const int requested_y = (start_y >= 0) ? start_y : body_.y;
    const int requested_h = (track_height > 0) ? track_height : body_.height;
    const int sy = std::max(requested_y, body_.y);
    const int64_t bottom = std::min<int64_t>(body_.bottom(), int64_t(requested_y) + requested_h);
    if (bottom <= sy) return;
    const int track_h = static_cast<int>(bottom - sy);
    const int thumb_h = std::min(track_h, std::max(8, ScaleFraction(track_h, visible_count, total_count)));
    const size_t max_first = total_count - visible_count;
    const int travel = track_h - thumb_h;
    const int thumb_offset = travel > 0 ? ScaleFraction(travel, std::min(first_index, max_first), max_first) : 0;
    const int line_x = canvas_.width() - 9;
    canvas_.Line(line_x, sy, line_x, sy + track_h - 1);
    canvas_.FillRect(line_x - 2, sy + thumb_offset, 5, thumb_h, true);
}

esp_err_t PageShell::Commit(bool full_refresh) {
    if (committed_ || engine_ == nullptr) return ESP_ERR_INVALID_STATE;
    committed_ = true;
    canvas_.ResetClip();
    return full_refresh ? engine_->RefreshFull() : engine_->RefreshAuto();
}

}  // namespace note4::ui

note4::ui::PageShell UiEngine::EnterPage(const note4::ui::PageSpec& spec) {
    const auto body = BeginPage("", spec.footer, spec.portrait_capable);
    return note4::ui::PageShell(*this, canvas_, body, spec);
}

int UiEngine::WrapText(int x, int y, const char* text, int max_width, int line_height,
                            int max_lines, bool center, bool inverted) {
    if (!text || max_width <= 0 || max_lines <= 0) return 0;
    const char* cursor = text;
    int lines = 0;
    while (lines < max_lines && *cursor) {
        while (*cursor == ' ') ++cursor;
        if (!*cursor) break;
        const int line_y = y + lines * line_height;
        if (lines + 1 == max_lines) {
            // The last permitted line is ellipsized instead of overflowing.
            if (center && canvas_.TextWidth(cursor) <= max_width)
                canvas_.Text(x + (max_width - canvas_.TextWidth(cursor)) / 2, line_y, cursor, 1, inverted);
            else canvas_.TextFitted(x, line_y, cursor, max_width, inverted);
            ++lines;
            break;
        }
        char buffer[128];
        size_t length = 0;
        const char* scan = cursor;
        const char* break_after = nullptr;
        bool overflow = false;
        while (*scan) {
            const char* next = scan;
            const auto cp = note4::ui::NextUtf8(next);
            const size_t add = static_cast<size_t>(next - scan);
            if (length + add >= sizeof(buffer)) { overflow = true; break; }
            std::memcpy(buffer + length, scan, add);
            buffer[length + add] = '\0';
            if (length && canvas_.TextWidth(buffer) > max_width) { overflow = true; break; }
            length += add;
            scan = next;
            // Latin text breaks after spaces/hyphens; CJK text obeys kinsoku rules.
            if (*scan) {
                const char* peek = scan;
                const auto next_cp = note4::ui::NextUtf8(peek);
                if (CanBreakBetween(cp, next_cp)) break_after = scan;
            }
        }
        const char* end = !overflow ? scan : break_after ? break_after : scan;
        size_t count = static_cast<size_t>(end - cursor);
        while (count && cursor[count - 1] == ' ') --count;
        std::memcpy(buffer, cursor, count);
        buffer[count] = '\0';
        const int left = center ? x + (max_width - canvas_.TextWidth(buffer)) / 2 : x;
        canvas_.Text(left, line_y, buffer, 1, inverted);
        cursor = end;
        ++lines;
    }
    return lines;
}

esp_err_t UiEngine::ShowSplash() {
    BeginContent();
    canvas_.FillRect(0, kStatusHeight, 400, 4, true);
    canvas_.FillRect(0, 292, 400, 8, true);
    canvas_.TextCentered(58, "NOTE4", 2);
    canvas_.Line(72, 98, 327, 98);
    canvas_.TextCentered(118, Tr(Text::PocketEpaperTerminal), 1);
    canvas_.TextCentered(154, Tr(Text::ReadClockConnect), 1);
    canvas_.TextCentered(184, Tr(Text::DisplayGray), 1);
    canvas_.TextCentered(236, "OPEN PLATFORM", 1);
    return RefreshFull();
}

esp_err_t UiEngine::ShowRecovery() {
    // Reuse the system canvas and release any retained gray frame.
    DrawFrame(Tr(Text::RecoveryTitle), Tr(Text::NavRecovery));
    canvas_.TextCentered(100, Tr(Text::RecoveryMessage), 1);
    canvas_.TextCentered(140, Tr(Text::OkRetry), 1);
#if CONFIG_NOTE4_ENABLE_USB_CLI
    canvas_.TextCentered(196, Tr(Text::RecoveryUsb), 1);
#endif
    return RefreshFull();
}

esp_err_t UiEngine::ShowMenu(const char* title,
                                  const char* const* items, size_t count,
                                  size_t selected, const char* footer,
                                  bool full_refresh, const MenuRowState* states) {
    if (items == nullptr || count == 0 || selected >= count) {
        return ESP_ERR_INVALID_ARG;
    }
    auto page = EnterPage(note4::ui::PageSpec().Title(title).QuietTitle().Footer(footer));
    const int width = page.width();
    const int kListHeight = page.height() - (page.portrait() ? 100 : 92);  // 208 px in landscape
    const size_t visible = std::min<size_t>(count, page.portrait() ? 11 : 8);
    const size_t first = selected >= visible ? selected - visible + 1 : 0;
    const int row_height = std::min(42, kListHeight / static_cast<int>(visible));
    const int box_height = std::min(34, row_height - 2);
    const int start_y = 52;
    for (size_t row = 0; row < visible; ++row) {
        const size_t i = first + row;
        const int y = start_y + static_cast<int>(row) * row_height;
        const bool active = i == selected && (!states || states[i].available);
        note4::ui::DrawFocusRail(canvas_, {16, y, width - 32, box_height}, active);
        const char* status = states ? states[i].status : nullptr;
        const int status_width = canvas_.UiTextWidth(status, Canvas::UiFace::Caption);
        canvas_.UiText(28, y + (box_height - 22) / 2, items[i], width - 56 - (status_width ? status_width + 12 : 0),
                       note4::ui::FocusTextFace(active));
        if (status_width) canvas_.UiText(width - 28 - status_width, y + (box_height - 18) / 2,
                                       status, status_width, Canvas::UiFace::Caption);
    }
    page.DrawScrollbar(visible, count, first, start_y, kListHeight);
    return page.Commit(full_refresh);
}

esp_err_t UiEngine::ShowClock(const note4::time::DateTime& value,
                                   bool full_refresh, const char* source,
                                   bool calendar_valid) {
    auto page = EnterPage(note4::ui::PageSpec().Title(Tr(Text::Clock)).Footer(Tr(Text::NavSetBackOff)));
    const int dy = page.dy();  // centers the landscape layout in portrait
    char line[32] = {};
    if (calendar_valid) {
        std::snprintf(line, sizeof(line), "%04d-%02d-%02d", value.year,
                      value.month, value.day);
    } else {
        std::snprintf(line, sizeof(line), "%s", Tr(Text::TimeNotSet));
    }
    canvas_.TextCentered(92 + dy, line, 2);
    std::snprintf(line, sizeof(line), "%02d:%02d", value.hour, value.minute);
    canvas_.TextCentered(154 + dy, line, 3);
    canvas_.TextCentered(224 + dy, source, 1);
    return page.Commit(full_refresh);
}

esp_err_t UiEngine::ShowSettings(const note4::app::SettingsController& settings, const char* status,
                                      bool full_refresh) {
    const bool languages = settings.page() == note4::app::SettingsPage::Language;
    const bool rotating = !languages && (settings.selected() == settings.option_count() - 3 ||
        settings.selected() == settings.option_count() - 2);
    auto page = EnterPage(note4::ui::PageSpec()
        .Title(Tr(languages ? Text::Language : Text::Settings))
        .QuietTitle()
        .Footer(Tr(languages ? Text::NavApplyBack : rotating ? Text::NavRotateBack : Text::NavChangeBack)));
    const int width = page.width(), height = page.height();
    const bool portrait = page.portrait();
    const auto count = languages ? note4::i18n::LanguageCount() : settings.option_count();
    for (std::size_t i = 0; i < count; ++i) {
        // Portrait has spare height, so rows are taller than the landscape 34/42 px pitch.
        const int pitch = portrait ? (count > 4 ? 46 : 54) : (count > 4 ? 34 : 42);
        const int y = 54 + static_cast<int>(i) * pitch;
        const bool selected = settings.selected() == i;
        note4::ui::DrawFocusRail(canvas_, {16, y, width - 32, pitch - 2}, selected);
        canvas_.Line(28, y + pitch - 2, width - 17, y + pitch - 2);
        const bool language_option = !languages && note4::i18n::LanguageCount() > 1 && i == 0;
        const bool digit_option = !languages && i == count - 1;
        const bool sleep_orientation_option = !languages && i == count - 2;
        const bool orientation_option = !languages && i == count - 3;
        const char* label = languages ? note4::i18n::LanguageName(static_cast<note4::i18n::Language>(i)) :
            Tr(digit_option ? Text::DateFont : sleep_orientation_option ? Text::LockOrientation : orientation_option ? Text::ScreenOrientation :
                language_option ? Text::Language : Text::AutoShowcase);
        const char* value = languages ? (static_cast<note4::i18n::Language>(i) == note4::i18n::CurrentLanguage() ? "*" : "") :
            language_option ? note4::i18n::LanguageName(note4::i18n::CurrentLanguage()) :
            digit_option ? note4::ui::DigitStyleName(digit_style()) :
            sleep_orientation_option ? Tr(sleep_portrait_ ? Text::Portrait : Text::Landscape) :
            orientation_option ? ScreenDirectionName(display_->orientation()) :
            Tr(settings.auto_showcase() ? Text::On : Text::Off);
        // Reserve the measured value width so translated labels never collide in portrait.
        const int text_y = y + (pitch - 18) / 2;
        const int value_x = width - 28 - canvas_.UiTextWidth(value, Canvas::UiFace::Caption);
        canvas_.UiText(28, text_y, label, std::max(0, value_x - 28 - 12),
                       note4::ui::FocusTextFace(selected));
        canvas_.UiText(value_x, text_y + 2, value, width - 28 - value_x, Canvas::UiFace::Caption);
    }
    if (count < 4) WrapText(16, portrait ? height - 118 : 220, Tr(languages ||
        (note4::i18n::LanguageCount() > 1 && settings.selected() == 0) ?
        Text::LanguageHint : Text::ShowcaseIdle), width - 32, 18, portrait ? 2 : 1);
    canvas_.TextFitted(16, height - (portrait ? 62 : 54), status, width - 32);
    return page.Commit(full_refresh);
}

esp_err_t UiEngine::ShowConnectivity(const char* state,
                                          const char* status,
                                          const char* passkey,
                                          size_t selected,
                                          bool full_refresh) {
    DrawFrame(Tr(Text::PhoneConnection), Tr(Text::NavSelectBack));
    canvas_.Text(24, 58, "BLE:");
    canvas_.TextFitted(64, 58, state == nullptr ? Tr(Text::Unknown) : state, 312);
    if (passkey != nullptr) {
        canvas_.TextCentered(80, Tr(Text::EnterCodeOnPhone));
        canvas_.TextCentered(100, passkey, 2);
    } else {
        canvas_.TextFitted(24, 84, Tr(Text::PairNewPhoneHint), 352);
        canvas_.TextFitted(24, 108, Tr(Text::PairingWindow), 352);
    }
    const char* kActions[] = {
        Tr(Text::PairNewPhone), Tr(Text::FetchTestDocument), Tr(Text::ForgetTrustedPhone), Tr(Text::ConnectionSettings)};
    for (size_t i = 0; i < std::size(kActions); ++i) {
        const int y = 140 + static_cast<int>(i) * 26;
        const bool focused = i == selected;
        note4::ui::DrawFocusRail(canvas_, {20, y, 360, 24}, focused);
        canvas_.UiText(32, y + 3, kActions[i], 336, note4::ui::FocusTextFace(focused));
    }
    DrawFittedText(canvas_, 24, 248, status == nullptr ? "" : status, 352);
    return full_refresh ? RefreshFull()
                        : RefreshAuto();
}

esp_err_t UiEngine::ShowSceneInfo(const char* title, const char* mode,
                                       const char* format, size_t bytes,
                                       int64_t elapsed_ms, esp_err_t result,
                                       bool full_refresh) {
    DrawFrame(Tr(Text::DisplayGallery), Tr(Text::NavReturnBack));
    canvas_.Text(20, 54, title, 2);
    canvas_.Line(20, 92, 379, 92);
    canvas_.Text(28, 112, Tr(Text::RefreshMode));
    canvas_.Text(184, 112, mode);
    canvas_.Text(28, 142, Tr(Text::PixelFormat));
    canvas_.Text(184, 142, format);
    char line[64];
    std::snprintf(line, sizeof(line), Tr(Text::ByteCount),
                  static_cast<unsigned>(bytes));
    canvas_.Text(184, 172, line);
    canvas_.Text(28, 172, Tr(Text::FrameBuffer));
    std::snprintf(line, sizeof(line), "%lld ms",
                  static_cast<long long>(elapsed_ms));
    canvas_.Text(184, 202, line);
    canvas_.Text(28, 202, Tr(Text::LastTime));
    std::snprintf(line, sizeof(line), "%s", esp_err_to_name(result));
    canvas_.Text(184, 232, line);
    canvas_.Text(28, 232, Tr(Text::ResultLabel));
    return full_refresh ? RefreshFull() : RefreshAuto();
}

const char* UiEngine::StateText(Note4TestState state) {
    switch (state) {
        case Note4TestState::kRunning: return Tr(Text::Run);
        case Note4TestState::kPass: return Tr(Text::Pass);
        case Note4TestState::kFail: return Tr(Text::Fail);
        case Note4TestState::kSkipped: return Tr(Text::Skip);
        default: return Tr(Text::Wait);
    }
}

void UiEngine::DrawTestStrip(
    Note4TestId current,
    const std::array<Note4TestState,
                     static_cast<size_t>(Note4TestId::kCount)>& states) {
    for (size_t i = 0; i < kTestOrder.size(); ++i) {
        const Note4TestId id = kTestOrder[i];
        const int left = static_cast<int>(i) * 400 /
                         static_cast<int>(kTestOrder.size());
        const int right = static_cast<int>(i + 1) * 400 /
                          static_cast<int>(kTestOrder.size());
        const int width = right - left;
        const bool selected = id == current;
        if (selected) {
            canvas_.FillRect(left, kHeaderHeight, width, kTestStripHeight,
                             true);
        } else {
            canvas_.Rect(left, kHeaderHeight, width, kTestStripHeight);
        }
        const char* name = Tr(kTestShortNames[i]);
        const char* state = StateText(states[static_cast<size_t>(id)]);
        canvas_.Text(left + (width - canvas_.TextWidth(name)) / 2,
                     kHeaderHeight + 2, name, 1, selected);
        canvas_.Text(left + (width - canvas_.TextWidth(state)) / 2,
                     kHeaderHeight + 20, state, 1, selected);
    }
}

esp_err_t UiEngine::ShowTestMenu(
    size_t selected,
    const std::array<Note4TestState,
                     static_cast<size_t>(Note4TestId::kCount)>& states,
    bool full_refresh) {
    const Note4TestId current = kTestOrder[std::min(selected, kTestOrder.size() - 1)];
    DrawFrame(Tr(Text::HardwareTests), Tr(Text::NavRunBack));
    DrawTestStrip(current, states);
    canvas_.Text(20, 92, Tr(kTestShortNames[std::min(selected, kTestOrder.size() - 1)]), 2);
    canvas_.Line(20, 126, 379, 126);
    canvas_.Text(20, 142, Tr(Text::PressOkTest));
    canvas_.Text(20, 176, Tr(Text::ResultLabel));
    canvas_.Text(116, 176, StateText(states[static_cast<size_t>(current)]));
    canvas_.Text(20, 212, Tr(Text::AllTestsAvailable));
    canvas_.Text(20, 232, Tr(Text::FromTestMenu));
    return full_refresh ? RefreshFull()
                        : RefreshAuto();
}

esp_err_t UiEngine::ShowTestUpdate(
    const Note4TestUpdate& update,
    const std::array<Note4TestState,
                     static_cast<size_t>(Note4TestId::kCount)>& states,
    bool force) {
    if (time_ == nullptr) return ESP_ERR_INVALID_STATE;
    const int64_t now = time_->MonotonicMicroseconds();
    const bool terminal = update.state == Note4TestState::kPass ||
                          update.state == Note4TestState::kFail ||
                          update.state == Note4TestState::kSkipped;
    if (!force && !terminal && now - last_update_us_ < kUpdateThrottleUs) {
        return ESP_OK;
    }
    last_update_us_ = now;

    DrawFrame(Tr(Text::HardwareTests), Tr(Text::NavTestCancel));
    DrawTestStrip(update.id, states);
    canvas_.FillRect(0, kHeaderHeight + kTestStripHeight, 400,
                     269 - kHeaderHeight - kTestStripHeight, false);
    DrawFittedText(canvas_, kTestContentLeft, 94, update.title, 284);
    canvas_.FillRect(308, 90, 76, 25, true);
    canvas_.Text(314, 95, StateText(update.state), 1, true);
    canvas_.Line(kTestContentLeft, 118, kTestContentRight, 118);
    DrawFittedText(canvas_, kTestContentLeft, 126, update.hint,
                   kTestContentRight - kTestContentLeft);
    for (size_t i = 0; i < update.details.size(); ++i) {
        DrawFittedText(canvas_, kTestContentLeft,
                       154 + static_cast<int>(i) * 26,
                       update.details[i].data(),
                       kTestContentRight - kTestContentLeft);
    }
    return RefreshAuto();
}

esp_err_t UiEngine::ShowTestSummary(
    const std::array<Note4TestState,
                     static_cast<size_t>(Note4TestId::kCount)>& states) {
    DrawFrame(Tr(Text::TestSummary), Tr(Text::NavReturnBackOff));
    int passed = 0;
    int failed = 0;
    int skipped = 0;
    for (Note4TestState state : states) {
        passed += state == Note4TestState::kPass ? 1 : 0;
        failed += state == Note4TestState::kFail ? 1 : 0;
        skipped += state == Note4TestState::kSkipped ? 1 : 0;
    }
    char line[64];
    std::snprintf(line, sizeof(line), Tr(Text::PassedCount), passed,
                  static_cast<int>(states.size()) - skipped);
    canvas_.TextCentered(52, line, 2);
    if (skipped) std::snprintf(line, sizeof(line), Tr(Text::FailedSkipped), failed, skipped);
    else std::snprintf(line, sizeof(line), Tr(Text::FailedCount), failed);
    canvas_.TextCentered(94, line, 1);
    for (size_t i = 0; i < kTestOrder.size(); ++i) {
        const int column = i < 4 ? 0 : 1;
        const int row = i < 4 ? static_cast<int>(i) : static_cast<int>(i - 4);
        const int x = 28 + column * 196;
        const int y = 132 + row * 30;
        const Note4TestId id = kTestOrder[i];
        canvas_.TextFitted(x, y, Tr(kTestShortNames[i]), 96);
        canvas_.Text(x + 104, y, StateText(states[static_cast<size_t>(id)]));
    }
    return RefreshFull();
}

esp_err_t UiEngine::ShowDeviceInfo(
    const note4::power::PowerSnapshot& power,
    const note4::system::SystemSnapshot& system, bool full_refresh) {
    DrawFrame(Tr(Text::DeviceInfo), Tr(Text::NavBackOff));
    char line[80];
    const char* labels[] = {"MCU", Tr(Text::DisplayLabel), "FLASH / PSRAM", "WI-FI MAC",
                            "RTC / NFC", Tr(Text::BatteryLabel), Tr(Text::UsbCharge)};
    const int ys[] = {54, 84, 114, 144, 174, 204, 234};
    for (int i = 0; i < 7; ++i) {
        canvas_.Text(18, ys[i], labels[i]);
    }
    canvas_.Text(176, ys[0], system.capabilities.chip_model.data());
    canvas_.Text(176, ys[1], "400x300 1/4bpp");
    std::snprintf(line, sizeof(line), "%lu MB / %lu MB",
                  static_cast<unsigned long>(system.diagnostics.flash_bytes /
                                             (1024 * 1024)),
                  static_cast<unsigned long>(system.diagnostics.psram_bytes /
                                             (1024 * 1024)));
    canvas_.Text(176, ys[2], line);
    std::snprintf(line, sizeof(line), "%02X:%02X:%02X:%02X:%02X:%02X",
                  system.wifi_mac[0], system.wifi_mac[1], system.wifi_mac[2],
                  system.wifi_mac[3], system.wifi_mac[4], system.wifi_mac[5]);
    canvas_.Text(176, ys[3], line);
    std::snprintf(line, sizeof(line), "%s / %s",
                  system.capabilities.rtc ? Tr(Text::Ready) : "N/A",
                  system.capabilities.nfc ? Tr(Text::Ready) : "N/A");
    canvas_.Text(176, ys[4], line);
    std::snprintf(line, sizeof(line), "%u%%  %u mV",
                  power.battery_percent, power.battery_mv);
    canvas_.Text(176, ys[5], power.battery_valid ? line : Tr(Text::NotAvailable));
    std::snprintf(line, sizeof(line), "%s / %s",
                  power.external_power_present ? Tr(Text::UsbIn) : Tr(Text::UsbOut),
                  power.charging ? Tr(Text::Charging) : Tr(Text::Idle));
    canvas_.Text(176, ys[6], line);
    return full_refresh ? RefreshFull() : RefreshAuto();
}

esp_err_t UiEngine::ShowAbout(bool full_refresh) {
    DrawFrame(Tr(Text::About), Tr(Text::NavBackOff));
    canvas_.TextCentered(54, Tr(Text::Note4Platform), 1);
    canvas_.TextCentered(88, Tr(Text::OpenSourceEpaper), 1);
    canvas_.Line(44, 118, 355, 118);
    canvas_.TextCentered(138, "COPYRIGHT (C) 2026", 1);
    canvas_.TextCentered(164, "Tinnci", 2);
    canvas_.TextCentered(210, Tr(Text::MitLicense), 1);
    canvas_.TextCentered(238, "Tinnci / GitHub", 1);
    return full_refresh ? RefreshFull() : RefreshAuto();
}

esp_err_t UiEngine::RefreshFull() {
    viewports_.Invalidate(kContentViewPort, true);
    return RefreshPending();
}

esp_err_t UiEngine::RefreshAuto() {
    viewports_.Invalidate(kContentViewPort);
    return RefreshPending();
}

esp_err_t UiEngine::RefreshPending() {
    if (display_ == nullptr) return ESP_ERR_INVALID_STATE;
    if (sleep_surface_) return ESP_OK;
    const auto update = viewports_.Compose(canvas_);
    if (!update.pending) return ESP_OK;
    esp_err_t result;
    if (gray_frame_) {
        OverlayGrayStatus();
        // The driver owns the required OTP-white base; do not refresh it twice.
        canvas_.ResetClip();
        canvas_.Clear();
        canvas_.SetClip({0, 0, 400, kStatusHeight});
        note4::ui::DrawStatusBar(canvas_, status_);
        canvas_.SetClip({0, kStatusHeight, 400, 300 - kStatusHeight});
        result = display_->Present4Bpp(note4::display::DisplayIntent::Quality, gray_frame_.get(),
                                       note4::display::DisplayService::kFrameBytes4Bpp);
    } else if (canvas_.portrait()) {
        result = display_->PresentPortrait1Bpp(update.quality
            ? note4::display::DisplayIntent::FullClean : note4::display::DisplayIntent::Auto,
            canvas_.data(), canvas_.size());
    } else {
        result = display_->Present1Bpp(update.quality
            ? note4::display::DisplayIntent::FullClean : note4::display::DisplayIntent::Auto,
            canvas_.data(), canvas_.size());
    }
    viewports_.Complete(result == ESP_OK);
    return result;
}

esp_err_t UiEngine::ShowImage1Bpp(const uint8_t* pixels, size_t size) {
    if (!pixels || size != canvas_.size()) return ESP_ERR_INVALID_SIZE;
    BeginContent();
    const size_t offset = kStatusHeight * Canvas::kStride;
    std::memcpy(canvas_.data() + offset, pixels + offset, size - offset);
    return RefreshFull();
}

esp_err_t UiEngine::ShowImagePatch(note4::display::Rect r,
                                       const uint8_t* pixels, size_t size) {
    if (gray_frame_) return ESP_ERR_INVALID_STATE;
    UseCanvasMode(false);
    if (!pixels || r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0 ||
        r.x >= 400 || r.y >= 300 || r.width > 400 - r.x || r.height > 300 - r.y)
        return ESP_ERR_INVALID_ARG;
    const size_t stride = (r.width + 7) / 8;
    if (size != stride * r.height) return ESP_ERR_INVALID_SIZE;
    canvas_.SetClip({0, kStatusHeight, 400, 300 - kStatusHeight});
    for (int y = 0; y < r.height; ++y) {
        for (int x = 0; x < r.width; ++x) {
            canvas_.Pixel(r.x + x, r.y + y,
                (pixels[y * stride + x / 8] & (0x80 >> (x & 7))) == 0);
        }
    }
    return RefreshAuto();
}

esp_err_t UiEngine::ShowImage4Bpp(const uint8_t* pixels, size_t size) {
    if (!pixels || size != note4::display::DisplayService::kFrameBytes4Bpp)
        return ESP_ERR_INVALID_SIZE;
    UseCanvasMode(false);
    if (!gray_frame_) gray_frame_.reset(new (std::nothrow) uint8_t[size]);
    if (!gray_frame_) return ESP_ERR_NO_MEM;
    std::memcpy(gray_frame_.get(), pixels, size);
    sleep_surface_ = false;
    viewports_.Invalidate(kStatusViewPort);
    return RefreshFull();
}

void UiEngine::ComposeViewportsForGray() {
    viewports_.Invalidate(kStatusViewPort);
    viewports_.Invalidate(kContentViewPort, true);
    viewports_.Compose(canvas_);
}

void UiEngine::OverlayGrayCanvasRect(note4::display::Rect region) {
    if (!gray_frame_ || canvas_.portrait()) return;
    const int x0 = std::clamp(region.x, 0, Canvas::kWidth);
    const int y0 = std::clamp(region.y, 0, Canvas::kHeight);
    const int x1 = std::clamp(region.x + std::max(0, region.width), x0, Canvas::kWidth);
    const int y1 = std::clamp(region.y + std::max(0, region.height), y0, Canvas::kHeight);
    for (int y = y0; y < y1; ++y) {
        const uint8_t* src_row = canvas_.data() + static_cast<size_t>(y) * Canvas::kStride;
        uint8_t* dst_row = gray_frame_.get() + static_cast<size_t>(y) * (Canvas::kWidth / 2);
        for (int x = x0; x < x1; ++x) {
            const bool white = (src_row[x >> 3] & (0x80u >> (x & 7))) != 0;
            const uint8_t nibble = white ? 0x0fu : 0x00u;
            uint8_t& dst = dst_row[x >> 1];
            if ((x & 1) == 0) {
                dst = static_cast<uint8_t>((dst & 0x0fu) | (nibble << 4));
            } else {
                dst = static_cast<uint8_t>((dst & 0xf0u) | nibble);
            }
        }
    }
}

void UiEngine::OverlayGrayStatus() {
    OverlayGrayCanvasRect({0, 0, Canvas::kWidth, kStatusHeight});
}

esp_err_t UiEngine::ClearDisplay() {
    if (display_ == nullptr) return ESP_ERR_INVALID_STATE;
    gray_frame_.reset();
    gray2_frame_.reset();
    UseCanvasMode(false);
    canvas_.ResetClip();
    canvas_.Clear();
    // Blank sleep and failed-cover recovery must not receive status overlays.
    sleep_surface_ = true;
    return display_->Present1Bpp(note4::display::DisplayIntent::FullClean,
                                 canvas_.data(), canvas_.size());
}
