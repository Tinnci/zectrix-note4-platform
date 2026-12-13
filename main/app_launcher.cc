#include "terminal_internal.h"

#include <cstring>

#include "note4_first_party_app_controllers.h"
#include "note4_log_event.h"
#include "note4_navigation.h"
#include "note4_storage_service.h"

namespace note4::terminal {

namespace {
constexpr int64_t kHomeIdleTimeoutUs = 15000000;
constexpr int64_t kAmbientPollIntervalUs = 1000000;

bool AmbientSnapshotChanged(const app::SleepCoverSnapshot& before,
                            const app::SleepCoverSnapshot& after) {
    return before.carousel_card != after.carousel_card ||
           before.clock.source != after.clock.source ||
           before.clock.value.year != after.clock.value.year ||
           before.clock.value.month != after.clock.value.month ||
           before.clock.value.day != after.clock.value.day ||
           before.clock.value.hour != after.clock.value.hour ||
           before.clock.value.minute != after.clock.value.minute ||
           before.power.battery_valid != after.power.battery_valid ||
           before.power.battery_percent != after.power.battery_percent ||
           before.power.charging != after.power.charging ||
           before.has_weather != after.has_weather ||
           before.weather_code != after.weather_code ||
           before.weather_deci_celsius != after.weather_deci_celsius ||
           before.has_alert != after.has_alert ||
           before.alert_revision != after.alert_revision ||
           before.has_todo != after.has_todo ||
           before.todo.item_count != after.todo.item_count ||
           before.todo.updated_at != after.todo.updated_at ||
           before.has_pill != after.has_pill ||
           before.pill_revision != after.pill_revision ||
           before.pill.timer_remaining_s != after.pill.timer_remaining_s ||
           before.audio_muted != after.audio_muted ||
           before.custom_card_revision != after.custom_card_revision ||
           (before.custom_card_1bpp != nullptr) != (after.custom_card_1bpp != nullptr);
}
}  // namespace

class TerminalApp::LauncherApplication final : public sdk::Application {
public:
    explicit LauncherApplication(TerminalApp& owner)
        : owner_(&owner),
          controller_(owner.applications_),
          resume_parent_(owner.launcher_back_requested_),
          open_deck_requested_(owner.launcher_open_deck_requested_) {}

    sdk::Status Enter(sdk::ApplicationContext& context) override {
        owner_->BindScenes(controller_);
        uint32_t stored = note4::app::kAutoShowcaseDefault;
        const esp_err_t read = owner_->storage_->GetUInt32(
            note4::app::kAutoShowcaseSettingKey, &stored);
        bool valid = read == ESP_OK &&
            note4::app::NormalizeAutoShowcaseSetting(
                stored, &auto_showcase_);
        if (!valid) {
            auto_showcase_ = note4::app::kAutoShowcaseDefault != 0;
            if (read == ESP_ERR_NOT_FOUND || read == ESP_OK) {
                const esp_err_t repair = owner_->storage_->SetUInt32(
                    note4::app::kAutoShowcaseSettingKey,
                    note4::app::kAutoShowcaseDefault);
                if (repair != ESP_OK) {
                    NOTE4_LOGW(kTag, "default_save_failed", "error=%s",
                               note4::log::Token(esp_err_to_name(repair)).c_str());
                }
            }
        }
        reading_ = owner_->ReadReadingOverview();
        last_input_us_ = owner_->time_->MonotonicMicroseconds();
        auto selection = owner_->launcher_selection_;
        if (!resume_parent_) selection.scene = app::LauncherScene::Home;
        const auto result = controller_.Start(selection);
        ConsumeLaunchFailure();
        if (!sdk::IsOk(result)) return result;

        // Ambient-First Boot: cold boot opens directly on the live 4:3 Smart Tile
        // dashboard; returning from a sub-app or pressing [Apps] from the Quick
        // Inspector opens the minimalist 2x3 App Deck.
        ambient_home_mode_ = !resume_parent_ && !open_deck_requested_;
        owner_->launcher_open_deck_requested_ = false;
        if (ambient_home_mode_) {
            ambient_snapshot_ = owner_->ReadSleepCover();
            next_ambient_poll_us_ = owner_->time_->MonotonicMicroseconds() + kAmbientPollIntervalUs;
            return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Quality)
                       ? sdk::Status::Ok
                       : sdk::Status::InternalError;
        }
        return Apply(controller_.Tick(), context);
    }

    sdk::Status HandleEvent(const sdk::InputEvent& event,
                            sdk::ApplicationContext& context) override {
        last_input_us_ = owner_->time_->MonotonicMicroseconds();
        ConsumeLaunchFailure();
        const auto nav = app::MapNavigation(event);
        if (nav == app::Navigation::Shutdown) {
            pending_open_ = {};
            context.RequestCommand(sdk::AppCommand::Shutdown());
            return sdk::Status::Ok;
        }

        if (ambient_home_mode_) {
            if (nav == app::Navigation::Previous) {
                owner_->ShiftCarouselCard(-1);
                ambient_snapshot_ = owner_->ReadSleepCover();
                return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Fast)
                           ? sdk::Status::Ok : sdk::Status::InternalError;
            }
            if (nav == app::Navigation::Next) {
                owner_->ShiftCarouselCard(+1);
                ambient_snapshot_ = owner_->ReadSleepCover();
                return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Fast)
                           ? sdk::Status::Ok : sdk::Status::InternalError;
            }
            if (nav == app::Navigation::Confirm) {
                if (ambient_snapshot_.carousel_card == 1 && ambient_snapshot_.has_alert) {
                    owner_->DismissAlert(ambient_snapshot_.alert_revision);
                } else {
                    owner_->PulseBeaconSync();
                }
                ambient_snapshot_ = owner_->ReadSleepCover();
                return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Fast)
                           ? sdk::Status::Ok : sdk::Status::InternalError;
            }
            if (nav == app::Navigation::Back) {
                // Hold OK from Ambient Home flips into the 2x3 Minimalist App Deck.
                ambient_home_mode_ = false;
                reading_ = owner_->ReadReadingOverview();
                controller_.Invalidate(true);
                return Apply(controller_.Tick(), context);
            }
            return sdk::Status::Ok;
        }

        // In 2x3 App Deck Home scene, Hold OK returns cleanly to Ambient Home.
        if (controller_.scene() == app::LauncherScene::Home &&
            nav == app::Navigation::Back && !controller_.opening_target()) {
            ambient_home_mode_ = true;
            ambient_snapshot_ = owner_->ReadSleepCover();
            next_ambient_poll_us_ = owner_->time_->MonotonicMicroseconds() + kAmbientPollIntervalUs;
            return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Quality)
                       ? sdk::Status::Ok : sdk::Status::InternalError;
        }

        const auto result = controller_.Handle(event);
        if (!controller_.opening_target() || result.decision == app::LauncherDecision::Shutdown)
            pending_open_ = {};
        return Apply(result, context);
    }

    sdk::Status HandleIdle(sdk::ApplicationContext& context) override {
        ConsumeLaunchFailure();
        if (owner_->launcher_open_deck_requested_) {
            owner_->launcher_open_deck_requested_ = false;
            if (ambient_home_mode_) {
                ambient_home_mode_ = false;
                reading_ = owner_->ReadReadingOverview();
                controller_.Invalidate(true);
                return Apply(controller_.Tick(), context);
            }
        }
        if (ambient_home_mode_) {
            const int64_t now = owner_->time_->MonotonicMicroseconds();
            if (now >= next_ambient_poll_us_) {
                next_ambient_poll_us_ = now + kAmbientPollIntervalUs;
                ambient_scratch_ = owner_->ReadSleepCover();
                if (AmbientSnapshotChanged(ambient_snapshot_, ambient_scratch_)) {
                    ambient_snapshot_ = ambient_scratch_;
                    return context.RequestRender({0, 0, 400, 300}, sdk::RenderIntent::Fast)
                               ? sdk::Status::Ok : sdk::Status::InternalError;
                }
            }
            return sdk::Status::Ok;
        }

        if (pending_open_.target && presented_open_) {
            const auto pending = pending_open_;
            pending_open_ = {};
            return SubmitOpen(pending, context);
        }
        const int64_t now = owner_->time_->MonotonicMicroseconds();
        if (controller_.scene() == app::LauncherScene::Home &&
            auto_showcase_ && owner_->platform_.Health().AutomaticAppsAllowed() &&
            now - last_input_us_ >= kHomeIdleTimeoutUs) {
            last_input_us_ = now;
            return SubmitOpen({app::LauncherDecision::OpenSelected, "showcase"}, context);
        }
        if (controller_.scene() == app::LauncherScene::Home &&
            app::LauncherDateChanged(clock_, owner_->time_->Now())) controller_.Invalidate();
        return Apply(controller_.Tick(), context);
    }

    sdk::Status Render(const sdk::RenderRequest& request) override {
        if (owner_->launcher_open_deck_requested_) {
            owner_->launcher_open_deck_requested_ = false;
            ambient_home_mode_ = false;
            reading_ = owner_->ReadReadingOverview();
        }
        const bool quality = request.intent == sdk::RenderIntent::Quality;
        if (ambient_home_mode_) {
            ambient_snapshot_ = owner_->ReadSleepCover();
            ambient_snapshot_.sticker_mode = true;
            const auto result = owner_->ui_.ShowStickerCarousel(ambient_snapshot_, quality);
            return ToSdkStatus(result);
        }
        clock_ = owner_->time_->Now();
        const auto result = owner_->ui_.ShowLauncher(controller_, clock_, reading_, quality);
        controller_.Presented(result == ESP_OK);
        if (result == ESP_OK && pending_open_.target) presented_open_ = true;
        return ToSdkStatus(result);
    }

    sdk::Status Exit() override {
        owner_->launcher_selection_ = controller_.selection();
        controller_.Stop();
        return sdk::Status::Ok;
    }

private:
    void ConsumeLaunchFailure() {
        if (owner_->launcher_failed_target_.empty()) return;
        controller_.SetEntryState(owner_->launcher_failed_target_.c_str(), app::LauncherEntryState::Unavailable);
        owner_->launcher_failed_target_ = {};
    }
    sdk::Status SubmitOpen(app::LauncherResult result, sdk::ApplicationContext& context) {
        sdk::AppCommand command;
        if (!sdk::AppCommand::Open(result.target, &command)) return sdk::Status::InvalidState;
        const auto submitted = context.RequestCommand(command);
        const bool accepted = submitted == sdk::SubmitResult::Accepted || submitted == sdk::SubmitResult::Superseded;
        if (accepted) {
            owner_->launcher_open_target_ = command.target;
#if CONFIG_NOTE4_ENABLE_READER
            owner_->reader_continue_requested_ = result.decision == app::LauncherDecision::ContinueReading;
#endif
            return sdk::Status::Ok;
        }
        controller_.SetEntryState(result.target, app::LauncherEntryState::Unavailable);
        return Apply(controller_.Tick(), context);
    }
    sdk::Status Apply(app::LauncherResult result, sdk::ApplicationContext& context) {
        using Decision = app::LauncherDecision;
        sdk::AppCommand command;
        switch (result.decision) {
            case Decision::RenderFast:
            case Decision::RenderQuality:
                return context.RequestRender({0, 24, 400, 276}, result.decision == Decision::RenderQuality
                    ? sdk::RenderIntent::Quality : sdk::RenderIntent::Fast)
                    ? sdk::Status::Ok : sdk::Status::InternalError;
            case Decision::OpenSelected:
            case Decision::ContinueReading:
                if (!controller_.SetEntryState(result.target, app::LauncherEntryState::Opening))
                    return sdk::Status::NotFound;
                pending_open_ = result;
                presented_open_ = false;
                // One foreground frame acknowledges the real queued launch. No timer/task.
                return context.RequestRender({0, 24, 400, 276}, sdk::RenderIntent::Fast)
                    ? sdk::Status::Ok : sdk::Status::InternalError;
            case Decision::Shutdown:
                command = sdk::AppCommand::Shutdown();
                break;
            case Decision::None: return sdk::Status::Ok;
        }
        const auto submitted = context.RequestCommand(command);
        const bool accepted = submitted == sdk::SubmitResult::Accepted || submitted == sdk::SubmitResult::Superseded;
#if CONFIG_NOTE4_ENABLE_READER
        if (accepted) owner_->reader_continue_requested_ = result.decision == Decision::ContinueReading;
#endif
        return accepted ? sdk::Status::Ok : sdk::Status::InvalidState;
    }
    TerminalApp* owner_;
    note4::app::LauncherController controller_;
    app::ReadingOverview reading_{};
    app::SleepCoverSnapshot ambient_snapshot_{};
    app::SleepCoverSnapshot ambient_scratch_{};
    time::ClockSnapshot clock_{};
    bool auto_showcase_ = false;
    bool resume_parent_ = false;
    bool open_deck_requested_ = false;
    bool ambient_home_mode_ = true;
    int64_t last_input_us_ = 0;
    int64_t next_ambient_poll_us_ = 0;
    app::LauncherResult pending_open_{};
    bool presented_open_ = false;
};

sdk::Status TerminalApp::CreateLauncher(TerminalApp& owner, sdk::Application** output) {
    const auto result = CreateApplication<LauncherApplication>(owner, output);
    // The candidate owns the return mode, including a failed allocation.
    owner.launcher_back_requested_ = false;
    owner.launcher_open_deck_requested_ = false;
    return result;
}

}  // namespace note4::terminal
