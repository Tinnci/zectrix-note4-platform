#include "note4_sleep_cover.h"

#include <cassert>
#include <climits>
#include <cstdio>
#include <cstring>

using namespace note4;
using namespace note4::app;

int main() {
    assert(SleepCoverSetting(0) == SleepCoverStyle::Dashboard);
    assert(SleepCoverSetting(1) == SleepCoverStyle::Quote);
    assert(SleepCoverSetting(2) == SleepCoverStyle::Blank);
    assert(SleepCoverSetting(3) == SleepCoverStyle::Picture);
    assert(SleepCoverSetting(UINT32_MAX) == kSleepCoverDefault);

    time::ClockSnapshot clock{{2026, 9, 9, 6, 20, 27, 0}, time::ClockSource::Rtc};
    auto calendar = CalendarForSleep(clock);
    assert(SleepRefreshDelayUs(SleepCoverStyle::Dashboard, clock) == (86400ULL - 20 * 3600 - 27 * 60 + 60) * 1000000);
    assert(SleepRefreshDelayUs(SleepCoverStyle::Blank, clock) == 0);
    assert(SleepRefreshDelayUs(SleepCoverStyle::Quote, clock) == 0);
    assert(SleepRefreshDelayUs(SleepCoverStyle::Picture, clock) == 0);
    auto midnight = clock;
    midnight.value.hour = midnight.value.minute = midnight.value.second = 0;
    assert(SleepRefreshDelayUs(SleepCoverStyle::Dashboard, midnight) == 86460000000ULL);
    midnight.value.hour = 23; midnight.value.minute = midnight.value.second = 59;
    assert(SleepRefreshDelayUs(SleepCoverStyle::Dashboard, midnight) == 61000000ULL);
    midnight.source = time::ClockSource::Uptime;
    assert(SleepRefreshDelayUs(SleepCoverStyle::Dashboard, midnight) == 0);
    assert(calendar.valid && calendar.days == 30 && calendar.first_weekday == 1 && calendar.weekday == 2);
    const auto day = calendar.day_number;
    const auto* quote = &QuoteForSleep(calendar);
    clock.value.hour = 23; clock.value.minute = 59;
    assert(CalendarForSleep(clock).day_number == day && &QuoteForSleep(CalendarForSleep(clock)) == quote);
    ++clock.value.day;
    assert(CalendarForSleep(clock).day_number == day + 1 && &QuoteForSleep(CalendarForSleep(clock)) != quote);
    clock = {{2024, 2, 29, 0, 12, 0, 0}, time::ClockSource::System};
    calendar = CalendarForSleep(clock);
    assert(calendar.valid && calendar.days == 29 && calendar.weekday == 3);
    clock.value = {2000, 2, 29, 0, 0, 0, 0};
    assert(CalendarForSleep(clock).valid && CalendarForSleep(clock).weekday == 1);
    clock.value = {2023, 1, 31, 0, 0, 0, 0};
    calendar = CalendarForSleep(clock);
    assert(calendar.days == 31 && calendar.first_weekday == 6 && calendar.weekday == 1);
    for (const auto date : {time::DateTime{2023, 2, 29, 0, 0, 0, 0}, {2000, 0, 1, 0, 0, 0, 0},
                            {2000, 13, 1, 0, 0, 0, 0}, {2000, 1, 0, 0, 0, 0, 0},
                            {1999, 1, 1, 0, 0, 0, 0}, {2100, 1, 1, 0, 0, 0, 0},
                            {2026, 9, 9, 0, 24, 0, 0}, {2026, 9, 9, 0, 12, 60, 0}}) {
        clock.value = date;
        assert(!CalendarForSleep(clock).valid);
    }
    clock = {{2026, 9, 9, 0, 12, 0, 0}, time::ClockSource::Uptime};
    assert(!CalendarForSleep(clock).valid);
    assert(std::strcmp(QuoteForSleep(CalendarForSleep(clock)).first, "A little reading") == 0);

    constexpr sdk::InputEvent ok{sdk::Button::Ok, sdk::InputAction::Click};
    constexpr sdk::InputEvent down{sdk::Button::Down, sdk::InputAction::Click};
    constexpr sdk::InputEvent up{sdk::Button::Up, sdk::InputAction::Click};
    constexpr sdk::InputEvent back{sdk::Button::Ok, sdk::InputAction::LongPress};
    for (const auto style : {SleepCoverStyle::Dashboard, SleepCoverStyle::Quote, SleepCoverStyle::Blank, SleepCoverStyle::Picture}) {
        SleepCoverController controller;
        assert(sdk::IsOk(controller.Start(style)) && controller.selected() == style);
        assert(controller.Tick() == SleepCoverDecision::None);
        assert(controller.Handle(back) == SleepCoverDecision::Back);
        assert(controller.Handle(up) == SleepCoverDecision::RenderFast);
        assert(controller.Handle(down) == SleepCoverDecision::RenderFast && controller.selected() == style);
        assert(controller.Handle(ok) == SleepCoverDecision::Choose && controller.scene() == SleepCoverScene::Preview);
        controller.Presented(false);
        assert(controller.Tick() == SleepCoverDecision::RenderQuality);
        controller.Presented(true);
        assert(controller.Tick() == SleepCoverDecision::None);
        assert(controller.Handle(up) == SleepCoverDecision::None && controller.selected() == style);
        assert(controller.Handle(ok) == SleepCoverDecision::Shutdown);
        assert(controller.Handle(back) == SleepCoverDecision::RenderQuality && controller.scene() == SleepCoverScene::Choose);
        assert(controller.selected() == style);
        assert(controller.Handle({sdk::Button::Down, sdk::InputAction::LongPress}) == SleepCoverDecision::Shutdown);
        controller.Handle(ok);
        controller.Stop();
        controller.Stop();
        controller.Presented(false);
        assert(controller.Tick() == SleepCoverDecision::None);
        assert(controller.Handle(ok) == SleepCoverDecision::None);
        assert(sdk::IsOk(controller.Start(style)) && controller.scene() == SleepCoverScene::Choose);
        assert(controller.selected() == style && controller.Tick() == SleepCoverDecision::None);
    }

    // ClockTodo & 3-card Sticker Carousel snapshot defaults and population checks.
    SleepCoverSnapshot default_cover;
    assert(!default_cover.has_todo && default_cover.todo.item_count == 0);
    assert(!default_cover.todo.has_more_items && default_cover.sync_source[0] == '\0');
    assert(!default_cover.has_alert && default_cover.alert_revision == 0);
    assert(!default_cover.has_weather && default_cover.carousel_card == 0 && !default_cover.sticker_mode);

    SleepCoverSnapshot clock_todo;
    clock_todo.clock = {{2026, 12, 13, 0, 8, 30, 0}, time::ClockSource::System};
    clock_todo.power.battery_valid = true;
    clock_todo.power.battery_percent = 88;
    clock_todo.has_todo = true;
    clock_todo.todo.item_count = 3;
    clock_todo.todo.has_more_items = true;
    clock_todo.todo.updated_at = 1797169200U;
    std::strcpy(clock_todo.todo.items[0].text.data(), "Review PR #85");
    clock_todo.todo.items[0].priority = 2;
    std::strcpy(clock_todo.todo.items[1].text.data(), "买咖啡豆");
    clock_todo.todo.items[1].completed = true;
    std::strcpy(clock_todo.todo.items[2].text.data(), "Sync Home Assistant");
    std::strcpy(clock_todo.weather_line.data(), "Shanghai 11.0 C Storm");
    clock_todo.has_weather = true;
    clock_todo.weather_code = 95;
    clock_todo.weather_deci_celsius = 110;
    std::strcpy(clock_todo.weather_place.data(), "静安");
    clock_todo.has_alert = true;
    clock_todo.alert_revision = 7;
    clock_todo.alert.auto_focus = true;
    clock_todo.alert.severity = 3;
    clock_todo.alert.wmo_code = 95;
    clock_todo.alert.issued_at = 1797169200U;
    clock_todo.alert.expires_at = 1797176400U;
    std::strcpy(clock_todo.alert.title.data(), "雷阵雨提醒 · 静安 11°C");
    std::strcpy(clock_todo.alert.body.data(), "出门请带伞\n睡前请关好门窗");
    clock_todo.carousel_card = 1;
    clock_todo.sticker_mode = true;
    std::strcpy(clock_todo.sync_source.data(), "BLE");
    assert(clock_todo.has_todo && clock_todo.todo.item_count == 3);
    assert(clock_todo.todo.items[0].priority == 2 && !clock_todo.todo.items[0].completed);
    assert(clock_todo.todo.items[1].completed && std::strcmp(clock_todo.todo.items[1].text.data(), "买咖啡豆") == 0);
    assert(clock_todo.has_alert && clock_todo.alert_revision == 7 && clock_todo.alert.auto_focus);
    assert(clock_todo.has_weather && clock_todo.weather_code == 95 && clock_todo.carousel_card == 1);
    assert(std::strcmp(clock_todo.sync_source.data(), "BLE") == 0);
    assert(CalendarForSleep(clock_todo.clock).valid);

    // Power-smart StickerRefreshDelayUs cadence tests (quiet 22:30-07:30, peak 1m, midday 5m).
    const time::ClockSnapshot quiet_2310{{2026, 12, 13, 0, 23, 10, 0}, time::ClockSource::System};
    assert(StickerRefreshDelayUs(quiet_2310) == 50ULL * 60ULL * 1000000ULL);
    const time::ClockSnapshot quiet_0710{{2026, 12, 13, 0, 7, 10, 0}, time::ClockSource::System};
    assert(StickerRefreshDelayUs(quiet_0710) == 20ULL * 60ULL * 1000000ULL);
    const time::ClockSnapshot peak_0815{{2026, 12, 13, 0, 8, 15, 20}, time::ClockSource::System};
    assert(StickerRefreshDelayUs(peak_0815) == 40ULL * 1000000ULL);
    const time::ClockSnapshot midday_1202{{2026, 12, 13, 0, 12, 2, 0}, time::ClockSource::System};
    assert(StickerRefreshDelayUs(midday_1202) == 3ULL * 60ULL * 1000000ULL);
    // Active kitchen timer overrides longer midday sleep delay.
    assert(StickerRefreshDelayUs(midday_1202, 45) == 45ULL * 1000000ULL);

    std::puts("PASS: sleep calendar, ClockTodo & Sticker Carousel snapshot, stable daily quotes, cover choices and deferred preview navigation.");
}
