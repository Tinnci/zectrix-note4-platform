#pragma once

#include <array>
#include "sdkconfig.h"

#include "note4_power_service.h"
#include "note4_scene_manager.h"
#include "note4_time_service.h"
#include "note4_locale.h"

namespace note4::app {

enum class SleepCoverStyle : uint8_t { Dashboard, Quote, Blank, Picture };
#if CONFIG_NOTE4_ENABLE_BOOK_STORAGE
constexpr unsigned kSleepCoverStyleCount = 4;
#else
constexpr unsigned kSleepCoverStyleCount = 3;
#endif
constexpr char kSleepCoverSettingKey[] = "ui.sleep_cover";
constexpr char kSleepPortraitSettingKey[] = "ui.sleep_dir";
static_assert(sizeof(kSleepPortraitSettingKey) <= 16, "NVS keys allow at most 15 characters");
constexpr bool kSleepPortraitDefault = true;
constexpr SleepCoverStyle kSleepCoverDefault = SleepCoverStyle::Dashboard;
SleepCoverStyle SleepCoverSetting(uint32_t value);

struct SleepCoverImage {
    void* context = nullptr;
    bool (*read)(void* context, uint32_t offset, void* output, std::size_t size) = nullptr;
};

struct SleepCoverSnapshot {
    time::ClockSnapshot clock{};
    power::PowerSnapshot power{};
    // The dashboard needs only a copied title and progress, not a reader engine.
    struct Reading {
        std::array<char, 64> book_id{};
        uint16_t progress_per_mille = 0;
    } reading;
    bool has_reading = false;
    std::array<char, 112> weather_line{};
    // Durable To-Do list snapshot (mirrors note4::companion::TodoSnapshot without
    // introducing a build dependency from note4_app on note4_companion).
    static constexpr std::size_t kMaxTodoItems = 8;
    static constexpr std::size_t kMaxTodoItemTextBytes = 36;
    struct TodoItem {
        std::array<char, kMaxTodoItemTextBytes + 1> text{};
        bool completed = false;
        uint8_t priority = 0;  // 0..3
    };
    struct Todo {
        std::array<TodoItem, kMaxTodoItems> items{};
        uint8_t item_count = 0;
        bool has_more_items = false;
        uint32_t updated_at = 0;
        uint32_t expires_at = 0;
    } todo{};
    bool has_todo = false;
    // Durable Weather/Storm Alert snapshot (mirrors note4::companion::AlertSnapshot
    // without introducing a build dependency from note4_app on note4_companion).
    static constexpr std::size_t kMaxAlertTitleBytes = 36;
    static constexpr std::size_t kMaxAlertBodyBytes = 72;
    struct Alert {
        bool auto_focus = false;
        uint8_t severity = 0;
        uint8_t wmo_code = 0;
        uint32_t issued_at = 0;
        uint32_t expires_at = 0;
        std::array<char, kMaxAlertTitleBytes + 1> title{};
        std::array<char, kMaxAlertBodyBytes + 1> body{};
    } alert{};
    bool has_alert = false;
    uint32_t alert_revision = 0;
    // Structured weather fields for sticker icons and compact pill formatting.
    bool has_weather = false;
    uint8_t weather_code = 0;
    int16_t weather_deci_celsius = 0;
    std::array<char, 49> weather_place{};
    // Dynamic Home Assistant status pill / kitchen timer (mirrors 0x0105 without
    // introducing a build dependency on note4_companion).
    static constexpr std::size_t kMaxPillTextBytes = 36;
    struct StatusPill {
        bool inverted = true;
        bool has_timer = false;
        bool chime_on_expire = false;
        uint8_t icon_id = 0;
        uint32_t timer_remaining_s = 0;
        uint32_t timer_total_s = 0;
        std::array<char, kMaxPillTextBytes + 1> text{};
    } pill{};
    bool has_pill = false;
    uint32_t pill_revision = 0;
    int16_t panel_temp_deci_c = -32768;  // -32768 = unavailable
    bool audio_muted = false;
    bool quiet_hours_active = false;
    static constexpr uint8_t kCarouselCardCount = 3;
    static constexpr uint8_t kMaxCarouselCardCount = 4;
    static constexpr std::size_t kCustomCardBytes = 15000;  // 400x300 1bpp
    const uint8_t* custom_card_1bpp = nullptr;
    std::size_t custom_card_size = 0;
    uint32_t custom_card_revision = 0;
    uint8_t CarouselCount() const {
        return (custom_card_1bpp != nullptr && custom_card_size == kCustomCardBytes)
            ? kMaxCarouselCardCount : kCarouselCardCount;
    }
    uint8_t carousel_card = 0;  // 0 = Clock, 1 = Weather/Alert/Timer, 2 = To-Do, 3 = HA Bitmap Card
    bool sticker_mode = false;
    std::array<char, 24> sync_source{};
};

struct SleepCalendar {
    bool valid = false;
    uint8_t days = 0, first_weekday = 0, weekday = 0;
    uint32_t day_number = 0;
};

struct SleepQuote {
    const char* first;
    const char* second;
    i18n::Text first_text = i18n::Text::None;
    i18n::Text second_text = i18n::Text::None;
};
constexpr unsigned kSleepQuoteCount = 31;
SleepCalendar CalendarForSleep(const time::ClockSnapshot& clock);
// Refresh shortly after the next local midnight; zero means rail-off sleep.
uint64_t SleepRefreshDelayUs(SleepCoverStyle style, const time::ClockSnapshot& clock);
// Power-smart fridge sticker cadence:
//   - Quiet hours (22:30..07:30): hourly wake on the hour
//   - Peak kitchen hours (07:30..09:30, 17:30..22:30): 1-minute ticks
//   - Midday (09:30..17:30): 5-minute ticks
//   - Active kitchen timer: wakes at timer expiry if sooner.
uint64_t StickerRefreshDelayUs(const time::ClockSnapshot& clock, uint32_t timer_remaining_s = 0);
const SleepQuote& QuoteForSleep(const SleepCalendar& calendar);

enum class SleepCoverScene : uint8_t { Choose, Preview };
enum class SleepCoverDecision : uint8_t { None, RenderFast, RenderQuality, Choose, Back, Shutdown };

class SleepCoverController {
public:
    void ObserveScenes(SceneSnapshot* snapshot) { scenes_.ObserveScenes(snapshot); }
    sdk::Status Start(SleepCoverStyle selected);
    void Stop();
    SleepCoverDecision Handle(const sdk::InputEvent& input);
    SleepCoverDecision Tick();
    void Presented(bool success) { if (!success) dirty_ = quality_ = true; }
    SleepCoverScene scene() const { return static_cast<SleepCoverScene>(scenes_.current()); }
    SleepCoverStyle selected() const { return static_cast<SleepCoverStyle>(scenes_.state(0)); }

private:
    static void Enter(void* context, SceneId);
    static bool Event(void* context, const SceneEvent& event);
    inline static constexpr SceneHandler kHandlers[] = {{Enter, Event, nullptr}, {Enter, Event, nullptr}};
    SceneManager scenes_{kHandlers, std::size(kHandlers), this};
    SleepCoverDecision action_ = SleepCoverDecision::None;
    bool dirty_ = false, quality_ = false;
};

}  // namespace note4::app
