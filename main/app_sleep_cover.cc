#include "note4_locale.h"
#include "terminal_internal.h"

#include "note4_audio_service.h"
#include "note4_power_telemetry.h"
#include "note4_storage_service.h"
#include "note4_cover_image.h"
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
#include "note4_alert_sync.h"
#include "note4_connectivity_service.h"
#include "note4_status_pill_sync.h"
#include "note4_todo_sync.h"
#include "note4_weather_sync.h"
#endif
#include <cstdio>
#if CONFIG_NOTE4_ENABLE_READER
#include "note4_reader_platform.h"
#endif


using note4::i18n::Tr;
using note4::i18n::Text;

namespace note4::terminal {

app::ReadingOverview TerminalApp::ReadReadingOverview() {
    app::ReadingOverview overview;
#if CONFIG_NOTE4_ENABLE_READER
    if (!storage_) return overview;
    reader::PlatformBookmarkStore store(*storage_);
    reader::Bookmarks bookmarks(store);
    overview.state = app::ReadingOverview::State::Empty;
    if (bookmarks.Load() != reader::Result::Ok) {
        overview.state = app::ReadingOverview::State::Error;
    } else if (const auto* latest = bookmarks.Latest()) {
        overview.state = app::ReadingOverview::State::Saved;
        overview.book_id = latest->book_id;
        overview.progress_per_mille = latest->progress_per_mille;
    }
#endif
    return overview;
}

app::SleepCoverSnapshot TerminalApp::ReadSleepCover() {
    app::SleepCoverSnapshot snapshot;
    snapshot.clock = time_->Now();
    snapshot.power = power_->ReadSnapshot();
    const auto reading = ReadReadingOverview();
    snapshot.reading.book_id = reading.book_id;
    snapshot.reading.progress_per_mille = reading.progress_per_mille;
    snapshot.has_reading = reading.state == app::ReadingOverview::State::Saved;
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
    bool ble_synced = false;
    std::array<uint8_t, 61> weather_data{};
    std::size_t weather_size = weather_data.size();
    uint32_t revision = 0;
    companion::WeatherSnapshot weather;
    if (connectivity_ && connectivity_->ReadDurableState(companion::kWeatherSyncKey, &revision,
            weather_data.data(), &weather_size) == companion::SyncStatus::kOk &&
        companion::DecodeWeatherSnapshot(weather_data.data(), weather_size, &weather) && weather.Fresh(time_->UnixSeconds())) {
        const Text condition = weather.code == 0 ? Text::WeatherClear : weather.code <= 3 ? Text::WeatherCloudy :
            weather.code <= 48 ? Text::WeatherFog : weather.code <= 57 ? Text::WeatherDrizzle :
            weather.code >= 95 ? Text::WeatherStorm :
            ((weather.code >= 71 && weather.code <= 77) || weather.code >= 85) ? Text::WeatherSnow :
            (weather.code >= 80 && weather.code <= 82) ? Text::WeatherShowers : Text::WeatherRain;
        const int magnitude = weather.deci_celsius < 0 ? -weather.deci_celsius : weather.deci_celsius;
        std::snprintf(snapshot.weather_line.data(), snapshot.weather_line.size(), "%s %s%d.%d C %s",
            weather.place.data(), weather.deci_celsius < 0 ? "-" : "", magnitude / 10, magnitude % 10, Tr(condition));
        snapshot.has_weather = true;
        snapshot.weather_code = weather.code;
        snapshot.weather_deci_celsius = weather.deci_celsius;
        snapshot.weather_place = weather.place;
        ble_synced = true;
    }
    std::array<uint8_t, companion::kMaxTodoPayloadBytes> todo_data{};
    std::size_t todo_size = todo_data.size();
    uint32_t todo_revision = 0;
    companion::TodoSnapshot todo{};
    const bool clock_valid = snapshot.clock.source != time::ClockSource::Uptime;
    const int64_t now_unix = time_->UnixSeconds();
    if (connectivity_ &&
        connectivity_->ReadDurableState(companion::kTodoSyncKey, &todo_revision,
            todo_data.data(), &todo_size) == companion::SyncStatus::kOk &&
        companion::DecodeTodoSnapshot(todo_data.data(), todo_size, &todo) &&
        (clock_valid ? todo.Fresh(now_unix)
                     : (todo.updated_at != 0 && todo.expires_at == 0))) {
        static_assert(app::SleepCoverSnapshot::kMaxTodoItems == companion::kMaxTodoItems);
        static_assert(app::SleepCoverSnapshot::kMaxTodoItemTextBytes == companion::kMaxTodoItemTextBytes);
        snapshot.todo.item_count = todo.item_count;
        snapshot.todo.has_more_items = todo.has_more_items;
        snapshot.todo.updated_at = todo.updated_at;
        snapshot.todo.expires_at = todo.expires_at;
        for (std::size_t i = 0; i < todo.item_count && i < snapshot.todo.items.size(); ++i) {
            snapshot.todo.items[i].text = todo.items[i].text;
            snapshot.todo.items[i].completed = todo.items[i].completed;
            snapshot.todo.items[i].priority = todo.items[i].priority;
        }
        snapshot.has_todo = true;
        ble_synced = true;
    }
    std::array<uint8_t, companion::kMaxAlertPayloadBytes> alert_data{};
    std::size_t alert_size = alert_data.size();
    uint32_t alert_revision = 0;
    companion::AlertSnapshot alert{};
    bool alert_active = false;
    bool alert_auto_focus = false;
    if (connectivity_ &&
        connectivity_->ReadDurableState(companion::kAlertSyncKey, &alert_revision,
            alert_data.data(), &alert_size) == companion::SyncStatus::kOk &&
        companion::DecodeAlertSnapshot(alert_data.data(), alert_size, &alert)) {
        alert_active = clock_valid
            ? alert.Active(now_unix)
            : (alert.severity != companion::kAlertSeverityNone &&
               alert.issued_at != 0 && alert.expires_at == 0);
        alert_auto_focus = clock_valid
            ? alert.ShouldAutoFocus(now_unix)
            : (alert.auto_focus && alert_active);
        if (alert_active) {
            static_assert(app::SleepCoverSnapshot::kMaxAlertTitleBytes == companion::kMaxAlertTitleBytes);
            static_assert(app::SleepCoverSnapshot::kMaxAlertBodyBytes == companion::kMaxAlertBodyBytes);
            snapshot.alert.auto_focus = alert.auto_focus;
            snapshot.alert.severity = alert.severity;
            snapshot.alert.wmo_code = alert.wmo_code;
            snapshot.alert.issued_at = alert.issued_at;
            snapshot.alert.expires_at = alert.expires_at;
            snapshot.alert.title = alert.title;
            snapshot.alert.body = alert.body;
            snapshot.has_alert = true;
            snapshot.alert_revision = alert_revision;
            ble_synced = true;
        }
    }
    ApplyAlertAutoFocus(alert_active, alert_auto_focus, alert_revision);
    // Decode dynamic HA status pill & kitchen timer (0x0105).
    std::array<uint8_t, companion::kMaxStatusPillPayloadBytes> pill_data{};
    std::size_t pill_size = pill_data.size();
    uint32_t pill_revision = 0;
    companion::StatusPillSnapshot pill{};
    timer_active_ = false;
    timer_remaining_s_ = 0;
    if (connectivity_ &&
        connectivity_->ReadDurableState(companion::kStatusPillSyncKey, &pill_revision,
            pill_data.data(), &pill_size) == companion::SyncStatus::kOk &&
        companion::DecodeStatusPillSnapshot(pill_data.data(), pill_size, &pill)) {
        const bool pill_active = clock_valid ? pill.Active(now_unix)
                                             : (pill.text[0] != '\0' && pill.expires_at == 0);
        if (pill_active) {
            static_assert(app::SleepCoverSnapshot::kMaxPillTextBytes ==
                          companion::kMaxStatusPillTextBytes);
            snapshot.pill.inverted = pill.inverted;
            snapshot.pill.has_timer = pill.has_timer;
            snapshot.pill.chime_on_expire = pill.chime_on_expire;
            snapshot.pill.icon_id = pill.icon_id;
            snapshot.pill.timer_total_s = pill.timer_total_seconds;
            snapshot.pill.timer_remaining_s = clock_valid ? pill.TimerRemainingSeconds(now_unix) : 0;
            snapshot.pill.text = pill.text;
            snapshot.has_pill = true;
            snapshot.pill_revision = pill_revision;
            timer_active_ = clock_valid && pill.TimerRunning(now_unix);
            timer_remaining_s_ = snapshot.pill.timer_remaining_s;
            ble_synced = true;
        }
        // Soft kitchen-timer completion chime (once per revision, respecting quiet hours).
        static uint32_t last_timer_chime_rev = 0;
        if (clock_valid && pill.has_timer && pill.chime_on_expire &&
            pill.timer_end_unix != 0 && now_unix >= static_cast<int64_t>(pill.timer_end_unix) &&
            now_unix < static_cast<int64_t>(pill.timer_end_unix) + 120 &&
            pill_revision != last_timer_chime_rev) {
            last_timer_chime_rev = pill_revision;
            const bool quiet = audio::IsQuietHours(snapshot.clock.value.hour, snapshot.clock.value.minute);
            if (audio_ && !quiet) {
                audio_->PlayChime(audio::ChimeId::kTimerDone, 75);
            }
        }
    }
    // Soft weather/storm arrival chime (once per new high-severity revision, respecting quiet hours).
    static uint32_t last_alert_chime_rev = 0;
    if (alert_active && alert.severity >= companion::kAlertSeverityAdvisory &&
        alert_revision != last_alert_chime_rev) {
        last_alert_chime_rev = alert_revision;
        const bool quiet = clock_valid &&
            audio::IsQuietHours(snapshot.clock.value.hour, snapshot.clock.value.minute);
        if (audio_ && !quiet) {
            audio_->PlayChime(
                alert.severity >= companion::kAlertSeverityStorm
                    ? audio::ChimeId::kUrgentAlert
                    : audio::ChimeId::kRainDrop,
                70);
        }
    }
    if (ble_synced) {
        std::snprintf(snapshot.sync_source.data(), snapshot.sync_source.size(), "%s", "BLE");
    }
#endif
    snapshot.panel_temp_deci_c = power::ReadPowerTelemetry().panel_temp_deci_c;
    snapshot.audio_muted = audio_ != nullptr && audio_->Muted();
    snapshot.quiet_hours_active =
        snapshot.clock.source != time::ClockSource::Uptime &&
        audio::IsQuietHours(snapshot.clock.value.hour, snapshot.clock.value.minute);
    if (custom_card_1bpp_) {
        snapshot.custom_card_1bpp = custom_card_1bpp_.get();
        snapshot.custom_card_size = app::SleepCoverSnapshot::kCustomCardBytes;
        snapshot.custom_card_revision = custom_card_revision_;
    }
    snapshot.carousel_card = ActiveCarouselCard();
    return snapshot;
}

esp_err_t TerminalApp::PresentSleepCover(const app::SleepCoverSnapshot& snapshot, app::SleepCoverStyle style,
                                        bool preview, bool preference_saved) {
#if CONFIG_NOTE4_ENABLE_BOOK_STORAGE
    storage::BookFile file;
    if (style == app::SleepCoverStyle::Picture && storage_ && storage_->OpenCover(&file) == ESP_OK) {
        const app::SleepCoverImage picture{&file, [](void* context, uint32_t offset, void* output, std::size_t size) {
            return static_cast<storage::BookFile*>(context)->Read(storage::cover::kHeaderSize + offset, output, size);
        }};
        return ui_.ShowSleepCover(snapshot, style, preview, preference_saved, &picture);
    }
#endif
    return ui_.ShowSleepCover(snapshot, style, preview, preference_saved);
}

class TerminalApp::SleepCoverApplication final : public sdk::Application {
public:
    explicit SleepCoverApplication(TerminalApp& owner) : owner_(owner) {}
    sdk::Status Enter(sdk::ApplicationContext& context) override {
        owner_.BindScenes(controller_);
        const auto result = controller_.Start(owner_.sleep_cover_style_);
        return sdk::IsOk(result) ? Apply(note4::app::SleepCoverDecision::RenderQuality, context) : result;
    }
    sdk::Status HandleEvent(const sdk::InputEvent& event, sdk::ApplicationContext& context) override {
        return Apply(controller_.Handle(event), context);
    }
    sdk::Status HandleIdle(sdk::ApplicationContext& context) override { return Apply(controller_.Tick(), context); }
    sdk::Status Render(const sdk::RenderRequest& request) override {
        const auto result = controller_.scene() == note4::app::SleepCoverScene::Choose
            ? owner_.ui_.ShowSleepCoverMenu(controller_.selected(), owner_.sleep_cover_style_,
                owner_.sleep_cover_saved_ ? nullptr : Tr(Text::CoverSaveRetry),
                request.intent == sdk::RenderIntent::Quality)
            : owner_.PresentSleepCover(snapshot_, controller_.selected(), true, owner_.sleep_cover_saved_);
        controller_.Presented(result == ESP_OK);
        return ToSdkStatus(result);
    }
    sdk::Status Exit() override { controller_.Stop(); return sdk::Status::Ok; }

private:
    sdk::Status Apply(note4::app::SleepCoverDecision decision, sdk::ApplicationContext& context) {
        using Decision = note4::app::SleepCoverDecision;
        if (decision == Decision::Choose) {
            if (controller_.selected() != owner_.sleep_cover_style_ || !owner_.sleep_cover_saved_) {
                owner_.sleep_cover_style_ = controller_.selected();
                owner_.sleep_cover_saved_ = owner_.storage_->SetUInt32(note4::app::kSleepCoverSettingKey,
                    static_cast<uint32_t>(owner_.sleep_cover_style_)) == ESP_OK;
            }
            snapshot_ = owner_.ReadSleepCover();
            decision = Decision::RenderQuality;
        }
        if (decision == Decision::RenderFast || decision == Decision::RenderQuality)
            context.RequestRender({0, 24, 400, 276}, decision == Decision::RenderQuality
                ? sdk::RenderIntent::Quality : sdk::RenderIntent::Fast);
        else if (decision == Decision::Back) return owner_.RequestBack(context);
        else if (decision == Decision::Shutdown) context.RequestCommand(sdk::AppCommand::Shutdown());
        return sdk::Status::Ok;
    }
    TerminalApp& owner_;
    note4::app::SleepCoverController controller_;
    note4::app::SleepCoverSnapshot snapshot_{};
};

sdk::Status TerminalApp::CreateSleepCover(TerminalApp& owner, sdk::Application** output) {
    return CreateApplication<SleepCoverApplication>(owner, output);
}

}  // namespace note4::terminal
