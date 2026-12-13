#include "note4_locale.h"
#include "ui_engine.h"
#include "note4_sleep_cover.h"
#include "unicode_text.h"
#include "utf8.h"
#include "focus_indicator.h"
#include "sticker_clock_digits.h"
#include "weather_icons_48.h"
#include "sdkconfig.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

using note4::i18n::CurrentLanguage;
using note4::i18n::Language;
using note4::i18n::Tr;
using note4::i18n::Text;

namespace {
using namespace note4::app;
using note4::sdk::TextStyle;
using note4::ui::WeatherIcon;
using note4::ui::WeatherIconForWmo;

constexpr Text kMonths[] = {Text::Jan, Text::Feb, Text::Mar, Text::Apr, Text::May, Text::Jun,
    Text::Jul, Text::Aug, Text::Sep, Text::Oct, Text::Nov, Text::Dec};
constexpr Text kWeekdays[] = {Text::Monday, Text::Tuesday, Text::Wednesday, Text::Thursday,
    Text::Friday, Text::Saturday, Text::Sunday};
constexpr Text kShortWeekdays[] = {Text::Mon, Text::Tue, Text::Wed, Text::Thu,
    Text::Fri, Text::Sat, Text::Sun};

#if CONFIG_NOTE4_ENABLE_READER
constexpr const char* kMidDot = " \xc2\xb7 ";
constexpr const char* kDegreeSign = "\xc2\xb0";
constexpr const char* kDegreeCelsius = "\xc2\xb0""C";
#else
constexpr const char* kMidDot = " / ";
constexpr const char* kDegreeSign = "C";
constexpr const char* kDegreeCelsius = "C";
#endif

constexpr unsigned kMaxVisibleTodoRows = 6;

// Both orientations keep Monday-first placement and a single, solid today marker.
void DrawMonthGrid(Canvas& canvas, const SleepCalendar& calendar, int today,
                   int left, int heading_y, int top, int column_width, int row_height) {
    constexpr Text weekdays[] = {Text::WeekMon, Text::WeekTue, Text::WeekWed, Text::WeekThu,
        Text::WeekFri, Text::WeekSat, Text::WeekSun};
    const int cell_width = column_width - 2;
    for (unsigned col = 0; col < 7; ++col) {
        const char* label = Tr(weekdays[col]);
        canvas.Text(left + col * column_width + (cell_width - canvas.TextWidth(label)) / 2,
                    heading_y, label);
    }
    char label[4];
    for (unsigned day = 1; day <= calendar.days; ++day) {
        const unsigned cell = calendar.first_weekday + day - 1;
        const int x = left + (cell % 7) * column_width;
        const int y = top + (cell / 7) * row_height;
        const bool active = static_cast<int>(day) == today;
        if (active) canvas.FillRect(x, y - 2, cell_width, 20, true);
        std::snprintf(label, sizeof(label), "%u", day);
        canvas.Text(x + (cell_width - canvas.TextWidth(label)) / 2, y, label, 1, active);
    }
}

void DrawLandscape(Canvas& canvas, unsigned variation) {
    const int sun_x = 265 + static_cast<int>(variation % 3) * 20;
    for (int y = -13; y <= 13; ++y) {
        for (int x = -13; x <= 13; ++x) {
            const int radius = x * x + y * y;
            if (radius <= 169 && radius >= 132) canvas.Pixel(sun_x + x, 65 + y, true);
        }
    }
    const int ridge[][2] = {{32, 133}, {86, 99}, {120, 118}, {185, 62}, {253, 121}, {294, 97}, {368, 133}};
    for (std::size_t i = 1; i < std::size(ridge); ++i)
        canvas.Line(ridge[i - 1][0], ridge[i - 1][1], ridge[i][0], ridge[i][1]);
    canvas.Line(185, 62, 177, 101);
    canvas.Line(177, 101, 198, 90);
    canvas.Line(198, 90, 216, 107);
    canvas.Line(32, 134, 368, 134);
    for (int row = 0; row < 4; ++row) {
        const int left = 64 + row * 23;
        canvas.Line(left, 141 + row * 7, 336 - row * 23, 141 + row * 7);
    }
}

void DrawCalendar(Canvas& canvas, const SleepCoverSnapshot& snapshot, const SleepCalendar& calendar) {
    const auto& date = snapshot.clock.value;
    if (!calendar.valid) {
        canvas.TextCentered(58, Tr(Text::TimeNotSet), 2);
        canvas.TextCentered(114, Tr(Text::SetClockForCalendar));
#if CONFIG_NOTE4_ENABLE_READER
        canvas.TextCentered(147, Tr(Text::SavedReadingBelow));
#endif
        return;
    }
    char line[40];
    std::snprintf(line, sizeof(line), Tr(Text::MonthYear), date.year, Tr(kMonths[date.month - 1]));
    canvas.Text(16, 32, line);
    canvas.LargeNumber(16, 64, date.day);
    canvas.Text(16, 130, Tr(kWeekdays[calendar.weekday]));
    std::snprintf(line, sizeof(line), Tr(Text::AsOfTime), date.hour, date.minute);
    canvas.Text(16, 152, line);
    DrawMonthGrid(canvas, calendar, date.day, 186, 32, 54, 28, 20);
}

#if CONFIG_NOTE4_ENABLE_READER
void DrawReading(Canvas& canvas, const SleepCoverSnapshot& snapshot) {
    canvas.Line(16, 175, 383, 175);
    canvas.Text(16, 183, Tr(Text::LastSavedReading));
    if (!snapshot.has_reading) {
        canvas.Text(16, 206, Tr(Text::MakeReadingTime));
        return;
    }
    const auto progress = std::min<uint16_t>(snapshot.reading.progress_per_mille, 1000);
    char label[24];
    std::snprintf(label, sizeof(label), "%u.%u%%", progress / 10, progress % 10);
    canvas.Text(384 - canvas.TextWidth(label), 183, label);
    auto title = snapshot.reading.book_id;
    title.back() = 0;
    note4::ui::DrawUtf8Line(canvas, 16, 205, title.data(), 368);
    canvas.Rect(16, 229, 368, 5);
    canvas.FillRect(17, 230, 366 * progress / 1000, 3, true);
}
#endif

// ---------------------------------------------------------------------------
// Muji / Swiss 3-Card Tactile Sticker Carousel Primitives
// ---------------------------------------------------------------------------

void DrawBitmapMsb(Canvas& canvas, int x, int y, int width, int height,
                   const uint8_t* data, std::size_t stride, bool inverted = false) {
    if (!data || width <= 0 || height <= 0) return;
    for (int row = 0; row < height; ++row) {
        const uint8_t* row_ptr = data + static_cast<std::size_t>(row) * stride;
        for (int col = 0; col < width; ++col) {
            if (row_ptr[col >> 3] & (0x80U >> (col & 7))) {
                canvas.Pixel(x + col, y + row, !inverted);
            }
        }
    }
}

void DrawCircle(Canvas& canvas, int cx, int cy, int r, bool filled, bool black = true) {
    const int r2 = r * r;
    const int inner2 = (r - 1) * (r - 1);
    for (int dy = -r; dy <= r; ++dy) {
        for (int dx = -r; dx <= r; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (filled) {
                if (d2 <= r2) canvas.Pixel(cx + dx, cy + dy, black);
            } else {
                if (d2 <= r2 && d2 >= inner2) canvas.Pixel(cx + dx, cy + dy, black);
            }
        }
    }
}

void DrawRoundedPill(Canvas& canvas, int x, int y, int w, int h, bool filled, bool black = true) {
    if (w <= 4 || h <= 4) return;
    const int r = std::min(h / 2, std::min(w / 2, 10));
    const int r2 = r * r;
    const int inner2 = (r - 1) * (r - 1);
    const int left_cx = x + r;
    const int right_cx = x + w - 1 - r;
    const int top_cy = y + r;
    const int bot_cy = y + h - 1 - r;
    for (int py = y; py < y + h; ++py) {
        for (int px = x; px < x + w; ++px) {
            const bool in_corner_x = (px < left_cx || px > right_cx);
            const bool in_corner_y = (py < top_cy || py > bot_cy);
            if (in_corner_x && in_corner_y) {
                const int cx = px < left_cx ? left_cx : right_cx;
                const int cy = py < top_cy ? top_cy : bot_cy;
                const int dx = px - cx;
                const int dy = py - cy;
                const int d2 = dx * dx + dy * dy;
                if (filled) {
                    if (d2 <= r2) canvas.Pixel(px, py, black);
                } else {
                    if (d2 <= r2 && d2 >= inner2) canvas.Pixel(px, py, black);
                }
            } else if (filled) {
                canvas.Pixel(px, py, black);
            } else if (px == x || px == x + w - 1 || py == y || py == y + h - 1) {
                canvas.Pixel(px, py, black);
            }
        }
    }
}

void DrawCarouselDots(Canvas& canvas, uint8_t active_card, uint8_t card_count = SleepCoverSnapshot::kCarouselCardCount) {
    const uint8_t count = card_count >= 1 && card_count <= SleepCoverSnapshot::kMaxCarouselCardCount
        ? card_count : SleepCoverSnapshot::kCarouselCardCount;
    const int cx = canvas.width() / 2;
    const int cy = canvas.height() - 18;
    const uint8_t active = active_card < count ? active_card : 0;
    const int span = static_cast<int>(count - 1) * 18;
    const int start_x = cx - span / 2;
    for (uint8_t i = 0; i < count; ++i) {
        DrawCircle(canvas, start_x + static_cast<int>(i) * 18, cy, 4, i == active, true);
    }
}

void DrawMiniBattery(Canvas& canvas, int right_x, int y, const note4::power::PowerSnapshot& power) {
    char pct[8];
    const bool valid = power.battery_valid && !power.battery_absent;
    const unsigned percent = valid ? std::min<unsigned>(power.battery_percent, 100) : 0;
    if (valid) {
        std::snprintf(pct, sizeof(pct), "%u%%", percent);
    } else {
        std::snprintf(pct, sizeof(pct), "--%%");
    }
    const int text_w = canvas.TextWidth(pct);
    const int text_x = right_x - text_w;
    canvas.Text(text_x, y, pct);

    // Compact minimalist 18x10 battery icon just left of the percentage.
    const int bx = text_x - 24;
    const int by = y + 3;
    canvas.Rect(bx, by, 17, 10, true);
    canvas.FillRect(bx + 17, by + 3, 2, 4, true);
    if (valid && percent > 0) {
        const int fill_w = std::max(1, static_cast<int>(13 * percent / 100));
        canvas.FillRect(bx + 2, by + 2, fill_w, 6, true);
    }
}

void DrawUtf8Centered(Canvas& canvas, int center_x, int y, const char* text, int max_w,
                      bool inverted = false, TextStyle style = TextStyle::Regular) {
    if (!text || !*text || max_w <= 0) return;
    const int w = std::min(canvas.TextWidth(text, 1, style), max_w);
    const int x = center_x - w / 2;
    note4::ui::DrawUtf8Line(canvas, x, y, text, max_w, inverted, style);
}

Text WeatherConditionText(uint8_t wmo) {
    if (wmo == 0) return Text::WeatherClear;
    if (wmo <= 3) return Text::WeatherCloudy;
    if (wmo <= 48) return Text::WeatherFog;
    if (wmo <= 57) return Text::WeatherDrizzle;
    if (wmo >= 95) return Text::WeatherStorm;
    if ((wmo >= 71 && wmo <= 77) || wmo == 85 || wmo == 86) return Text::WeatherSnow;
    if (wmo >= 80 && wmo <= 82) return Text::WeatherShowers;
    return Text::WeatherRain;
}

int RoundedCelsius(int16_t deci_celsius) {
    return deci_celsius >= 0 ? (deci_celsius + 5) / 10 : (deci_celsius - 5) / 10;
}

void DrawStickerClock(Canvas& canvas, int center_x, int y,
                      const note4::time::DateTime& dt, bool valid) {
    if (!valid) {
        // Architectural "--:--" placeholder aligned to the 68px clock metrics.
        const auto* colon = note4::ui::StickerClockGlyphFor(':');
        constexpr int kDashW = 34;
        constexpr int kGap = note4::ui::kStickerClockGap;
        const int colon_w = colon ? colon->width : 16;
        const int total_w = kDashW * 4 + colon_w + kGap * 4;
        int x = center_x - total_w / 2;
        const int bar_y = y + note4::ui::kStickerClockHeight / 2 - 4;
        for (int i = 0; i < 2; ++i) {
            canvas.FillRect(x, bar_y, kDashW, 7, true);
            x += kDashW + kGap;
        }
        if (colon) {
            DrawBitmapMsb(canvas, x, y, colon->width, note4::ui::kStickerClockHeight,
                          note4::ui::kStickerClockBitmapData + colon->offset, colon->stride);
        }
        x += colon_w + kGap;
        for (int i = 0; i < 2; ++i) {
            canvas.FillRect(x, bar_y, kDashW, 7, true);
            x += kDashW + kGap;
        }
        return;
    }

    char digits[6];
    std::snprintf(digits, sizeof(digits), "%02d:%02d", dt.hour, dt.minute);
    int total_w = 0;
    for (int i = 0; digits[i] != '\0'; ++i) {
        const auto* g = note4::ui::StickerClockGlyphFor(digits[i]);
        if (!g) continue;
        if (i > 0) total_w += note4::ui::kStickerClockGap;
        total_w += g->width;
    }
    int x = center_x - total_w / 2;
    for (int i = 0; digits[i] != '\0'; ++i) {
        const auto* g = note4::ui::StickerClockGlyphFor(digits[i]);
        if (!g) continue;
        DrawBitmapMsb(canvas, x, y, g->width, note4::ui::kStickerClockHeight,
                      note4::ui::kStickerClockBitmapData + g->offset, g->stride);
        x += g->width + note4::ui::kStickerClockGap;
    }
}

void DrawTopStrip(Canvas& canvas, const SleepCoverSnapshot& snapshot,
                  const SleepCalendar& calendar, bool show_time, bool show_alert_badge) {
    const int top_y = canvas.portrait() ? 14 : 12;
    if (show_time) {
        char hhmm[8];
        if (calendar.valid) {
            std::snprintf(hhmm, sizeof(hhmm), "%02d:%02d",
                          snapshot.clock.value.hour, snapshot.clock.value.minute);
        } else {
            std::snprintf(hhmm, sizeof(hhmm), "--:--");
        }
        canvas.Text(18, top_y, hhmm, 1, false, TextStyle::Bold);
    }
    if (show_alert_badge && snapshot.has_alert) {
        const char* badge = Tr(Text::StickerAutoAlert);
        const int badge_text_w = canvas.TextWidth(badge);
        const int pill_w = badge_text_w + 20;
        const int pill_h = 22;
        const int pill_x = canvas.width() - 16 - pill_w;
        const int pill_y = top_y - 3;
        DrawRoundedPill(canvas, pill_x, pill_y, pill_w, pill_h, true, true);
        note4::ui::DrawUtf8Line(canvas, pill_x + 10, pill_y + 3, badge, badge_text_w, true);
    } else {
        DrawMiniBattery(canvas, canvas.width() - 16, top_y, snapshot.power);
    }
}

void FormatDateLine(const SleepCoverSnapshot& snapshot, const SleepCalendar& calendar,
                    char* out, std::size_t out_size) {
    if (!calendar.valid) {
        std::snprintf(out, out_size, "%s", Tr(Text::TimeNotSet));
        return;
    }
    const auto& date = snapshot.clock.value;
    if (CurrentLanguage() == Language::Chinese) {
        std::snprintf(out, out_size, "%d\xe6\x9c\x88%d\xe6\x97\xa5 %s",
                      date.month, date.day, Tr(kShortWeekdays[calendar.weekday]));
    } else {
        std::snprintf(out, out_size, "%s%s%s %d",
                      Tr(kShortWeekdays[calendar.weekday]), kMidDot,
                      Tr(kMonths[date.month - 1]), date.day);
    }
}

void DrawWeatherPill(Canvas& canvas, const SleepCoverSnapshot& snapshot, int center_x, int y, int max_pill_w) {
    char label[128]{};
    WeatherIcon icon = WeatherIcon::CloudFog;
    if (snapshot.has_weather) {
        icon = WeatherIconForWmo(snapshot.weather_code);
        auto place = snapshot.weather_place;
        place.back() = '\0';
        const int temp_c = RoundedCelsius(snapshot.weather_deci_celsius);
        if (place[0] != '\0') {
            std::snprintf(label, sizeof(label), "%s %d%s %s",
                          place.data(), temp_c, kDegreeSign, Tr(WeatherConditionText(snapshot.weather_code)));
        } else {
            std::snprintf(label, sizeof(label), "%d%s %s",
                          temp_c, kDegreeSign, Tr(WeatherConditionText(snapshot.weather_code)));
        }
    } else if (snapshot.weather_line[0] != '\0') {
        auto copy = snapshot.weather_line;
        copy.back() = '\0';
        std::snprintf(label, sizeof(label), "%s", copy.data());
    } else {
        return;
    }

    const int max_text_w = std::max(24, max_pill_w - 46);
    const int text_w = std::min(canvas.TextWidth(label), max_text_w);
    const int pill_h = 30;
    const int pill_w = std::min(max_pill_w, 14 + 16 + 6 + text_w + 14);
    const int pill_x = center_x - pill_w / 2;
    DrawRoundedPill(canvas, pill_x, y, pill_w, pill_h, false, true);
    DrawBitmapMsb(canvas, pill_x + 12, y + 7, note4::ui::kWeatherIcon16Size,
                  note4::ui::kWeatherIcon16Size,
                  note4::ui::kWeatherIcons16[static_cast<std::size_t>(icon)],
                  note4::ui::kWeatherIcon16Stride);
    note4::ui::DrawUtf8Line(canvas, pill_x + 34, y + 7, label, pill_w - 46);
}

void DrawNextReminderLine(Canvas& canvas, const SleepCoverSnapshot& snapshot,
                          int center_x, int y, int max_w) {
    if (snapshot.has_todo) {
        const unsigned count = std::min<unsigned>(snapshot.todo.item_count, SleepCoverSnapshot::kMaxTodoItems);
        unsigned open_count = 0;
        const SleepCoverSnapshot::TodoItem* first_open = nullptr;
        for (unsigned i = 0; i < count; ++i) {
            if (!snapshot.todo.items[i].completed) {
                if (!first_open) first_open = &snapshot.todo.items[i];
                ++open_count;
            }
        }
        if (count == 0) {
            DrawUtf8Centered(canvas, center_x, y, Tr(Text::StickerTodoEmpty), max_w);
            return;
        }
        if (open_count == 0) {
            DrawUtf8Centered(canvas, center_x, y, Tr(Text::StickerTodoAllDone), max_w);
            return;
        }

        auto item_text = first_open->text;
        item_text.back() = '\0';
        char prefix[88]{};
        std::snprintf(prefix, sizeof(prefix), "%s%s%s",
                      Tr(Text::StickerTodoPrefix), kMidDot, item_text.data());

        char suffix[24]{};
        if (open_count > 1 || snapshot.todo.has_more_items) {
            const unsigned display_n =
                CurrentLanguage() == Language::Chinese ? open_count : (open_count > 1 ? open_count - 1 : 1);
            char count_part[20]{};
            std::snprintf(count_part, sizeof(count_part), Tr(Text::StickerMoreCount), display_n);
            std::snprintf(suffix, sizeof(suffix), " %s", count_part);
        }

        if (suffix[0] == '\0') {
            DrawUtf8Centered(canvas, center_x, y, prefix, max_w);
            return;
        }
        const int suffix_w = canvas.TextWidth(suffix);
        const int avail_prefix_w = std::max(0, max_w - suffix_w);
        const int actual_prefix_w = std::min(canvas.TextWidth(prefix), avail_prefix_w);
        const int total_w = actual_prefix_w + suffix_w;
        const int start_x = center_x - total_w / 2;
        note4::ui::DrawUtf8Line(canvas, start_x, y, prefix, avail_prefix_w);
        note4::ui::DrawUtf8Line(canvas, start_x + actual_prefix_w, y, suffix, suffix_w);
        return;
    }

    if (snapshot.has_alert && snapshot.alert.title[0] != '\0') {
        auto title = snapshot.alert.title;
        title.back() = '\0';
        DrawUtf8Centered(canvas, center_x, y, title.data(), max_w);
    }
}

void DrawStickerCheckbox(Canvas& canvas, int x, int y, bool completed, uint8_t priority);

void FormatTimerMmSs(uint32_t seconds, char* out, std::size_t out_size) {
    const unsigned mins = static_cast<unsigned>(seconds / 60U);
    const unsigned secs = static_cast<unsigned>(seconds % 60U);
    if (mins >= 60U) {
        std::snprintf(out, out_size, "%u:%02u:%02u", mins / 60U, mins % 60U, secs);
    } else {
        std::snprintf(out, out_size, "%02u:%02u", mins, secs);
    }
}

void DrawTelemetryWhisper(Canvas& canvas, const SleepCoverSnapshot& snapshot, int right_x, int y) {
    char info[48]{};
    const bool has_temp = snapshot.panel_temp_deci_c != -32768 &&
                          snapshot.panel_temp_deci_c >= -400 &&
                          snapshot.panel_temp_deci_c <= 850;
    const bool has_batt = snapshot.power.battery_valid && !snapshot.power.battery_absent;
    const unsigned pct = has_batt ? std::min<unsigned>(snapshot.power.battery_percent, 100U) : 0U;
    const char* mute_tag = snapshot.audio_muted ? " [M]" : "";
    if (has_temp && has_batt) {
        std::snprintf(info, sizeof(info), "%d%s %u%%%s",
                      RoundedCelsius(snapshot.panel_temp_deci_c), kDegreeCelsius, pct, mute_tag);
    } else if (has_batt) {
        std::snprintf(info, sizeof(info), "%u%%%s", pct, mute_tag);
    } else if (has_temp) {
        std::snprintf(info, sizeof(info), "%d%s%s",
                      RoundedCelsius(snapshot.panel_temp_deci_c), kDegreeCelsius, mute_tag);
    } else if (snapshot.audio_muted) {
        std::snprintf(info, sizeof(info), "[M]");
    }
    if (info[0] != '\0') {
        const int w = canvas.TextWidth(info);
        note4::ui::DrawUtf8Line(canvas, right_x - w, y, info, w);
    }
}

void DrawStickerCardClockLandscape(Canvas& canvas, const SleepCoverSnapshot& snapshot,
                                   const SleepCalendar& calendar) {
    // Hardware-accurate 4:3 (400 x 300, 120 PPI) editorial refrigerator layout:
    //   Top-left:  68px geometric HH:MM + date line below
    //   Top-right: 48x48 weather icon + bold temp + place/condition
    //   Middle:    1px architectural hairline rule
    //   Bottom-left:  Top 3 crisp CJK To-Do checkboxes (or alert/quote)
    //   Bottom-right: Dynamic high-contrast HA status pill / timer + dots & telemetry
    DrawStickerClock(canvas, 118, 20, snapshot.clock.value, calendar.valid);

    char date_line[48]{};
    FormatDateLine(snapshot, calendar, date_line, sizeof(date_line));
    note4::ui::DrawUtf8Line(canvas, 20, 100, date_line, 212);

    if (snapshot.has_weather) {
        const WeatherIcon icon = WeatherIconForWmo(snapshot.weather_code);
        DrawBitmapMsb(canvas, 330, 18, note4::ui::kWeatherIcon48Size,
                      note4::ui::kWeatherIcon48Size,
                      note4::ui::kWeatherIcons48[static_cast<std::size_t>(icon)],
                      note4::ui::kWeatherIcon48Stride);
        char temp_buf[16]{};
        std::snprintf(temp_buf, sizeof(temp_buf), "%d%s",
                      RoundedCelsius(snapshot.weather_deci_celsius), kDegreeCelsius);
        const int temp_w = canvas.TextWidth(temp_buf);
        note4::ui::DrawUtf8Line(canvas, 382 - temp_w, 72, temp_buf, temp_w, false, TextStyle::Bold);

        auto place = snapshot.weather_place;
        place.back() = '\0';
        char loc_buf[64]{};
        const char* cond = Tr(WeatherConditionText(snapshot.weather_code));
        if (place[0] != '\0') {
            std::snprintf(loc_buf, sizeof(loc_buf), "%s%s%s", place.data(), kMidDot, cond);
        } else {
            std::snprintf(loc_buf, sizeof(loc_buf), "%s", cond);
        }
        const int loc_w = std::min(canvas.TextWidth(loc_buf), 150);
        note4::ui::DrawUtf8Line(canvas, 382 - loc_w, 98, loc_buf, 150);
    } else {
        DrawMiniBattery(canvas, 384, 18, snapshot.power);
    }

    canvas.Line(18, 132, 381, 132);

    // Bottom-left: Top 3 CJK checklist items (actionable without button presses).
    const unsigned todo_count = snapshot.has_todo
        ? std::min<unsigned>(snapshot.todo.item_count, 3U) : 0U;
    if (todo_count > 0) {
        for (unsigned i = 0; i < todo_count; ++i) {
            const auto& item = snapshot.todo.items[i];
            const int row_y = 148 + static_cast<int>(i) * 32;
            DrawStickerCheckbox(canvas, 18, row_y, item.completed, item.priority);
            auto text = item.text;
            text.back() = '\0';
            const int max_row_w = snapshot.has_pill ? 196 : 338;
            note4::ui::DrawUtf8Line(canvas, 40, row_y, text.data(), max_row_w);
            if (item.completed) {
                const int strike_w = std::min(canvas.TextWidth(text.data()), max_row_w);
                if (strike_w > 0) {
                    canvas.Line(40, row_y + 8, 40 + strike_w - 1, row_y + 8, true);
                }
            }
        }
    } else if (snapshot.has_alert && snapshot.alert.title[0] != '\0') {
        auto title = snapshot.alert.title;
        title.back() = '\0';
        note4::ui::DrawUtf8Line(canvas, 18, 158, title.data(), 220, false, TextStyle::Bold);
        auto body = snapshot.alert.body;
        body.back() = '\0';
        if (body[0] != '\0') {
            note4::ui::DrawUtf8Line(canvas, 18, 186, body.data(), 220);
        }
    } else {
        const auto& quote = QuoteForSleep(calendar);
        note4::ui::DrawUtf8Line(canvas, 18, 158, Tr(quote.first_text, quote.first), 220);
        note4::ui::DrawUtf8Line(canvas, 18, 184, Tr(quote.second_text, quote.second), 220);
    }

    // Bottom-right: Dynamic HA status pill / active countdown timer (0x0105).
    if (snapshot.has_pill) {
        char pill_label[64]{};
        auto pill_text = snapshot.pill.text;
        pill_text.back() = '\0';
        if (snapshot.pill.has_timer && snapshot.pill.timer_remaining_s > 0) {
            char rem[16]{};
            FormatTimerMmSs(snapshot.pill.timer_remaining_s, rem, sizeof(rem));
            if (pill_text[0] != '\0') {
                std::snprintf(pill_label, sizeof(pill_label), "%s %s", pill_text.data(), rem);
            } else {
                std::snprintf(pill_label, sizeof(pill_label), "%s", rem);
            }
        } else {
            std::snprintf(pill_label, sizeof(pill_label), "%s", pill_text.data());
        }
        if (pill_label[0] != '\0') {
            const int max_pw = 152;
            const int tw = std::min(canvas.TextWidth(pill_label), max_pw - 16);
            const int pw = std::max(48, tw + 18);
            const int px = 382 - pw;
            const int py = 204;
            DrawRoundedPill(canvas, px, py, pw, 28, snapshot.pill.inverted, true);
            note4::ui::DrawUtf8Line(canvas, px + 9, py + 6, pill_label, pw - 16,
                                    snapshot.pill.inverted);
        }
    }

    // Quiet bottom strip: carousel dots left-center, indoor temp + battery right.
    DrawCarouselDots(canvas, 0, snapshot.CarouselCount());
    DrawTelemetryWhisper(canvas, snapshot, 382, 266);
}

void DrawStickerCardClock(Canvas& canvas, const SleepCoverSnapshot& snapshot, const SleepCalendar& calendar) {
    if (!canvas.portrait()) {
        DrawStickerCardClockLandscape(canvas, snapshot, calendar);
        return;
    }
    const int cx = canvas.width() / 2;
    const int max_w = canvas.width() - 36;

    DrawTopStrip(canvas, snapshot, calendar, false, false);
    DrawStickerClock(canvas, cx, 76, snapshot.clock.value, calendar.valid);

    char date_line[48]{};
    FormatDateLine(snapshot, calendar, date_line, sizeof(date_line));
    DrawUtf8Centered(canvas, cx, 160, date_line, max_w);

    DrawWeatherPill(canvas, snapshot, cx, 202, canvas.width() - 36);

    if (snapshot.has_todo || snapshot.has_alert) {
        canvas.Line(cx - 24, 254, cx + 24, 254);
    }
    DrawNextReminderLine(canvas, snapshot, cx, 270, max_w);
    DrawCarouselDots(canvas, 0, snapshot.CarouselCount());
}

void SplitBodyTwoLines(const Canvas& canvas, const char* body, int max_w,
                       char* line1, std::size_t line1_cap,
                       char* line2, std::size_t line2_cap) {
    line1[0] = '\0';
    line2[0] = '\0';
    if (!body || !*body) return;

    const char* nl = std::strchr(body, '\n');
    if (nl != nullptr) {
        const std::size_t len1 = std::min<std::size_t>(static_cast<std::size_t>(nl - body), line1_cap - 1);
        std::memcpy(line1, body, len1);
        line1[len1] = '\0';

        std::size_t pos2 = 0;
        for (const char* p = nl + 1; *p && pos2 + 1 < line2_cap; ++p) {
            line2[pos2++] = (*p == '\n') ? ' ' : *p;
        }
        line2[pos2] = '\0';
        return;
    }

    if (canvas.TextWidth(body) <= max_w) {
        std::snprintf(line1, line1_cap, "%s", body);
        return;
    }

    // Wrap cleanly on a UTF-8 codepoint boundary (preferring whitespace for Latin text).
    const char* p = body;
    const char* best_fit = body;
    const char* last_space = nullptr;
    int width = 0;
    while (*p) {
        const char* prev = p;
        const uint32_t cp = note4::ui::NextUtf8(p);
        char one[5]{};
        const std::size_t cp_len = static_cast<std::size_t>(p - prev);
        if (cp_len < sizeof(one)) std::memcpy(one, prev, cp_len);
        const int cw = canvas.TextWidth(one);
        if (width + cw > max_w && prev != body) break;
        width += cw;
        best_fit = p;
        if (cp == ' ') last_space = prev;
    }
    const char* split = (last_space && last_space > body) ? last_space : best_fit;
    const std::size_t len1 = std::min<std::size_t>(static_cast<std::size_t>(split - body), line1_cap - 1);
    std::memcpy(line1, body, len1);
    line1[len1] = '\0';
    while (*split == ' ') ++split;
    std::snprintf(line2, line2_cap, "%s", split);
}

void DrawStickerCardTimer(Canvas& canvas, const SleepCoverSnapshot& snapshot, const SleepCalendar& calendar) {
    const bool portrait = canvas.portrait();
    const int margin = 22;
    const int content_w = canvas.width() - margin * 2;
    DrawTopStrip(canvas, snapshot, calendar, true, false);

    auto label = snapshot.pill.text;
    label.back() = '\0';
    note4::ui::DrawUtf8Line(canvas, margin, portrait ? 52 : 42,
                            label[0] != '\0' ? label.data() : "Timer",
                            content_w, false, TextStyle::Bold);

    // Render giant MM:SS countdown using our 68px geometric digits.
    const unsigned mins = static_cast<unsigned>(std::min<uint32_t>(snapshot.pill.timer_remaining_s / 60U, 99U));
    const unsigned secs = static_cast<unsigned>(snapshot.pill.timer_remaining_s % 60U);
    note4::time::DateTime fake_dt{};
    fake_dt.hour = static_cast<int>(mins);
    fake_dt.minute = static_cast<int>(secs);
    DrawStickerClock(canvas, canvas.width() / 2, portrait ? 116 : 86, fake_dt, true);

    // Crisp progress bar.
    const int bar_y = portrait ? 214 : 178;
    const int bar_h = 14;
    DrawRoundedPill(canvas, margin, bar_y, content_w, bar_h, false, true);
    if (snapshot.pill.timer_total_s > 0) {
        const uint32_t elapsed = snapshot.pill.timer_total_s > snapshot.pill.timer_remaining_s
            ? (snapshot.pill.timer_total_s - snapshot.pill.timer_remaining_s) : 0;
        const int fill_w = static_cast<int>(
            (static_cast<uint64_t>(content_w - 4) * elapsed) / snapshot.pill.timer_total_s);
        if (fill_w > 0) {
            canvas.FillRect(margin + 2, bar_y + 2, std::min(fill_w, content_w - 4), bar_h - 4, true);
        }
    }

    DrawCarouselDots(canvas, 1, snapshot.CarouselCount());
    DrawTelemetryWhisper(canvas, snapshot, canvas.width() - margin, portrait ? 364 : 266);
}

void DrawStickerCardAlert(Canvas& canvas, const SleepCoverSnapshot& snapshot, const SleepCalendar& calendar) {
    if (!snapshot.has_alert && snapshot.has_pill && snapshot.pill.has_timer &&
        snapshot.pill.timer_remaining_s > 0) {
        DrawStickerCardTimer(canvas, snapshot, calendar);
        return;
    }
    const bool portrait = canvas.portrait();
    const int cx = canvas.width() / 2;
    const int max_w = canvas.width() - 36;

    DrawTopStrip(canvas, snapshot, calendar, true, true);

    WeatherIcon icon = WeatherIcon::Sun;
    if (snapshot.has_alert) {
        icon = WeatherIconForWmo(snapshot.alert.wmo_code);
    } else if (snapshot.has_weather) {
        icon = WeatherIconForWmo(snapshot.weather_code);
    }
    const int icon_y = portrait ? 82 : 48;
    DrawBitmapMsb(canvas, cx - note4::ui::kWeatherIcon48Size / 2, icon_y,
                  note4::ui::kWeatherIcon48Size, note4::ui::kWeatherIcon48Size,
                  note4::ui::kWeatherIcons48[static_cast<std::size_t>(icon)],
                  note4::ui::kWeatherIcon48Stride);

    char title_buf[128]{};
    char line1[128]{};
    char line2[128]{};
    if (snapshot.has_alert) {
        auto title = snapshot.alert.title;
        title.back() = '\0';
        if (title[0] != '\0') {
            std::snprintf(title_buf, sizeof(title_buf), "%s", title.data());
        } else {
            std::snprintf(title_buf, sizeof(title_buf), "%s", Tr(Text::StickerAutoAlert));
        }
        auto body = snapshot.alert.body;
        body.back() = '\0';
        SplitBodyTwoLines(canvas, body.data(), max_w, line1, sizeof(line1), line2, sizeof(line2));
    } else if (snapshot.has_weather) {
        auto place = snapshot.weather_place;
        place.back() = '\0';
        const int temp_c = RoundedCelsius(snapshot.weather_deci_celsius);
        const char* cond = Tr(WeatherConditionText(snapshot.weather_code));
        if (place[0] != '\0') {
            std::snprintf(title_buf, sizeof(title_buf), "%s%s%d%s %s",
                          place.data(), kMidDot, temp_c, kDegreeCelsius, cond);
        } else {
            std::snprintf(title_buf, sizeof(title_buf), "%d%s %s",
                          temp_c, kDegreeCelsius, cond);
        }
        if (snapshot.weather_line[0] != '\0') {
            auto wline = snapshot.weather_line;
            wline.back() = '\0';
            std::snprintf(line1, sizeof(line1), "%s", wline.data());
        } else {
            std::snprintf(line1, sizeof(line1), "%s", cond);
        }
        std::snprintf(line2, sizeof(line2), "%s", Tr(Text::StickerWeatherCalm));
    } else if (snapshot.weather_line[0] != '\0') {
        auto wline = snapshot.weather_line;
        wline.back() = '\0';
        std::snprintf(title_buf, sizeof(title_buf), "%s", wline.data());
        std::snprintf(line1, sizeof(line1), "%s", Tr(Text::StickerWeatherCalm));
    } else {
        std::snprintf(title_buf, sizeof(title_buf), "%s", Tr(Text::StickerNoWeather));
        std::snprintf(line1, sizeof(line1), "%s", Tr(Text::StickerSyncHint));
    }

    const int title_y = portrait ? 156 : 114;
    DrawUtf8Centered(canvas, cx, title_y, title_buf, max_w, false, TextStyle::Bold);

    const int rule_y = portrait ? 192 : 148;
    canvas.Line(cx - 32, rule_y, cx + 32, rule_y);

    const int body_y1 = portrait ? 214 : 166;
    const int body_y2 = portrait ? 242 : 192;
    if (line1[0] != '\0') {
        DrawUtf8Centered(canvas, cx, body_y1, line1, max_w);
    }
    if (line2[0] != '\0') {
        DrawUtf8Centered(canvas, cx, body_y2, line2, max_w);
    }

    DrawCarouselDots(canvas, 1, snapshot.CarouselCount());
}

void DrawStickerCheckbox(Canvas& canvas, int x, int y, bool completed, uint8_t priority) {
    // Crisp 14x14 rounded-corner checkbox (□ / ☑).
    const int bx = x;
    const int by = y + 1;
    if (completed) {
        canvas.FillRect(bx + 1, by, 12, 14, true);
        canvas.FillRect(bx, by + 1, 14, 12, true);
        // Clean white checkmark inside solid box.
        canvas.Line(bx + 3, by + 7, bx + 6, by + 10, false);
        canvas.Line(bx + 6, by + 10, bx + 11, by + 4, false);
        canvas.Line(bx + 3, by + 8, bx + 6, by + 11, false);
        canvas.Line(bx + 6, by + 11, bx + 11, by + 5, false);
        return;
    }
    // Uncompleted rounded square outline.
    canvas.Line(bx + 1, by, bx + 12, by, true);
    canvas.Line(bx + 1, by + 13, bx + 12, by + 13, true);
    canvas.Line(bx, by + 1, bx, by + 12, true);
    canvas.Line(bx + 13, by + 1, bx + 13, by + 12, true);
    if (priority >= 2) {
        // Bold double-border priority frame.
        canvas.Rect(bx + 1, by + 1, 12, 12, true);
    }
}

void FormatTodoCount(const SleepCoverSnapshot::Todo& todo, char* out, std::size_t out_size) {
    const unsigned count = std::min<unsigned>(todo.item_count, SleepCoverSnapshot::kMaxTodoItems);
    unsigned done = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (todo.items[i].completed) ++done;
    }
    const bool more = todo.has_more_items || count > kMaxVisibleTodoRows;
    std::snprintf(out, out_size, more ? "%u/%u+" : "%u/%u", done, count);
}

void DrawStickerCardTodo(Canvas& canvas, const SleepCoverSnapshot& snapshot, const SleepCalendar& calendar) {
    const bool portrait = canvas.portrait();
    const int margin = 18;
    const int content_w = canvas.width() - margin * 2;

    DrawTopStrip(canvas, snapshot, calendar, true, false);

    char heading[64]{};
    if (CurrentLanguage() == Language::Chinese) {
        std::snprintf(heading, sizeof(heading), "%s%s%s",
                      Tr(Text::StickerTodoPrefix), kMidDot, Tr(Text::StickerShoppingList));
    } else {
        std::snprintf(heading, sizeof(heading), "%s & %s",
                      Tr(Text::StickerTodoPrefix), Tr(Text::StickerShoppingList));
    }

    const int head_y = portrait ? 46 : 38;
    const unsigned count = snapshot.has_todo
        ? std::min<unsigned>(snapshot.todo.item_count, SleepCoverSnapshot::kMaxTodoItems) : 0;
    int count_w = 0;
    if (count > 0) {
        char count_label[16]{};
        FormatTodoCount(snapshot.todo, count_label, sizeof(count_label));
        count_w = canvas.TextWidth(count_label);
        canvas.Text(canvas.width() - margin - count_w, head_y, count_label);
    }
    note4::ui::DrawUtf8Line(canvas, margin, head_y, heading,
                            std::max(0, content_w - (count_w ? count_w + 8 : 0)),
                            false, TextStyle::Bold);

    const int rule_y = portrait ? 72 : 60;
    canvas.Line(margin, rule_y, canvas.width() - margin - 1, rule_y);

    if (count == 0) {
        DrawUtf8Centered(canvas, canvas.width() / 2, portrait ? 196 : 152,
                         Tr(Text::StickerTodoEmpty), content_w);
    } else {
        const unsigned visible = std::min<unsigned>(count, kMaxVisibleTodoRows);
        const int list_y = portrait ? 88 : 72;
        const int row_h = portrait ? 43 : 31;
        const int text_w_max = content_w - 22;
        for (unsigned i = 0; i < visible; ++i) {
            const auto& item = snapshot.todo.items[i];
            const int row_y = list_y + static_cast<int>(i) * row_h;
            DrawStickerCheckbox(canvas, margin, row_y, item.completed, item.priority);
            auto text = item.text;
            text.back() = '\0';
            note4::ui::DrawUtf8Line(canvas, margin + 22, row_y, text.data(), text_w_max);
            if (item.completed) {
                const int strike_w = std::min(canvas.TextWidth(text.data()), text_w_max);
                if (strike_w > 0) {
                    canvas.Line(margin + 22, row_y + 8, margin + 22 + strike_w - 1, row_y + 8, true);
                }
            }
        }
        if (snapshot.todo.has_more_items || count > kMaxVisibleTodoRows) {
            const char* more = Tr(Text::StickerMoreItems);
            const int more_w = canvas.TextWidth(more);
            note4::ui::DrawUtf8Line(canvas, canvas.width() - margin - more_w,
                                    portrait ? 348 : 258, more, more_w);
        }
    }

    DrawCarouselDots(canvas, 2, snapshot.CarouselCount());
    if (!portrait) {
        DrawTelemetryWhisper(canvas, snapshot, canvas.width() - margin, 266);
    }
}

void DrawStickerCardCustomBitmap(Canvas& canvas, const SleepCoverSnapshot& snapshot) {
    if (!snapshot.custom_card_1bpp ||
        snapshot.custom_card_size != SleepCoverSnapshot::kCustomCardBytes) {
        return;
    }
    if (!canvas.portrait()) {
        // Direct 400x300 1bpp native copy (bit 1 = white, bit 0 = black).
        std::memcpy(canvas.data(), snapshot.custom_card_1bpp, Canvas::kFrameBytes);
    } else {
        // Center-crop / fit landscape 400x300 bitmap cleanly into 300x400 portrait canvas.
        const int ox = 0;
        const int oy = (canvas.height() - 300) / 2;
        const int src_x0 = (400 - 300) / 2;
        for (int y = 0; y < 300; ++y) {
            const uint8_t* src_row = snapshot.custom_card_1bpp + static_cast<std::size_t>(y) * 50U;
            for (int x = 0; x < 300; ++x) {
                const int sx = src_x0 + x;
                const bool black = (src_row[sx >> 3] & (0x80U >> (sx & 7))) == 0;
                canvas.Pixel(ox + x, oy + y, black);
            }
        }
    }
    // Crisp white pill backing for the 4-dot carousel indicator at bottom center.
    const int pill_w = 88;
    const int pill_h = 16;
    const int px = (canvas.width() - pill_w) / 2;
    const int py = canvas.height() - 26;
    canvas.FillRect(px, py, pill_w, pill_h, false);
    canvas.Rect(px, py, pill_w, pill_h, true);
    DrawCarouselDots(canvas, 3, snapshot.CarouselCount());
}

void DrawStickerCarouselFrame(Canvas& canvas, const SleepCoverSnapshot& snapshot) {
    const auto calendar = CalendarForSleep(snapshot.clock);
    const uint8_t count = snapshot.CarouselCount();
    const uint8_t card = snapshot.carousel_card < count ? snapshot.carousel_card : 0;
    if (card == 3 && snapshot.custom_card_1bpp != nullptr) {
        DrawStickerCardCustomBitmap(canvas, snapshot);
    } else if (card == 1) {
        DrawStickerCardAlert(canvas, snapshot, calendar);
    } else if (card == 2) {
        DrawStickerCardTodo(canvas, snapshot, calendar);
    } else {
        DrawStickerCardClock(canvas, snapshot, calendar);
    }
}

bool ShouldUseStickerCarousel(const SleepCoverSnapshot& snapshot) {
    return snapshot.sticker_mode || snapshot.has_todo || snapshot.has_alert ||
           snapshot.has_weather || snapshot.has_pill ||
           (snapshot.custom_card_1bpp != nullptr &&
            snapshot.custom_card_size == SleepCoverSnapshot::kCustomCardBytes);
}

}  // namespace

esp_err_t UiEngine::ShowSleepCoverMenu(SleepCoverStyle selected, SleepCoverStyle active,
                                           const char* status, bool full_refresh) {
    DrawFrame(Tr(Text::SleepCover), Tr(Text::NavCoverPreview), true);
    const bool portrait = canvas_.portrait();
    const int width = canvas_.width(), height = canvas_.height();
    const char* styles[] = {Tr(Text::DailyDashboard), Tr(Text::QuietLandscape), Tr(Text::BlankPrivacy), Tr(Text::PhonePicture)};
    const char* details[] = {
#if CONFIG_NOTE4_ENABLE_READER
        Tr(Text::DashboardDetail),
#else
        Tr(Text::CalendarDetail),
#endif
        Tr(Text::LandscapeDetail), Tr(Text::BlankDetail), Tr(Text::PhonePictureDetail)};
    for (unsigned i = 0; i < kSleepCoverStyleCount; ++i) {
        const bool chosen = i == static_cast<unsigned>(selected);
        const int y = kSleepCoverStyleCount == 4 ? 54 + i * (portrait ? 68 : 47) : 54 + i * (portrait ? 84 : 62);
        note4::ui::DrawFocusRail(canvas_, {16, y, width - 32, 26}, chosen);
        canvas_.UiText(28, y + 4, styles[i], width - 80, note4::ui::FocusTextFace(chosen));
        if (i == static_cast<unsigned>(active)) canvas_.Text(width - 46, y + 5, "*");
        WrapText(16, y + 28, details[i], width - 32, 18, portrait ? 2 : 1);
    }
    WrapText(16, height - (portrait ? 62 : 54), status ? status : Tr(Text::SetCoverHint), width - 32, 18, 1);
    return full_refresh ? RefreshFull() : RefreshAuto();
}

esp_err_t UiEngine::ShowStickerCarousel(const SleepCoverSnapshot& snapshot, bool full_refresh) {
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
    DrawStickerCarouselFrame(canvas_, snapshot);
    sleep_surface_ = true;
    const auto intent = full_refresh
        ? note4::display::DisplayIntent::FullClean
        : note4::display::DisplayIntent::Auto;
    return portrait
        ? display_->PresentPortrait1Bpp(intent, canvas_.data(), canvas_.size())
        : display_->Present1Bpp(intent, canvas_.data(), canvas_.size());
}

esp_err_t UiEngine::ShowSleepCover(const SleepCoverSnapshot& snapshot, SleepCoverStyle style,
                                       bool preview, bool preference_saved, const SleepCoverImage* picture) {
    if (display_ == nullptr) return ESP_ERR_INVALID_STATE;
    style = SleepCoverSetting(static_cast<uint32_t>(style));
    if (style == SleepCoverStyle::Dashboard && ShouldUseStickerCarousel(snapshot)) {
        const bool portrait = sleep_portrait_;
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
        DrawStickerCarouselFrame(canvas_, snapshot);
        sleep_surface_ = true;
        return portrait
            ? display_->PresentPortrait1Bpp(canvas_.data(), canvas_.size())
            : display_->Present1Bpp(note4::display::DisplayIntent::FullClean,
                                    canvas_.data(), canvas_.size());
    }
    if (sleep_portrait_ && style == SleepCoverStyle::Dashboard)
        return ShowPortraitCalendar(snapshot, preview, preference_saved);
    // Landscape covers draw on the 400 x 300 canvas even when a portrait screen came before.
    UseCanvasMode(false);
    if (!preview && style == SleepCoverStyle::Blank) return ClearDisplay();
    if (preview) BeginContent();
    else {
        gray_frame_.reset();
        canvas_.ResetClip();
        canvas_.Clear();
        canvas_.Text(16, 4, Tr(Text::AtRest));
        char battery[24];
        if (snapshot.power.battery_valid && !snapshot.power.battery_absent)
            std::snprintf(battery, sizeof(battery), Tr(Text::BatteryPercent), std::min<unsigned>(snapshot.power.battery_percent, 100));
        else std::snprintf(battery, sizeof(battery), "%s", Tr(Text::BatteryUnknown));
        canvas_.Text(384 - canvas_.TextWidth(battery), 4, battery);
        canvas_.Line(16, 23, 383, 23);
    }
    const auto calendar = CalendarForSleep(snapshot.clock);
    const auto& quote = QuoteForSleep(calendar);
    bool picture_loaded = false;
    if (style == SleepCoverStyle::Picture && picture && picture->read) {
        std::array<uint8_t, Canvas::kStride> row{};
        picture_loaded = true;
        for (int y = preview ? 24 : 0; y < 273; ++y) {
            if (!picture->read(picture->context, y * row.size(), row.data(), row.size())) {
                picture_loaded = false;
                break;
            }
            // PBM uses one for black; the display canvas uses one for white.
            for (std::size_t x = 0; x < row.size(); ++x) canvas_.data()[y * row.size() + x] = ~row[x];
        }
        if (!picture_loaded) return ESP_FAIL;
    }
    if (style == SleepCoverStyle::Dashboard) {
        DrawCalendar(canvas_, snapshot, calendar);
#if CONFIG_NOTE4_ENABLE_READER
        DrawReading(canvas_, snapshot);
#endif
        char line[96];
        std::snprintf(line, sizeof(line), "%s %s", Tr(quote.first_text, quote.first), Tr(quote.second_text, quote.second));
        note4::ui::DrawUtf8Line(canvas_, 16, 246, snapshot.weather_line[0] ? snapshot.weather_line.data() : line, 368);
    } else if (style == SleepCoverStyle::Quote) {
        canvas_.TextCentered(31, Tr(Text::BetweenPages));
        DrawLandscape(canvas_, calendar.day_number);
        canvas_.TextCentered(180, Tr(quote.first_text, quote.first));
        canvas_.TextCentered(205, Tr(quote.second_text, quote.second));
        char date[48];
        const auto& value = snapshot.clock.value;
        if (calendar.valid) std::snprintf(date, sizeof(date), Tr(Text::AsOfDate),
            value.year, value.month, value.day, value.hour, value.minute);
        else std::snprintf(date, sizeof(date), "%s", Tr(Text::TimeNotSet));
        canvas_.TextCentered(246, date);
    } else if (style == SleepCoverStyle::Picture) {
        if (!picture_loaded) {
            canvas_.TextCentered(92, Tr(Text::PhonePicture));
            canvas_.TextCentered(133, Tr(Text::PhonePictureMissing));
            canvas_.TextCentered(174, Tr(Text::PhonePictureDetail));
        }
    } else {
        canvas_.TextCentered(101, Tr(Text::QuietBlankScreen));
        canvas_.TextCentered(152, Tr(Text::ReadingStaysPrivate));
        canvas_.TextCentered(207, Tr(Text::DisplayClearsOnSleep));
    }
    if (preview) {
        canvas_.Line(16, 273, 383, 273);
        canvas_.TextCentered(279, preference_saved ? Tr(Text::PreviewControls) :
            Tr(Text::UnsavedPreviewControls));
        return RefreshFull();
    }
    canvas_.FillRect(16, 273, 368, 25, true);
    canvas_.TextCentered(278, Tr(Text::WakeHint), 1, true);
    // Commit the final surface directly. Pending status invalidations stay dormant.
    sleep_surface_ = true;
    return display_->Present1Bpp(note4::display::DisplayIntent::FullClean, canvas_.data(), canvas_.size());
}

esp_err_t UiEngine::ShowPortraitCalendar(const SleepCoverSnapshot& snapshot,
                                            bool preview, bool preference_saved) {
    gray_frame_.reset();
    UseCanvasMode(true);
    struct RestoreCanvas {
        UiEngine& ui;
        ~RestoreCanvas() { ui.UseCanvasMode(false); }
    } restore{*this};
    canvas_.Clear();
    const auto calendar = CalendarForSleep(snapshot.clock);
    canvas_.TextFitted(16, 12, Tr(Text::OfflineCalendar), 180, false, Canvas::TextStyle::Bold);
    char battery[24];
    if (snapshot.power.battery_valid && !snapshot.power.battery_absent)
        std::snprintf(battery, sizeof(battery), "%u%%", std::min<unsigned>(snapshot.power.battery_percent, 100));
    else std::snprintf(battery, sizeof(battery), "--%%");
    canvas_.Text(284 - canvas_.TextWidth(battery), 12, battery);
    canvas_.Line(16, 37, 283, 37);
    if (calendar.valid) {
        const auto& date = snapshot.clock.value;
        char label[48];
        std::snprintf(label, sizeof(label), Tr(Text::MonthYear), date.year, Tr(kMonths[date.month - 1]));
        canvas_.TextCentered(50, label);
        canvas_.LargeNumber((canvas_.width() - canvas_.LargeNumberWidth(date.day)) / 2, 82, date.day);
        canvas_.TextCentered(143, Tr(kWeekdays[calendar.weekday]));
        const unsigned weeks = (calendar.first_weekday + calendar.days + 6) / 7;
        // Six-week months still leave two complete lines for the daily sentence.
        DrawMonthGrid(canvas_, calendar, date.day, 17, 170, 190, 38, weeks == 6 ? 21 : 24);
        std::snprintf(label, sizeof(label), Tr(Text::AsOfTime), date.hour, date.minute);
        canvas_.TextCentered(358, label);
    } else {
        canvas_.TextCentered(100, Tr(Text::TimeNotSet), 2);
        canvas_.TextCentered(190, Tr(Text::SetClockForCalendar));
    }
    canvas_.Line(16, 354, 283, 354);
    if (snapshot.weather_line[0]) {
        canvas_.TextFitted(16, 334, snapshot.weather_line.data(), 268);
    } else {
        const auto& quote = QuoteForSleep(calendar);
        canvas_.TextCentered(316, Tr(quote.first_text, quote.first));
        canvas_.TextCentered(334, Tr(quote.second_text, quote.second));
    }
    canvas_.FillRect(0, 378, 300, 22, true);
    canvas_.TextFitted(8, 381, preview ? Tr(preference_saved ? Text::PreviewControls :
        Text::UnsavedPreviewControls) : Tr(Text::WakeHint), 284, true);
    // Also suppress landscape status redraws while viewing the portrait preview.
    sleep_surface_ = true;
    return display_->PresentPortrait1Bpp(canvas_.data(), canvas_.size());
}
