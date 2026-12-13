#include "note4_connectivity_service_impl.h"

namespace note4::connectivity {


ConnectivityResult ConnectivityService::Create(ConnectivityService** output) {
    if (output == nullptr) return ConnectivityResult::kInvalidState;
    *output = nullptr;
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) return ConnectivityResult::kUnavailable;
    auto* service = new (std::nothrow) ConnectivityService(impl);
    if (service == nullptr) {
        delete impl;
        return ConnectivityResult::kUnavailable;
    }
    *output = service;
    return ConnectivityResult::kOk;
}

ConnectivityService::~ConnectivityService() {
    Stop();
    if (impl_ != nullptr) {
        impl_->ReleasePrimitives();
    }
    delete impl_;
}

ConnectivityResult ConnectivityService::Stop() {
    if (impl_ == nullptr) return ConnectivityResult::kOk;
    // Serialize with a bond-removal caller before stopping its session owner.
    {
        SemaphoreGuard bonds_guard(impl_->clear_bonds_mutex);
        SemaphoreGuard resource_guard(impl_->resource_mutex);
        impl_->initialized.store(false);
        impl_->stop_session_task.store(true);
        impl_->clock_mailbox.Clear();
        impl_->clock_sample_session_id = 0;
        companion::SecureZero(impl_->hub_psk.data(), impl_->hub_psk.size());
        impl_->hub_psk_valid.store(false, std::memory_order_release);
    }
    if (impl_->nfc_service != nullptr) impl_->nfc_service->SetEventCallback(nullptr);
    impl_->ble.SetHubAuthEnabled(false);
    impl_->ble.WakeSessionWaiter();
    if (impl_->session_task_done != nullptr) {
        xSemaphoreTake(impl_->session_task_done, portMAX_DELAY);
        vSemaphoreDelete(impl_->session_task_done);
        impl_->session_task_done = nullptr;
    }
    impl_->ble.Stop();
    impl_->stop_session_task.store(false);
    impl_->initialization_started = false;
    return (impl_->wifi_backend != nullptr &&
        impl_->wifi_backend->State() == WifiBackendState::kStopFailed) ||
        (impl_->BookBusy())
            ? ConnectivityResult::kTransportError : ConnectivityResult::kOk;
}

void ConnectivityService::SetNfcService(nfc::NfcService* nfc_service) {
    if (impl_ == nullptr || impl_->initialization_started) return;
    impl_->nfc_service = nfc_service;
}

void ConnectivityService::SetStorageService(
    storage::StorageService* storage_service) {
    if (impl_ == nullptr || impl_->initialization_started) return;
    impl_->storage_service = storage_service;
}

ConnectivityResult ConnectivityService::Initialize() {
    if (impl_ == nullptr) return ConnectivityResult::kInvalidState;
    if (impl_->initialized.load()) return ConnectivityResult::kOk;
    if (impl_->initialization_started) return ConnectivityResult::kInvalidState;
    impl_->initialization_started = true;

#if CONFIG_NOTE4_ENABLE_WIFI
    impl_->wifi_credentials.reset(new (std::nothrow)
        StoredWifiCredentials(impl_->storage_service));
    if (impl_->wifi_credentials == nullptr) return ConnectivityResult::kUnavailable;
#endif
#if CONFIG_NOTE4_ENABLE_WIFI_HTTP
    impl_->wifi_backend.reset(new (std::nothrow)
        WifiBackend(impl_->wifi_credentials.get(), &impl_->wifi_driver));
#else
    impl_->wifi_backend.reset(new (std::nothrow) WifiBackend(nullptr, nullptr));
#endif
    if (impl_->wifi_backend == nullptr) return ConnectivityResult::kUnavailable;
    impl_->resource_client.reset(new (std::nothrow)
        ResourceClient(*impl_->wifi_backend, *impl_));
    if (impl_->resource_client == nullptr) return ConnectivityResult::kUnavailable;
    impl_->resource_conditions.battery_percent = 0;
#if CONFIG_NOTE4_ENABLE_WIFI
    impl_->wifi_credentials_available = impl_->wifi_credentials->Available();
#endif
#if CONFIG_NOTE4_ENABLE_WIFI_HTTP
    impl_->resource_conditions.wifi_credentials_available = impl_->wifi_credentials_available;
#endif
    const esp_err_t policy_result = StoredConnectivitySettings(impl_->storage_service)
        .LoadPolicy(&impl_->resource_conditions.user_policy);
    if (policy_result != ESP_OK) {
        NOTE4_LOGW(kTag, "connectivity_settings_load", "result=%s policy=offline",
                   note4::log::Token(esp_err_to_name(policy_result)).c_str());
    }

    impl_->LoadCompanionIdentity();
    impl_->LoadHubPsk();
    const auto sync_status = impl_->sync_engine.Initialize(*impl_);
    if (sync_status != companion::SyncStatus::kOk) {
        NOTE4_LOGW(kTag, "sync_store_load", "status=%u", static_cast<unsigned>(sync_status));
    }
    impl_->ble.SetHubAuthEnabled(impl_->hub_psk_valid.load(std::memory_order_acquire));
    impl_->RefreshBeaconStateLocked(true);

    const ConnectivityResult result = Map(impl_->ble.Initialize());
    if (result != ConnectivityResult::kOk) {
        impl_->initialization_started = false;
        return result;
    }

    if (impl_->nfc_service != nullptr) {
        impl_->bootstrap.reset(new (std::nothrow)
            companion::PairingBootstrap(impl_->bootstrap_clock,
                                        impl_->bootstrap_random));
        if (impl_->bootstrap != nullptr) {
            impl_->nfc_service->SetEventCallback(
                [impl = impl_]() { impl->ble.WakeSessionWaiter(); });
            impl_->MaybeRefreshNfcEnrollment();
        } else {
            NOTE4_LOGW(kTag, "bootstrap_allocation_failed", "");
        }
    }

    auto rollback_startup = [this]() {
        impl_->ble.Stop();
        if (impl_->nfc_service != nullptr) {
            impl_->nfc_service->SetEventCallback(nullptr);
        }
        impl_->initialization_started = false;
        return ConnectivityResult::kUnavailable;
    };

    if (impl_->clear_bonds_mutex == nullptr) impl_->clear_bonds_mutex = xSemaphoreCreateMutex();
    if (impl_->clear_bonds_done == nullptr) impl_->clear_bonds_done = xSemaphoreCreateBinary();
    if (impl_->resource_mutex == nullptr) impl_->resource_mutex = xSemaphoreCreateMutex();
    if (impl_->session_task_done == nullptr) impl_->session_task_done = xSemaphoreCreateBinary();
    if (impl_->clear_bonds_mutex == nullptr ||
        impl_->clear_bonds_done == nullptr ||
        impl_->resource_mutex == nullptr ||
        impl_->session_task_done == nullptr) {
        return rollback_startup();
    }
    impl_->stop_session_task.store(false);
    if (xTaskCreate(&Impl::SessionTask, "note4_session", 8192, impl_, 4,
                    nullptr) != pdPASS) {
        return rollback_startup();
    }

    impl_->initialized.store(true);
    return ConnectivityResult::kOk;
}

ConnectivityResult ConnectivityService::StartLocalPairing() {
    if (impl_ == nullptr || !impl_->initialized.load()) {
        return ConnectivityResult::kInvalidState;
    }
    return Map(impl_->ble.Start());
}

ConnectivityResult ConnectivityService::ClearPeerBonds() {
    if (impl_ == nullptr || !impl_->initialized.load()) {
        return ConnectivityResult::kInvalidState;
    }
    if (impl_->clear_bonds_mutex == nullptr ||
        impl_->clear_bonds_done == nullptr) {
        return ConnectivityResult::kUnavailable;
    }
    SemaphoreGuard guard(impl_->clear_bonds_mutex);
    if (!impl_->initialized.load()) {
        return ConnectivityResult::kInvalidState;
    }
    impl_->clear_bonds_requested.store(true, std::memory_order_release);
    impl_->ble.WakeSessionWaiter();
    xSemaphoreTake(impl_->clear_bonds_done, portMAX_DELAY);
    return impl_->clear_bonds_result.load(std::memory_order_acquire);
}

ConnectivityState ConnectivityService::State() const {
    return Snapshot().state;
}


}  // namespace note4::connectivity
