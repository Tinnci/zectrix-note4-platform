#include "note4_connectivity_service_impl.h"

namespace note4::connectivity {

ConnectivitySnapshot ConnectivityService::Snapshot() const {
    ConnectivitySnapshot snapshot{};
    ReadSnapshot(&snapshot, true);
    return snapshot;
}

bool ConnectivityService::TrySnapshot(ConnectivitySnapshot* snapshot) const {
    return ReadSnapshot(snapshot, false);
}

bool ConnectivityService::ReadSnapshot(ConnectivitySnapshot* output, bool wait) const {
    if (!output) return false;
    *output = {};
    if (!impl_) return true;
    BleSnapshot ble;
    if (wait) ble = impl_->ble.Snapshot();
    else if (!impl_->ble.TrySnapshot(&ble)) return false;
    auto& snapshot = *output;
    snapshot.session_id = ble.session_id;
    snapshot.local_pairing_active = ble.local_pairing_active;
    snapshot.encrypted = ble.encrypted;
    snapshot.authenticated = ble.authenticated;
    snapshot.bonded = ble.bonded;
    snapshot.notifications_enabled = ble.notifications_enabled;
    snapshot.ble_data_active = ble.data_active;
    snapshot.ble_mtu = ble.mtu;
    const uint32_t last_sync = impl_->last_sync_ms.load(std::memory_order_acquire);
    if (last_sync != 0) {
        snapshot.has_last_sync = true;
        snapshot.last_sync_age_s = (Impl::MonotonicMilliseconds() - last_sync) / 1000U;
    }
    snapshot.hub_psk_provisioned = impl_->hub_psk_valid.load(std::memory_order_acquire);
    snapshot.protocol_negotiated_local =
        ble.state == BleState::kTransportReady &&
        impl_->protocol_negotiated_local.load() &&
        impl_->protocol_session_id.load() == ble.session_id;
    snapshot.peer_authorized =
        ble.state == BleState::kTransportReady &&
        impl_->peer_authorized.load() &&
        impl_->peer_authorized_session_id.load() == ble.session_id;
    if (impl_->resource_mutex != nullptr && impl_->resource_client != nullptr) {
        SemaphoreGuard guard(impl_->resource_mutex, wait ? portMAX_DELAY : 0);
        if (!guard.locked()) return false;
        snapshot.wifi_credentials_available = impl_->wifi_credentials_available;
        snapshot.user_policy = impl_->resource_conditions.user_policy;
        snapshot.resource_busy = impl_->resource_client->Busy();
        snapshot.wifi_state = impl_->resource_client->WifiState();
        snapshot.wifi_data_active = snapshot.wifi_state == WifiBackendState::kTransferring;
        snapshot.radio_mode = impl_->radio_arbiter.Mode();
#if CONFIG_NOTE4_ENABLE_WIFI_HTTP
        snapshot.wifi = impl_->wifi_driver.CachedSnapshot();
#endif
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
        snapshot.book_transfer_active = impl_->BookBusy();
        if (snapshot.book_transfer_active) {
            snapshot.wifi = impl_->book_share->radio.Snapshot();
            const auto& books = impl_->book_status;
            snapshot.wifi_data_active = books.state == BookTransferState::Sharing && books.client_active;
            snapshot.wifi_state = books.state == BookTransferState::Sharing ? WifiBackendState::kTransferring :
                books.state == BookTransferState::Stopping ?
                    (books.error == BookTransferError::Stop ? WifiBackendState::kStopFailed : WifiBackendState::kStopping) :
                WifiBackendState::kStartingStation;
        }
#endif
        snapshot.resource_decision = impl_->resource_client->Decision();
        snapshot.sync_converged = snapshot.peer_authorized && snapshot.protocol_negotiated_local &&
            impl_->sync_session.Converged();
        snapshot.pending_durable_states = impl_->sync_engine.PendingDurableCount();
    }
    switch (ble.state) {
        case BleState::kIdle: snapshot.state = ConnectivityState::kIdle; break;
        case BleState::kAdvertising:
            snapshot.state = ConnectivityState::kAdvertising; break;
        case BleState::kPairing: snapshot.state = ConnectivityState::kPairing; break;
        case BleState::kConnectedUnsecured:
            snapshot.state = ConnectivityState::kSecuring; break;
        case BleState::kConnectedSecured:
            snapshot.state = ConnectivityState::kSecure; break;
        case BleState::kTransportReady:
            snapshot.state = snapshot.protocol_negotiated_local
                ? ConnectivityState::kProtocolNegotiatedLocal
                : ConnectivityState::kLinkReady;
            break;
        case BleState::kFault: snapshot.state = ConnectivityState::kFault; break;
        default: snapshot.state = ConnectivityState::kStopped; break;
    }
    return true;
}

bool ConnectivityService::TakePairingPasskey(uint32_t* passkey) {
    return impl_ != nullptr && impl_->ble.TakePairingPasskey(passkey);
}

void ConnectivityService::UpdatePower(
    const power::PowerSnapshot& power, companion::ProductPowerState state) {
    if (impl_ == nullptr) return;
    impl_->beacon_external_power.store(power.external_power_present, std::memory_order_release);
    impl_->beacon_charging.store(power.charging, std::memory_order_release);
    impl_->beacon_charge_full.store(power.charge_full, std::memory_order_release);
    impl_->beacon_charge_fault.store(power.charge_fault, std::memory_order_release);
    const bool valid = power.battery_valid && !power.battery_absent;
    const uint8_t pct = valid ? std::min<uint8_t>(power.battery_percent, 100) : 255;
    impl_->beacon_battery_pct.store(pct, std::memory_order_release);
    impl_->beacon_battery_mv.store(valid ? power.battery_mv : 0, std::memory_order_release);
    if (impl_->resource_mutex != nullptr) {
        SemaphoreGuard guard(impl_->resource_mutex);
        impl_->resource_conditions.external_power = power.external_power_present;
        impl_->resource_conditions.battery_percent = valid ? power.battery_percent : 0;
        impl_->resource_conditions.power_state = state;
        impl_->RefreshBeaconStateLocked(false);
    } else {
        impl_->RefreshBeaconStateLocked(false);
    }
    impl_->ble.WakeSessionWaiter();
}

void ConnectivityService::SetBeaconStatus(bool clock_valid, bool low_batt_recovery) {
    if (impl_ == nullptr) return;
    const bool prev_clock =
        impl_->beacon_clock_valid.exchange(clock_valid, std::memory_order_acq_rel);
    const bool prev_recovery =
        impl_->beacon_low_batt_recovery.exchange(low_batt_recovery, std::memory_order_acq_rel);
    if (prev_clock != clock_valid || prev_recovery != low_batt_recovery) {
        impl_->RefreshBeaconState(false);
    }
}

void ConnectivityService::SetUiBeaconTelemetry(uint8_t active_card, bool audio_muted,
                                               bool quiet_hours_active, bool timer_active) {
    if (impl_ == nullptr) return;
    const uint8_t prev_card =
        impl_->beacon_active_card.exchange(active_card, std::memory_order_acq_rel);
    const bool prev_muted =
        impl_->beacon_audio_muted.exchange(audio_muted, std::memory_order_acq_rel);
    const bool prev_quiet =
        impl_->beacon_quiet_hours.exchange(quiet_hours_active, std::memory_order_acq_rel);
    const bool prev_timer =
        impl_->beacon_timer_active.exchange(timer_active, std::memory_order_acq_rel);
    if (prev_card != active_card || prev_muted != audio_muted ||
        prev_quiet != quiet_hours_active || prev_timer != timer_active) {
        impl_->RefreshBeaconState(false);
    }
}

void ConnectivityService::PulseButtonSyncBeacon(uint32_t duration_ms) {
    if (impl_ == nullptr) return;
    const uint32_t clamped = std::clamp<uint32_t>(duration_ms, 1000, 30000);
    uint32_t deadline = Impl::MonotonicMilliseconds() + clamped;
    if (deadline == 0) deadline = 1;
    impl_->button_sync_deadline_ms.store(deadline, std::memory_order_release);
    impl_->RefreshBeaconState(false);
    impl_->ble.WakeSessionWaiter();
}

bool ConnectivityService::TakeAudioCommand(AudioCommand* command) {
    if (impl_ == nullptr || command == nullptr || impl_->resource_mutex == nullptr) {
        return false;
    }
    SemaphoreGuard guard(impl_->resource_mutex);
    if (impl_->pending_audio_command.kind == AudioCommand::Kind::kNone) {
        return false;
    }
    *command = std::move(impl_->pending_audio_command);
    impl_->pending_audio_command = {};
    return true;
}

bool ConnectivityService::TakeCardBitmap(CardBitmapUpdate* update) {
    if (impl_ == nullptr || update == nullptr || impl_->resource_mutex == nullptr) {
        return false;
    }
    SemaphoreGuard guard(impl_->resource_mutex);
    if (!impl_->pending_card_bitmap.valid) {
        return false;
    }
    *update = std::move(impl_->pending_card_bitmap);
    impl_->pending_card_bitmap = {};
    return true;
}

ConnectivityResult ConnectivityService::SetHubPsk(
    const uint8_t key[companion::kHubPskSize]) {
    if (impl_ == nullptr || key == nullptr ||
        IsAllZero(key, companion::kHubPskSize)) {
        return ConnectivityResult::kInvalidState;
    }
    if (impl_->storage_service == nullptr ||
        !impl_->storage_service->IsInitialized()) {
        return ConnectivityResult::kUnavailable;
    }
    const esp_err_t saved =
        impl_->storage_service->SetBlob(kHubPskKey, key, companion::kHubPskSize);
    if (saved != ESP_OK) {
        return ConnectivityResult::kTransportError;
    }
    if (impl_->resource_mutex != nullptr) {
        SemaphoreGuard guard(impl_->resource_mutex);
        std::memcpy(impl_->hub_psk.data(), key, companion::kHubPskSize);
        impl_->hub_psk_valid.store(true, std::memory_order_release);
        impl_->ble.SetHubAuthEnabled(true);
        impl_->RefreshBeaconStateLocked(true);
    } else {
        std::memcpy(impl_->hub_psk.data(), key, companion::kHubPskSize);
        impl_->hub_psk_valid.store(true, std::memory_order_release);
        impl_->ble.SetHubAuthEnabled(true);
        impl_->RefreshBeaconStateLocked(true);
    }
    NOTE4_LOGI(kTag, "hub_psk_saved", "");
    impl_->ble.WakeSessionWaiter();
    return ConnectivityResult::kOk;
}

ConnectivityResult ConnectivityService::ClearHubPsk() {
    if (impl_ == nullptr) return ConnectivityResult::kInvalidState;
    if (impl_->storage_service == nullptr ||
        !impl_->storage_service->IsInitialized()) {
        return ConnectivityResult::kUnavailable;
    }
    const esp_err_t erased = impl_->storage_service->Erase(kHubPskKey);
    if (erased != ESP_OK && erased != ESP_ERR_NOT_FOUND) {
        return ConnectivityResult::kTransportError;
    }
    uint32_t disconnect_session = 0;
    const auto clear_state = [&]() {
        companion::SecureZero(impl_->hub_psk.data(), impl_->hub_psk.size());
        impl_->hub_psk_valid.store(false, std::memory_order_release);
        impl_->ble.SetHubAuthEnabled(false);
        impl_->clock_mailbox.Clear();
        impl_->clock_sample_session_id = 0;
        const auto link = impl_->ble.Snapshot();
        if (!link.bonded && link.session_id != 0 &&
            (link.state == BleState::kConnectedUnsecured ||
             link.state == BleState::kTransportReady)) {
            impl_->peer_authorized.store(false, std::memory_order_release);
            disconnect_session = link.session_id;
        }
        impl_->RefreshBeaconStateLocked(true);
    };
    if (impl_->resource_mutex != nullptr) {
        SemaphoreGuard guard(impl_->resource_mutex);
        clear_state();
    } else {
        clear_state();
    }
    if (disconnect_session != 0) {
        impl_->ble.DisconnectSession(disconnect_session);
    }
    NOTE4_LOGI(kTag, "hub_psk_cleared", "");
    impl_->ble.WakeSessionWaiter();
    return ConnectivityResult::kOk;
}

bool ConnectivityService::HasHubPsk() const {
    return impl_ != nullptr && impl_->hub_psk_valid.load(std::memory_order_acquire);
}

ConnectivityResult ConnectivityService::SetUserPolicy(companion::UserConnectivityPolicy policy) {
    if (impl_ == nullptr || !impl_->initialized.load() ||
        policy > companion::UserConnectivityPolicy::kOffline) return ConnectivityResult::kInvalidState;
    esp_err_t saved = ESP_FAIL;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        if (!impl_->initialized.load()) return ConnectivityResult::kInvalidState;
        saved = StoredConnectivitySettings(impl_->storage_service).SavePolicy(policy);
        if (saved == ESP_OK) impl_->resource_conditions.user_policy = policy;
    }
    impl_->ble.WakeSessionWaiter();
    return saved == ESP_OK ? ConnectivityResult::kOk : ConnectivityResult::kUnavailable;
}

#if CONFIG_NOTE4_ENABLE_WIFI
ConnectivityResult ConnectivityService::ConfigureWifi(const WifiCredentials& credentials) {
    if (impl_ == nullptr || !impl_->initialized.load() ||
        impl_->wifi_credentials == nullptr) return ConnectivityResult::kInvalidState;
    if (!ValidateWifiCredentials(credentials)) return ConnectivityResult::kInvalidState;
    esp_err_t saved = ESP_FAIL;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        if (!impl_->initialized.load()) return ConnectivityResult::kInvalidState;
        if (impl_->resource_client->WifiBusy() || impl_->BookBusy()) {
            return ConnectivityResult::kBusy;
        }
        saved = impl_->wifi_credentials->Save(credentials);
        if (saved == ESP_OK) impl_->wifi_credentials_available = true;
#if CONFIG_NOTE4_ENABLE_WIFI_HTTP
        if (saved == ESP_OK) impl_->resource_conditions.wifi_credentials_available = true;
#endif
    }
    impl_->ble.WakeSessionWaiter();
    return saved == ESP_OK ? ConnectivityResult::kOk : ConnectivityResult::kUnavailable;
}

#else
ConnectivityResult ConnectivityService::ConfigureWifi(const WifiCredentials&) {
    return ConnectivityResult::kUnavailable;
}
#endif

ConnectivityResult ConnectivityService::ClearWifiConfiguration() {
#if CONFIG_NOTE4_ENABLE_WIFI
    if (impl_ == nullptr || !impl_->initialized.load() || impl_->wifi_credentials == nullptr) {
        return ConnectivityResult::kInvalidState;
    }
    bool cleared = false;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        if (!impl_->initialized.load()) return ConnectivityResult::kInvalidState;
        if (impl_->resource_client->WifiBusy() || impl_->BookBusy()) {
            return ConnectivityResult::kBusy;
        }
        const esp_err_t erased = impl_->wifi_credentials->Erase();
        cleared = erased == ESP_OK || erased == ESP_ERR_NOT_FOUND;
        if (cleared) {
            impl_->wifi_credentials_available = false;
            impl_->resource_conditions.wifi_credentials_available = false;
        }
    }
    impl_->ble.WakeSessionWaiter();
    return cleared ? ConnectivityResult::kOk : ConnectivityResult::kUnavailable;
#else
    return ConnectivityResult::kUnavailable;
#endif
}

esp_err_t ConnectivityService::LoadEdgeSettings(EdgeSettings* settings) const {
    return StoredEdgeSettings(impl_ ? impl_->storage_service : nullptr).Load(settings);
}

esp_err_t ConnectivityService::ConfigureEdgeSettings(const EdgeSettings& settings) {
    return StoredEdgeSettings(impl_ ? impl_->storage_service : nullptr).Save(settings);
}
esp_err_t ConnectivityService::ConfigureEdgeToken(const char* token) {
    return StoredEdgeSettings(impl_ ? impl_->storage_service : nullptr).SaveToken(token);
}

ConnectivityResult ConnectivityService::BroadcastPower(const power::PowerSnapshot& power) {
    if (!impl_ || impl_->initialized.load()) return ConnectivityResult::kBusy;
    EdgeSettings settings;
    if (LoadEdgeSettings(&settings) != ESP_OK || !settings.bthome_enabled ||
        !power.battery_valid || power.battery_absent ||
        !EdgePowerAllowed(settings, power.external_power_present, true, power.battery_percent))
        return ConnectivityResult::kUnavailable;
    // IDF nimble_port_stop waits forever internally. A worker owns its entire
    // lifetime so a timeout never frees memory still used by that worker.
    // The owner must proceed to shutdown after this operation, not start BLE.
    struct Work {
        BleLink link;
        power::PowerSnapshot sample;
        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        std::atomic<unsigned> references{2};
        ConnectivityResult result = ConnectivityResult::kTransportError;
        ~Work() { if (done) vSemaphoreDelete(done); }
        static void Release(Work* work) { if (work->references.fetch_sub(1) == 1) delete work; }
    };
    auto* work = new (std::nothrow) Work;
    if (!work) return ConnectivityResult::kUnavailable;
    if (!work->done) { delete work; return ConnectivityResult::kUnavailable; }
    work->sample = power;
    const auto task = [](void* argument) {
        auto* w = static_cast<Work*>(argument);
        if (w->link.InitializeTelemetry(w->sample.battery_percent, w->sample.battery_mv, w->sample.charging) == companion::LinkResult::kOk) {
            const int64_t deadline = esp_timer_get_time() + 3000000;
            bool advertised = false;
            while (esp_timer_get_time() < deadline) {
                w->link.ProcessAdvertiseRequest();
                const auto state = w->link.State();
                if (state == BleState::kFault) break;
                if (state == BleState::kAdvertising) advertised = true;
                if (advertised && state == BleState::kIdle) break;
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            w->link.Stop();
            w->result = advertised ? ConnectivityResult::kOk : ConnectivityResult::kTransportError;
        }
        xSemaphoreGive(w->done);
        Work::Release(w);
        vTaskDelete(nullptr);
    };
    if (xTaskCreate(task, "bthome", 4096, work, 4, nullptr) != pdPASS) {
        delete work; return ConnectivityResult::kUnavailable;
    }
    const bool stopped = xSemaphoreTake(work->done, pdMS_TO_TICKS(6000)) == pdTRUE;
    const auto result = stopped ? work->result : ConnectivityResult::kTransportError;
    Work::Release(work);
    return result;
}

ConnectivityResult ConnectivityService::RequestResource(
    const companion::ResourceRequestMessage& request) {
    if (impl_ == nullptr || !impl_->initialized.load() ||
        impl_->resource_mutex == nullptr || impl_->resource_client == nullptr) {
        return ConnectivityResult::kInvalidState;
    }
    if (request.maximum_response_bytes == 0 ||
        request.maximum_response_bytes > companion::kResourceMaximumBodySize ||
        request.timeout_ms < companion::kResourceMinimumTimeoutMs ||
        request.timeout_ms > companion::kResourceMaximumTimeoutMs) {
        return ConnectivityResult::kInvalidState;
    }
    bool accepted = false;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        if (!impl_->initialized.load()) return ConnectivityResult::kInvalidState;
        if (impl_->BookBusy()) return ConnectivityResult::kBusy;
        uint32_t request_id = esp_random();
        if (request_id == 0) request_id = 1;
        accepted = impl_->resource_client->Begin(
            request_id, request, Impl::MonotonicMilliseconds());
    }
    impl_->ble.WakeSessionWaiter();
    return accepted ? ConnectivityResult::kOk : ConnectivityResult::kBusy;
}

bool ConnectivityService::TakeClockSample(companion::ClockSample* sample) {
    if (!sample || !impl_ || !impl_->initialized.load() || impl_->stop_session_task.load() ||
        !impl_->resource_mutex) return false;
    SemaphoreGuard guard(impl_->resource_mutex, 0);
    if (!guard.locked()) return false;
    if (impl_->clock_sample_session_id == 0) return false;
    const uint32_t authorized_session = impl_->clock_sample_session_id;
    impl_->clock_sample_session_id = 0;
    return impl_->clock_mailbox.Take(
        authorized_session,
        static_cast<uint64_t>(esp_timer_get_time() / 1000), sample);
}

bool ConnectivityService::TakeNetworkClockSample(time::TimeSample* sample) {
#if CONFIG_NOTE4_ENABLE_WIFI_HTTP
    if (!sample || !impl_ || !impl_->initialized.load() || impl_->stop_session_task.load() ||
        !impl_->resource_mutex) return false;
    SemaphoreGuard guard(impl_->resource_mutex, 0);
    if (!guard.locked()) return false;
    return impl_->wifi_driver.TakeClockSample(sample);
#else
    (void)sample;
    return false;
#endif
}

bool ConnectivityService::TakeResourceResponse(ResourceResponse* response) {
    if (impl_ == nullptr || response == nullptr ||
        impl_->resource_mutex == nullptr || impl_->resource_client == nullptr) return false;
    bool received = false;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        received = impl_->resource_client->TakeResponse(response);
    }
    if (received) impl_->ble.WakeSessionWaiter();
    return received;
}

#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
ConnectivityResult ConnectivityService::StartBookTransfer(BookTransferMode mode) {
    if (!impl_ || !impl_->initialized.load() || !impl_->resource_mutex || !impl_->storage_service ||
        (mode != BookTransferMode::Hotspot && mode != BookTransferMode::Station)) return ConnectivityResult::kInvalidState;
    ConnectivityResult result = ConnectivityResult::kOk;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        auto fail = [&](BookTransferError error) {
            impl_->book_status.state = BookTransferState::Failed;
            impl_->book_status.error = error;
            return ConnectivityResult::kUnavailable;
        };
        result = [&]() -> ConnectivityResult {
            if (!impl_->initialized.load()) return ConnectivityResult::kInvalidState;
            if (impl_->BookBusy()) return ConnectivityResult::kBusy;
            impl_->book_status = {};
            impl_->book_status.mode = mode;
            if (impl_->resource_client->Busy()) return fail(BookTransferError::Busy);
            if (!BookPowerAllowed(impl_->resource_conditions)) return fail(BookTransferError::Power);
            if (!BookPolicyAllowed(impl_->resource_conditions)) return fail(BookTransferError::Policy);
            if (!impl_->book_share) impl_->book_share.reset(new (std::nothrow) BookShare);
            if (!impl_->book_share) return fail(BookTransferError::Server);
            WifiCredentials credentials;
            if (mode == BookTransferMode::Station &&
                impl_->wifi_credentials->Load(&credentials) != WifiCredentialResult::kAvailable) return fail(BookTransferError::Credentials);
            storage::BookStorage* books = nullptr;
            if (impl_->storage_service->BeginBookManagement(&books) != ESP_OK) {
                ClearWifiCredentials(&credentials);
                return fail(BookTransferError::Storage);
            }
            std::array<char, 13> code{};
            constexpr char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
            for (std::size_t i = 0; i < code.size() - 1; ++i) code[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
            if (mode == BookTransferMode::Hotspot) {
                std::snprintf(credentials.ssid.data(), credentials.ssid.size(), "NOTE4-%04X", static_cast<unsigned>(esp_random() & 0xffff));
                std::strcpy(credentials.passphrase.data(), code.data());
            }
            const bool started = impl_->book_share->transfer.Begin(*books, mode, credentials, code.data(), Impl::MonotonicMilliseconds());
            ClearWifiCredentials(&credentials);
            code.fill(0);
            if (!started) { books->EndManagement(); return fail(BookTransferError::Server); }
            impl_->book_status = impl_->book_share->transfer.Snapshot();
            impl_->UpdateRadio(Impl::MonotonicMilliseconds());
            return ConnectivityResult::kOk;
        }();
    }
    impl_->ble.WakeSessionWaiter();
    return result;
}

ConnectivityResult ConnectivityService::StopBookTransfer() {
    if (!impl_ || !impl_->resource_mutex) return ConnectivityResult::kOk;
    bool stopped = false;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        stopped = !impl_->book_share || impl_->book_share->transfer.Stop();
        if (impl_->book_share) impl_->book_status = impl_->book_share->transfer.Snapshot();
        if (impl_->resource_client) impl_->UpdateRadio(Impl::MonotonicMilliseconds());
    }
    impl_->ble.WakeSessionWaiter();
    return stopped ? ConnectivityResult::kOk : ConnectivityResult::kTransportError;
}

BookTransferSnapshot ConnectivityService::BookTransferStatus() const {
    if (!impl_ || !impl_->resource_mutex) return {};
    SemaphoreGuard guard(impl_->resource_mutex);
    return impl_->book_status;
}

#else
ConnectivityResult ConnectivityService::StartBookTransfer(BookTransferMode) {
    return ConnectivityResult::kUnavailable;
}
ConnectivityResult ConnectivityService::StopBookTransfer() { return ConnectivityResult::kOk; }
BookTransferSnapshot ConnectivityService::BookTransferStatus() const { return {}; }
#endif

companion::SyncStatus ConnectivityService::PutDurableState(
    uint16_t key, uint32_t revision, const uint8_t* value, std::size_t size) {
    if (impl_ == nullptr || !impl_->initialized.load() || impl_->resource_mutex == nullptr) {
        return companion::SyncStatus::kNotInitialized;
    }
    companion::SyncStatus status = companion::SyncStatus::kNotInitialized;
    {
        SemaphoreGuard guard(impl_->resource_mutex);
        status = impl_->sync_engine.PutDurableState(key, revision, value, size);
    }
    if (status == companion::SyncStatus::kOk) impl_->ble.WakeSessionWaiter();
    return status;
}

companion::SyncStatus ConnectivityService::ReadDurableState(
    uint16_t key, uint32_t* revision, uint8_t* value, std::size_t* size) const {
    if (impl_ == nullptr) {
        return companion::SyncStatus::kNotInitialized;
    }
    if (revision == nullptr || size == nullptr || value == nullptr) return companion::SyncStatus::kInvalidArgument;
    const auto read_locked = [&]() {
        companion::DurableStateView state{};
        auto status = impl_->sync_engine.ReadIncomingState(key, &state);
        if (status == companion::SyncStatus::kOk) {
            if (*size < state.value_size) status = companion::SyncStatus::kValueTooLarge;
            else {
                *revision = state.revision;
                std::memcpy(value, state.value, state.value_size);
            }
            *size = state.value_size;
        }
        return status;
    };
    if (impl_->initialized.load() && impl_->resource_mutex != nullptr) {
        SemaphoreGuard guard(impl_->resource_mutex);
        return read_locked();
    }
    // Allow reading persisted durable state (To-Do/Weather) after Stop() or on
    // scheduled calendar wakes without starting the BLE stack.
    if (!impl_->sync_engine.IsInitialized()) {
        if (impl_->storage_service == nullptr ||
            !impl_->storage_service->IsInitialized()) {
            return companion::SyncStatus::kNotInitialized;
        }
        const auto loaded = impl_->sync_engine.Initialize(*impl_);
        if (loaded != companion::SyncStatus::kOk) {
            return loaded;
        }
    }
    return read_locked();
}

}  // namespace note4::connectivity
