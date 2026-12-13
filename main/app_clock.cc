#include "note4_locale.h"
#include "terminal_internal.h"

#include <cstdio>
#include <cstring>

#include "note4_clock_editor.h"
#include "note4_first_party_app_controllers.h"
#include "note4_log_event.h"
#include "note4_scene_manager.h"

using note4::i18n::Tr;
using note4::i18n::Text;

namespace note4::terminal {

class TerminalApp::ClockApplication final : public sdk::Application {
public:
    explicit ClockApplication(TerminalApp& owner)
        : owner_(&owner), scenes_(handlers_, std::size(handlers_), this) {}

    sdk::Status Enter(sdk::ApplicationContext& context) override {
        owner_->BindScenes(scenes_);
        ReadSnapshot();
        const auto started = scenes_.Start(kClock);
        if (!sdk::IsOk(started)) return started;
        dirty_ = false;
        return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Quality)
                   ? sdk::Status::Ok : sdk::Status::InternalError;
    }
    sdk::Status HandleEvent(const sdk::InputEvent& event,
                            sdk::ApplicationContext& context) override {
        const auto key = app::MapNavigation(event);
        if (key == app::Navigation::Shutdown) {
            context.RequestCommand(sdk::AppCommand::Shutdown());
            return sdk::Status::Ok;
        }
        const auto previous_scene = scenes_.current();
        const bool retry = dirty_;
        const auto type = key == app::Navigation::Back ? app::SceneEvent::Type::Back
                                                       : app::SceneEvent::Type::Input;
        if (!scenes_.Dispatch({type, event}) && type == app::SceneEvent::Type::Back)
            return owner_->RequestBack(context);
        if (dirty_) {
            context.RequestRender({0, 0, 400, 300}, retry || scenes_.current() != previous_scene
                ? sdk::RenderIntent::Quality : sdk::RenderIntent::Fast);
            dirty_ = false;
        }
        return sdk::Status::Ok;
    }
    sdk::Status HandleIdle(sdk::ApplicationContext& context) override {
        if (dirty_) {
            dirty_ = false;
            return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Quality)
                ? sdk::Status::Ok : sdk::Status::InternalError;
        }
        if (scenes_.current() != kClock || owner_->time_->MonotonicMicroseconds() < next_read_us_)
            return sdk::Status::Ok;
        const app::SleepCoverSnapshot previous = snapshot_;
        const auto previous_status = status_;
        ReadSnapshot();
        if (SnapshotChanged(previous, snapshot_) ||
            previous_status.rtc_persisted != status_.rtc_persisted ||
            previous_status.persistence_pending != status_.persistence_pending ||
            previous_status.utc_offset_known != status_.utc_offset_known) {
            context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Fast);
        }
        return sdk::Status::Ok;
    }
    sdk::Status Render(const sdk::RenderRequest& request) override {
        const bool quality = request.intent == sdk::RenderIntent::Quality;
        sdk::Status result;
        if (scenes_.current() == kEdit) {
            result = RenderEditor(quality);
        } else {
            snapshot_.sticker_mode = true;
            result = ToSdkStatus(owner_->ui_.ShowStickerCarousel(snapshot_, quality));
        }
        dirty_ = !sdk::IsOk(result);
        return result;
    }
    sdk::Status Exit() override { scenes_.Stop(); return sdk::Status::Ok; }

private:
    static constexpr app::SceneId kClock = 0, kEdit = 1;
    static void EnterScene(void* context, app::SceneId scene) {
        auto& self = *static_cast<ClockApplication*>(context);
        if (scene == kClock) self.ReadSnapshot();
        self.dirty_ = true;
    }
    static bool OnSceneEvent(void* context, const app::SceneEvent& event) {
        auto& self = *static_cast<ClockApplication*>(context);
        if (event.type != app::SceneEvent::Type::Input) return false;
        const auto key = app::MapNavigation(event.input);
        if (self.scenes_.current() == kClock) {
            if (key == app::Navigation::Previous) {
                self.owner_->ShiftCarouselCard(-1);
                self.ReadSnapshot();
                self.dirty_ = true;
                return true;
            }
            if (key == app::Navigation::Next) {
                self.owner_->ShiftCarouselCard(+1);
                self.ReadSnapshot();
                self.dirty_ = true;
                return true;
            }
            if (key == app::Navigation::Confirm) {
                if (self.snapshot_.carousel_card == 1 && self.snapshot_.has_alert) {
                    self.owner_->DismissAlert(self.snapshot_.alert_revision);
                    self.ReadSnapshot();
                    self.dirty_ = true;
                    return true;
                }
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
                self.owner_->PulseBeaconSync();
                self.ReadSnapshot();
                self.dirty_ = true;
                return true;
#else
                self.editor_.Begin(self.owner_->time_->Now().value,
                                   self.owner_->time_->Status().utc_offset_seconds);
                self.save_failed_ = false;
                self.scenes_.Push(kEdit);
                self.dirty_ = true;
                return true;
#endif
            }
            return false;
        }
        if (key == app::Navigation::Confirm) {
            if (self.editor_.field() == app::ClockEditor::Save) {
                const auto saved = self.owner_->time_->SetLocalTime(
                    self.editor_.value(), self.editor_.offset_seconds());
                if (saved == ESP_OK) {
                    self.scenes_.Pop();
                } else {
                    self.save_failed_ = true;
                }
                if (saved != ESP_OK)
                    NOTE4_LOGW(kTag, "clock_save_failed", "error=%s",
                               note4::log::Token(esp_err_to_name(saved)).c_str());
                else if (self.owner_->time_->Status().persistence_pending)
                    NOTE4_LOGW(kTag, "clock_save_retry", "");
            } else {
                self.editor_.Next();
            }
        } else if (key == app::Navigation::Previous || key == app::Navigation::Next) {
            self.editor_.Adjust(key == app::Navigation::Previous ? 1 : -1);
            self.save_failed_ = false;
        } else {
            return false;
        }
        self.dirty_ = true;
        return true;
    }
    static constexpr app::SceneHandler handlers_[] = {
        {EnterScene, OnSceneEvent, nullptr}, {EnterScene, OnSceneEvent, nullptr},
    };

    static bool SnapshotChanged(const app::SleepCoverSnapshot& a, const app::SleepCoverSnapshot& b) {
        const app::ClockMinute prev_min{a.clock.value.year, a.clock.value.month, a.clock.value.day,
                                        a.clock.value.hour, a.clock.value.minute};
        const app::ClockMinute next_min{b.clock.value.year, b.clock.value.month, b.clock.value.day,
                                        b.clock.value.hour, b.clock.value.minute};
        if (app::ClockDisplayChanged(prev_min, next_min)) return true;
        if (a.clock.source != b.clock.source) return true;
        if (a.carousel_card != b.carousel_card) return true;
        if (a.power.battery_valid != b.power.battery_valid ||
            a.power.battery_absent != b.power.battery_absent ||
            a.power.battery_percent != b.power.battery_percent) return true;
        if (a.has_alert != b.has_alert || a.alert_revision != b.alert_revision) return true;
        if (a.has_pill != b.has_pill || a.pill_revision != b.pill_revision ||
            a.pill.has_timer != b.pill.has_timer ||
            (a.pill.timer_remaining_s / 15U) != (b.pill.timer_remaining_s / 15U) ||
            std::strcmp(a.pill.text.data(), b.pill.text.data()) != 0) return true;
        if (a.audio_muted != b.audio_muted ||
            (a.panel_temp_deci_c / 10) != (b.panel_temp_deci_c / 10)) return true;
        if (a.has_weather != b.has_weather ||
            a.weather_code != b.weather_code ||
            a.weather_deci_celsius != b.weather_deci_celsius ||
            std::strcmp(a.weather_line.data(), b.weather_line.data()) != 0) return true;
        if (a.has_todo != b.has_todo ||
            a.todo.item_count != b.todo.item_count ||
            a.todo.updated_at != b.todo.updated_at ||
            a.todo.has_more_items != b.todo.has_more_items) return true;
        for (std::size_t i = 0; i < b.todo.item_count && i < b.todo.items.size(); ++i) {
            if (a.todo.items[i].completed != b.todo.items[i].completed ||
                a.todo.items[i].priority != b.todo.items[i].priority ||
                std::strcmp(a.todo.items[i].text.data(), b.todo.items[i].text.data()) != 0) {
                return true;
            }
        }
        return false;
    }

    sdk::Status RenderEditor(bool quality) {
        const auto& value = editor_.value();
        std::array<std::array<char, 40>, app::ClockEditor::Count> rows{};
        std::snprintf(rows[0].data(), rows[0].size(), Tr(Text::YearValue), value.year);
        std::snprintf(rows[1].data(), rows[1].size(), Tr(Text::MonthValue), value.month);
        std::snprintf(rows[2].data(), rows[2].size(), Tr(Text::DayValue), value.day);
        std::snprintf(rows[3].data(), rows[3].size(), Tr(Text::HourValue), value.hour);
        std::snprintf(rows[4].data(), rows[4].size(), Tr(Text::MinuteValue), value.minute);
        const int offset = editor_.offset_seconds();
        const int magnitude = offset < 0 ? -offset : offset;
        std::snprintf(rows[5].data(), rows[5].size(), Tr(Text::UtcValue),
                      offset < 0 ? '-' : '+', magnitude / 3600, magnitude / 60 % 60);
        std::snprintf(rows[6].data(), rows[6].size(), "%s", save_failed_ ? Tr(Text::SaveClockRetry) : Tr(Text::SaveClock));
        std::array<const char*, app::ClockEditor::Count> labels{};
        for (std::size_t i = 0; i < labels.size(); ++i) labels[i] = rows[i].data();
        const char* footer = editor_.field() == app::ClockEditor::Save ?
            Tr(Text::NavClockSave) : Tr(Text::NavClockNext);
        return ToSdkStatus(owner_->ui_.ShowMenu(Tr(Text::SetClock), labels.data(), labels.size(), editor_.field(), footer, quality));
    }

    void ReadSnapshot() {
        snapshot_ = owner_->ReadSleepCover();
        snapshot_.sticker_mode = true;
        status_ = owner_->time_->Status();
        next_read_us_ = owner_->time_->MonotonicMicroseconds() + 1000000;
    }

    TerminalApp* owner_;
    app::SceneManager scenes_;
    app::ClockEditor editor_;
    app::SleepCoverSnapshot snapshot_{};
    time::ClockStatus status_{};
    bool dirty_ = false, save_failed_ = false;
    int64_t next_read_us_ = 0;
};

sdk::Status TerminalApp::CreateClock(TerminalApp& owner, sdk::Application** output) {
    return CreateApplication<ClockApplication>(owner, output);
}

}  // namespace note4::terminal
