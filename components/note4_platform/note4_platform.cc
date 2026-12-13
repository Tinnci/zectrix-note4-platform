#include "note4_platform.h"

#include <cassert>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "esp_system.h"
#include "note4_board.h"
#include "note4_boot_esp.h"
#include "note4_health_esp.h"
#include "note4_log_event.h"
#include "sdkconfig.h"
#include <cstdlib>
#if CONFIG_NOTE4_ENABLE_USB_HOST
#include "note4_host_protocol.h"
#endif
#if CONFIG_NOTE4_ENABLE_USB_CLI
#include "note4_platform_diagnostics.h"
#include "note4_cli_usb.h"
#endif
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
#include "note4_connectivity_service.h"
#include "note4_nfc_service.h"
#endif
#include "note4_audio_service.h"
#include "note4_display_calibration_store.h"
#include "note4_display_service.h"
#include "note4_input_service.h"
#include "note4_power_service.h"
#include "note4_power_telemetry.h"
#include "note4_self_test.h"
#include "note4_storage_service.h"
#include "note4_system_service.h"
#include "note4_time_service.h"
#if CONFIG_NOTE4_ENABLE_UPDATE
#include "note4_update_esp.h"
#endif

namespace note4 {

namespace {
// Keep legacy factories and hardware ownership in the composition root. The
// bindings are members of Impl, so lifecycle adaptation adds no allocations.
template <typename Interface, typename Owner, typename Storage = std::unique_ptr<Interface>>
class ServiceBinding final : public ServiceProvider<Interface> {
public:
    using Operation = esp_err_t (*)(Owner&);
    ServiceBinding(Owner& owner, Storage& instance, Operation init,
                   Operation start = nullptr, Operation stop = nullptr)
        : owner_(owner), instance_(instance), init_(init), start_(start), stop_(stop) {}

    esp_err_t Init() override { return init_ ? init_(owner_) : ESP_OK; }
    esp_err_t Start() override { return start_ ? start_(owner_) : ESP_OK; }
    esp_err_t Stop() override {
        if (stop_) return stop_(owner_);
        if constexpr (std::is_pointer_v<Storage>) {
            instance_ = nullptr;
        } else {
            instance_.reset();
        }
        return ESP_OK;
    }
    Interface* GetInterface() override {
        if constexpr (std::is_pointer_v<Storage>) {
            return instance_;
        } else {
            return instance_.get();
        }
    }

private:
    Owner& owner_;
    Storage& instance_;
    Operation init_, start_, stop_;
};

template <typename T, typename Factory>
esp_err_t Adopt(std::unique_ptr<T>& target, Factory&& factory) {
    T* raw = nullptr;
    const esp_err_t err = factory(&raw);
    target.reset(raw);
    return err;
}
}  // namespace

struct Platform::Impl {
    const ServiceRegistry* services = nullptr;
    system::EspHealthWatchdog health_watchdog;
    system::HealthSupervisor health{health_watchdog};
#if CONFIG_NOTE4_ENABLE_UPDATE
    update::EspUpdateBackend update_backend;
    update::UpdateService update{update_backend};
    update::BootGuard* boot_facade = &update.Boot();
#else
    update::EspBootBackend boot_backend;
    update::BootGuard boot{boot_backend};
    update::BootGuard* boot_facade = &boot;
#endif
    Note4Board board;
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
    std::unique_ptr<nfc::NfcService> nfc_service;
    std::unique_ptr<connectivity::ConnectivityService> connectivity;
#endif
    std::unique_ptr<input::InputService> input;
    std::unique_ptr<power::PowerService> power;
    std::unique_ptr<time::TimeService> time;
    std::unique_ptr<storage::StorageService> storage;
    std::unique_ptr<system::SystemService> system;
    std::unique_ptr<display::DisplayService> display;
    std::unique_ptr<audio::AudioService> audio;
    std::unique_ptr<Note4SelfTest> diagnostics;
    uint64_t telemetry_cursor = 0;
#if CONFIG_NOTE4_ENABLE_USB_HOST
    host::Channel host_channel;
    host::Protocol host_protocol{host_channel};
    host::Channel* host_facade = &host_channel;
    ServiceBinding<host::Channel, Impl, host::Channel*> host_binding{
        *this, host_facade, nullptr, nullptr, [](Impl& self) {
            self.host_channel.Disable();
            return ESP_OK;
        }};
#endif
#if CONFIG_NOTE4_ENABLE_USB_CLI
    std::unique_ptr<cli::CliUsbService> cli_usb;
    std::unique_ptr<PlatformDiagnostics> maintenance;
#endif

    void StopMaintenance() {
#if CONFIG_NOTE4_ENABLE_USB_HOST
        host_channel.Disable();
#endif
#if CONFIG_NOTE4_ENABLE_USB_CLI
        if (maintenance != nullptr) maintenance->Shutdown();
        if (cli_usb != nullptr) cli_usb->Stop();
#endif
    }

    static esp_err_t KeepForPowerTransition(Impl&) { return ESP_OK; }
    ServiceBinding<update::BootGuard, Impl, update::BootGuard*> boot_binding{
        *this, boot_facade, [](Impl& self) {
            const auto result = self.boot_facade->BeginBoot();
            if (result != update::Result::kOk) {
                NOTE4_LOGE("update", "boot_protection_failed", "error=%s",
                           note4::log::Token(update::ResultName(result)).c_str());
                return ESP_FAIL;
            }
            const auto boot = self.boot_facade->ReadBootStatus();
            NOTE4_LOGI("update", "boot_layout",
                       "running=0x%08lx selected=0x%08lx update=0x%08lx state=%u layout=%s",
                       static_cast<unsigned long>(boot.running.address),
                       static_cast<unsigned long>(boot.boot.address),
                       static_cast<unsigned long>(boot.next_update.address),
                       static_cast<unsigned>(boot.image_state),
                       note4::log::Token(update::ResultName(boot.layout_result)).c_str());
            if (boot.confirmation_pending && !boot.rollback_available)
                NOTE4_LOGW("update", "boot_fallback_unavailable", "");
            return boot.confirmation_pending ? ESP_OK : self.health.Start();
        }, nullptr, KeepForPowerTransition};
#if CONFIG_NOTE4_ENABLE_UPDATE
    update::UpdateService* update_facade = &update;
    ServiceBinding<update::UpdateService, Impl, update::UpdateService*> update_binding{
        *this, update_facade, nullptr, nullptr, [](Impl& self) {
            // Stopping a provider must never confirm a trial image or disarm its watchdog.
            self.update.AbortFirmware();
            return ESP_OK;
        }};
#endif
    ServiceBinding<input::InputService, Impl> input_binding{
        *this, input, [](Impl& self) {
            esp_err_t err = self.board.Init();
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
            if (err == ESP_OK && self.board.HasNfc() && self.board.nfc() != nullptr)
                err = Adopt(self.nfc_service, [&](nfc::NfcService** out) {
                    return nfc::NfcService::Attach(*self.board.nfc(), out);
                });
#endif
            if (err == ESP_OK)
                err = Adopt(self.input, [&](input::InputService** out) {
                    return input::InputService::Attach(self.board, out);
                });
            return err;
        }, nullptr, KeepForPowerTransition};
    ServiceBinding<power::PowerService, Impl> power_binding{
        *this, power, [](Impl& self) {
            return Adopt(self.power, [&](power::PowerService** out) {
                return power::PowerService::Attach(self.board, out);
            });
        },
        nullptr, KeepForPowerTransition};
    ServiceBinding<time::TimeService, Impl> time_binding{
        *this, time, [](Impl& self) {
            return Adopt(self.time, [&](time::TimeService** out) {
                return time::TimeService::Attach(self.board, out);
            });
        },
        [](Impl& self) {
            const esp_err_t restored = self.time->Initialize(*self.storage);
            if (restored == ESP_OK)
                NOTE4_LOGI("time", "clock_restored", "source=rtc");
            else
                NOTE4_LOGW("time", "clock_restore_failed", "error=%s setup=available",
                           note4::log::Token(esp_err_to_name(restored)).c_str());
            return ESP_OK;
        }};
    ServiceBinding<storage::StorageService, Impl> storage_binding{
        *this, storage, [](Impl& self) {
            return Adopt(self.storage, [&](storage::StorageService** out) {
                return storage::StorageService::Create(out);
            });
        },
        [](Impl& self) {
            const auto result = self.storage->Initialize();
            self.health.SetStorageError(result);
            if (result != ESP_OK)
                NOTE4_LOGE("platform", "settings_load_failed",
                           "error=%s stored_record=preserved radios=disabled",
                           note4::log::Token(esp_err_to_name(result)).c_str());
            return ESP_OK;
        }};
    ServiceBinding<system::SystemService, Impl> system_binding{
        *this, system, [](Impl& self) {
            return Adopt(self.system, [&](system::SystemService** out) {
                return system::SystemService::Attach(self.board, out);
            });
        },
        [](Impl& self) {
            system::SystemSnapshot snapshot;
            if (self.system->ReadSnapshot(&snapshot) == ESP_OK) self.health.SetResetReason(snapshot.reset_reason);
            return ESP_OK;
        }};
    ServiceBinding<display::DisplayService, Impl> display_binding{
        *this, display, [](Impl& self) {
            return Adopt(self.display, [&](display::DisplayService** out) {
                return display::DisplayService::Create(out);
            });
        },
        [](Impl& self) {
            display::PhysicsParameters model;
            bool model_saved = false;
            const auto model_error = display::LoadModel(*self.storage, &model, &model_saved);
            if (model_error != ESP_OK)
                NOTE4_LOGW("display", "model_fallback", "error=%d stored_record=preserved",
                           model_error);
            if (!self.display->SetPhysicsParameters(model))
                return ESP_ERR_INVALID_ARG;
            NOTE4_LOGI("display", "model_loaded", "source=%s revision=%lu",
                       note4::log::Token(model_saved ? "nvs" : "builtin").c_str(),
                       static_cast<unsigned long>(model.revision));
            note4_epd_calibration_t calibration{};
            bool saved = false;
            const auto loaded = display::LoadCalibration(*self.storage, &calibration, &saved);
            if (loaded != ESP_OK)
                NOTE4_LOGW("display", "calibration_fallback", "error=%s stored_record=preserved",
                           note4::log::Token(esp_err_to_name(loaded)).c_str());
            const auto applied = self.display->SetCalibration(calibration);
            if (applied == ESP_OK)
                NOTE4_LOGI(
                    "display", "calibration_loaded", "source=%s revision=%lu measured=0x%04x",
                    note4::log::Token(saved ? "nvs" : "builtin").c_str(),
                    static_cast<unsigned long>(calibration.revision), calibration.measured_levels);
            return applied;
        }};
    ServiceBinding<Note4SelfTest, Impl> diagnostics_binding{
        *this, diagnostics, [](Impl& self) {
            self.diagnostics.reset(new (std::nothrow) Note4SelfTest(
                self.board, *self.input, *self.power, *self.time, *self.storage, *self.system));
            return self.diagnostics ? ESP_OK : ESP_ERR_NO_MEM;
        }};
    ServiceBinding<audio::AudioService, Impl> audio_binding{
        *this, audio, [](Impl& self) {
            return Adopt(self.audio, [&](audio::AudioService** out) {
                return audio::AudioService::Attach(self.board, out);
            });
        }, nullptr, [](Impl& self) {
            if (self.audio) self.audio->StopAndJoin();
            self.audio.reset();
            return ESP_OK;
        }};
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
    ServiceBinding<connectivity::ConnectivityService, Impl> connectivity_binding{
        *this, connectivity, [](Impl& self) {
            connectivity::ConnectivityService* raw = nullptr;
            const auto result = connectivity::ConnectivityService::Create(&raw);
            self.connectivity.reset(raw);
            if (result != connectivity::ConnectivityResult::kOk) return ESP_ERR_NO_MEM;
            self.connectivity->SetNfcService(self.nfc_service.get());
            self.connectivity->SetStorageService(self.storage.get());
            return ESP_OK;
        }, [](Impl& self) {
            // Keep a stopped facade available without starting NimBLE's NVS path.
            const auto health = self.health.Snapshot();
            const bool calendar_wake = self.power->IsScheduledWake() &&
                !self.boot_facade->ReadBootStatus().confirmation_pending;
            if (health.storage_error != ESP_OK || health.recovery_boot || calendar_wake) {
                NOTE4_LOGW("platform", "recovery_boot", "radios=disabled");
                return ESP_OK;
            }
            return self.connectivity->Initialize() == connectivity::ConnectivityResult::kOk ? ESP_OK : ESP_FAIL;
        }, [](Impl& self) {
            self.connectivity.reset();
            self.nfc_service.reset();
            return ESP_OK;
        }};
#endif
#if CONFIG_NOTE4_ENABLE_USB_CLI
    ServiceBinding<cli::CliUsbService, Impl> maintenance_binding{
        *this, cli_usb, [](Impl& self) {
            self.maintenance.reset(new (std::nothrow) PlatformDiagnostics(
                *self.services, *self.system, *self.display, *self.input, *self.time, self.health
#if CONFIG_NOTE4_ENABLE_USB_HOST
                , &self.host_protocol
#endif
            ));
            if (!self.maintenance) return ESP_ERR_NO_MEM;
            self.cli_usb.reset(new (std::nothrow) cli::CliUsbService);
            return self.cli_usb ? ESP_OK : ESP_ERR_NO_MEM;
        }, [](Impl& self) { return self.cli_usb->Start(&self.maintenance->executor()); },
        [](Impl& self) {
            self.StopMaintenance();
            self.cli_usb.reset();
            self.maintenance.reset();
            return ESP_OK;
        }};
#endif

    esp_err_t RegisterServices(ServiceRegistry& registry) {
        services = &registry;
        esp_err_t err = registry.Register(boot_binding);
#if CONFIG_NOTE4_ENABLE_UPDATE
        if (err == ESP_OK) err = registry.Register(update_binding);
#endif
        if (err == ESP_OK) err = registry.Register(input_binding);
        if (err == ESP_OK) err = registry.Register(power_binding);
        if (err == ESP_OK) err = registry.Register(storage_binding);
        if (err == ESP_OK) err = registry.Register(time_binding);
        if (err == ESP_OK) err = registry.Register(system_binding);
        if (err == ESP_OK) err = registry.Register(display_binding);
        if (err == ESP_OK) err = registry.Register(audio_binding);
        if (err == ESP_OK) err = registry.Register(diagnostics_binding);
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
        if (err == ESP_OK) err = registry.Register(connectivity_binding);
#endif
#if CONFIG_NOTE4_ENABLE_USB_HOST
        if (err == ESP_OK) err = registry.Register(host_binding);
#endif
#if CONFIG_NOTE4_ENABLE_USB_CLI
        if (err == ESP_OK) err = registry.Register(maintenance_binding);
#endif
        return err;
    }
};

Platform::~Platform() { ResetServices(); }

esp_err_t Platform::Initialize() {
    if (initialized_) return ESP_OK;
    if (initialization_attempted_) return ESP_ERR_INVALID_STATE;
    impl_ = new (std::nothrow) Impl;
    if (impl_ == nullptr) return ESP_ERR_NO_MEM;
    initialization_attempted_ = true;

    esp_err_t err = impl_->RegisterServices(services_);
    if (err == ESP_OK) err = services_.StartAll();
    if (err != ESP_OK) {
        ResetServices();
        return err;
    }
    initialized_ = true;
    return ESP_OK;
}

system::HealthSupervisor& Platform::Health() const {
    assert(initialized_ && impl_ != nullptr);
    return impl_->health;
}

update::Result Platform::ConfirmBoot() {
    if (!initialized_) return update::Result::kInvalidState;
    const auto result = impl_->boot_facade->ConfirmBoot();
    if (result != update::Result::kOk) return result;
    const auto armed = impl_->health.Start();
    return armed == ESP_OK ? update::Result::kOk :
        armed == ESP_ERR_TIMEOUT ? update::Result::kTimeout : update::Result::kIoError;
}

#define NOTE4_PLATFORM_ACCESSOR(Type, Name)         \
    Type& Platform::Name() const {                    \
        auto* service = services_.Get<Type>();         \
        assert(initialized_ && service != nullptr);   \
        return *service;                             \
    }

NOTE4_PLATFORM_ACCESSOR(display::DisplayService, Display)
NOTE4_PLATFORM_ACCESSOR(audio::AudioService, Audio)
NOTE4_PLATFORM_ACCESSOR(input::InputService, Input)
NOTE4_PLATFORM_ACCESSOR(power::PowerService, Power)
NOTE4_PLATFORM_ACCESSOR(time::TimeService, Time)
NOTE4_PLATFORM_ACCESSOR(storage::StorageService, Storage)
NOTE4_PLATFORM_ACCESSOR(system::SystemService, System)
NOTE4_PLATFORM_ACCESSOR(update::BootGuard, Boot)
NOTE4_PLATFORM_ACCESSOR(connectivity::ConnectivityService, Connectivity)
NOTE4_PLATFORM_ACCESSOR(update::UpdateService, Update)
NOTE4_PLATFORM_ACCESSOR(Note4SelfTest, Diagnostics)

#undef NOTE4_PLATFORM_ACCESSOR

void Platform::Poll() {
    if (!initialized_) return;
    if (impl_->display) {
        const auto batch = impl_->display->ReadTelemetry(impl_->telemetry_cursor);
        impl_->telemetry_cursor = batch.next;
        for (uint8_t i = 0; i < batch.count; ++i) {
            const auto& f = batch.frames[i];
            if (f.error != 0) continue;
            const bool is_partial = f.kind == display::RefreshKind::kPartial1Bpp;
            uint32_t energy_mj = (f.energy_uj + 500U) / 1000U;
            if (energy_mj == 0) {
                energy_mj = is_partial ? 18U
                          : (f.kind == display::RefreshKind::kFull2Bpp ||
                             f.kind == display::RefreshKind::kFull4Bpp) ? 90U : 45U;
            }
            const int16_t temp_deci_c =
                (f.flags & display::PanelTemperatureRead) != 0
                    ? static_cast<int16_t>(f.panel_temperature_centi_c / 10)
                    : power::kPanelTempUnknown;
            power::RecordEpdRefresh(!is_partial, energy_mj, temp_deci_c);
        }
    }
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
    companion::ClockSample sample;
    if (impl_->connectivity && impl_->connectivity->TakeClockSample(&sample)) {
        impl_->time->ApplySample({sample.unix_milliseconds, impl_->time->MonotonicMicroseconds(),
            sample.utc_offset_seconds, time::SyncSource::Companion, true});
    }
    time::TimeSample network;
    if (impl_->connectivity && impl_->connectivity->TakeNetworkClockSample(&network))
        impl_->time->ApplySample(network);
    connectivity::ConnectivityService::AudioCommand audio_cmd{};
    if (impl_->connectivity && impl_->audio && impl_->connectivity->TakeAudioCommand(&audio_cmd)) {
        const auto clock = impl_->time->Now();
        const bool quiet = (clock.source != time::ClockSource::Uptime) &&
                           audio::IsQuietHours(clock.value.hour, clock.value.minute);
        if (audio_cmd.kind == connectivity::ConnectivityService::AudioCommand::Kind::kSetMute) {
            impl_->audio->SetMuted(audio_cmd.muted);
        } else if (audio_cmd.kind == connectivity::ConnectivityService::AudioCommand::Kind::kPlayChime) {
            if (audio_cmd.ignore_quiet_hours || !quiet) {
                impl_->audio->PlayChime(static_cast<audio::ChimeId>(audio_cmd.chime_id),
                                        audio_cmd.volume);
            }
        } else if (audio_cmd.kind == connectivity::ConnectivityService::AudioCommand::Kind::kPlayAdpcm) {
            if (audio_cmd.ignore_quiet_hours || !quiet) {
                impl_->audio->PlayAdpcm8k(std::move(audio_cmd.adpcm_data),
                                          audio_cmd.adpcm_size, audio_cmd.volume);
            }
        }
    }
#endif
    impl_->time->Poll();
    PollMaintenance();
}

void Platform::PollMaintenance() {
#if CONFIG_NOTE4_ENABLE_USB_CLI
    if (impl_ != nullptr && impl_->maintenance != nullptr) impl_->maintenance->Poll();
#endif
}

void Platform::StopMaintenance() {
    if (impl_ != nullptr) impl_->StopMaintenance();
}

void Platform::SetMaintenanceDelegate(cli::MaintenanceDelegate* delegate) {
#if CONFIG_NOTE4_ENABLE_USB_CLI
    if (impl_ && impl_->maintenance) impl_->maintenance->SetDelegate(delegate);
#else
    (void)delegate;
#endif
}

esp_err_t Platform::ResetUserData(bool factory) {
    if (!initialized_) return ESP_ERR_INVALID_STATE;
    StopMaintenance();
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
    if (impl_->connectivity && impl_->connectivity->Stop() != connectivity::ConnectivityResult::kOk)
        return ESP_ERR_INVALID_STATE;
#endif
    const auto wiped = impl_->storage->WipeUserFiles();
    if (wiped != ESP_OK && wiped != ESP_ERR_NOT_SUPPORTED) return wiped;
    return factory ? impl_->storage->ResetSettings() : wiped;
}

[[noreturn]] void Platform::Reboot() {
    StopMaintenance();
    ReleaseServices();
    initialized_ = false;
    if (impl_ != nullptr) impl_->health.DisarmForPowerTransition();
    esp_restart();
    std::abort();
}

[[noreturn]] void Platform::Shutdown(uint64_t wake_after_us) {
    assert(initialized_ && impl_ != nullptr && impl_->power != nullptr);
    ReleaseServices();
    initialized_ = false;
    // Lookup has been withdrawn, but this owner retains the final power handle.
    impl_->power->Shutdown([](void* context) {
        static_cast<system::HealthSupervisor*>(context)->DisarmForPowerTransition();
    }, &impl_->health, wake_after_us);
}

void Platform::ReleaseServices() {
    if (impl_ == nullptr) return;
    const auto stopped = services_.StopAll();
    if (stopped != ESP_OK)
        NOTE4_LOGW("platform", "service_stop_failed", "error=%d", stopped);
#if CONFIG_NOTE4_ENABLE_CONNECTIVITY
    // Board initialization can attach NFC before the connectivity provider runs.
    impl_->nfc_service.reset();
#endif
}

void Platform::ResetServices() {
    if (impl_ == nullptr) return;
    ReleaseServices();
    services_.Clear();
    impl_->power.reset();
    impl_->input.reset();
    delete impl_;
    impl_ = nullptr;
    initialized_ = false;
}

}  // namespace note4
