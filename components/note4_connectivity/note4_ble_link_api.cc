#include "note4_ble_link_impl.h"

namespace note4::connectivity {

void BleLink::Stop() {
    if (impl_ == nullptr || !impl_->initialized) return;
    if (ble_gap_adv_active()) ble_gap_adv_stop();
    if (impl_->connection_handle != kNoConnection) {
        ble_gap_terminate(impl_->connection_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    nimble_port_stop();
    nimble_port_deinit();
    {
        SemaphoreGuard guard(impl_->lock);
        impl_->initialized = false;
        impl_->synchronized = false;
        impl_->pairing_requested = false;
        impl_->pairing_authorized = false;
        impl_->connection_handle = kNoConnection;
        impl_->state = BleState::kStopped;
        impl_->active_boot_nonce = 0;
        impl_->own_mac_valid = false;
        impl_->own_mac_be.fill(0);
        impl_->last_adv_fast_interval = false;
        impl_->beacon_dirty.store(false, std::memory_order_release);
        impl_->pending_advertise.store(Impl::AdvertiseIntent::kNone,
                                       std::memory_order_release);
    }
    Impl::instance = nullptr;
}

companion::LinkStatus BleLink::Status() const {
    const BleState state = State();
    if (state == BleState::kStopped) return companion::LinkStatus::kStopped;
    if (state == BleState::kTransportReady) {
        return companion::LinkStatus::kReady;
    }
    if (state == BleState::kFault) return companion::LinkStatus::kFailed;
    return companion::LinkStatus::kStarting;
}

BleState BleLink::State() const {
    if (impl_ == nullptr || impl_->lock == nullptr) return BleState::kStopped;
    SemaphoreGuard guard(impl_->lock);
    return impl_->state;
}

BleSnapshot BleLink::Snapshot() const {
    BleSnapshot snapshot{};
    ReadSnapshot(&snapshot, true);
    return snapshot;
}

bool BleLink::TrySnapshot(BleSnapshot* snapshot) const { return ReadSnapshot(snapshot, false); }

bool BleLink::ReadSnapshot(BleSnapshot* output, bool wait) const {
    if (!output) return false;
    *output = {};
    if (!impl_ || !impl_->lock) return true;
    SemaphoreGuard guard(impl_->lock, wait ? portMAX_DELAY : 0);
    if (!guard.locked()) return false;
    auto& snapshot = *output;
    snapshot.state = impl_->state;
    snapshot.session_id = impl_->session_id;
    snapshot.local_pairing_active = impl_->pairing_requested ||
                                    impl_->pairing_authorized ||
                                    impl_->state == BleState::kPairing;
    snapshot.encrypted = impl_->encrypted;
    snapshot.authenticated = impl_->authenticated;
    snapshot.bonded = impl_->bonded;
    snapshot.notifications_enabled = impl_->subscribed;
    snapshot.data_active = impl_->state == BleState::kTransportReady &&
        (impl_->transmit_active || impl_->received_count != 0);
    snapshot.mtu = impl_->negotiated_mtu;
    return true;
}

bool BleLink::TakePairingPasskey(uint32_t* passkey) {
    if (impl_ == nullptr || passkey == nullptr || impl_->lock == nullptr) {
        return false;
    }
    SemaphoreGuard guard(impl_->lock);
    const bool available = impl_->passkey_pending;
    if (available) {
        *passkey = impl_->passkey;
        impl_->passkey = 0;
        impl_->passkey_pending = false;
    }
    return available;
}

bool BleLink::WaitForSessionEvent(uint32_t timeout_ms) {
    if (impl_ == nullptr || impl_->session_event == nullptr) return false;
    const TickType_t timeout = timeout_ms == UINT32_MAX
        ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(impl_->session_event, timeout) == pdTRUE;
}

void BleLink::WakeSessionWaiter() {
    if (impl_ != nullptr && impl_->session_event != nullptr) {
        xSemaphoreGive(impl_->session_event);
    }
}

bool BleLink::TakeReceivedFrame(ReceivedFrame* frame) {
    if (impl_ == nullptr || frame == nullptr || impl_->lock == nullptr) {
        return false;
    }
    SemaphoreGuard guard(impl_->lock);
    if (impl_->received_count == 0 || impl_->received_borrowed) {
        return false;
    }
    const Impl::QueuedFrame& source = impl_->received[impl_->received_read];
    frame->data = source.data.data();
    frame->size = source.size;
    frame->session_id = source.session_id;
    frame->received_at_ms = source.received_at_ms;
    impl_->received_borrowed = true;
    return true;
}

void BleLink::ReleaseReceivedFrame() {
    if (impl_ == nullptr || impl_->lock == nullptr) return;
    SemaphoreGuard guard(impl_->lock);
    if (impl_->received_borrowed && impl_->received_count != 0) {
        impl_->received[impl_->received_read] = {};
        impl_->received_read =
            (impl_->received_read + 1) % kReceivedQueueCapacity;
        --impl_->received_count;
        impl_->received_borrowed = false;
    }
    if (impl_->discard_received_after_release && !impl_->received_borrowed) {
        impl_->ClearReceivedQueue();
    }
}

companion::LinkResult BleLink::ClearBonds() {
    if (impl_ == nullptr || !impl_->initialized) {
        return companion::LinkResult::kUnavailable;
    }
    if (impl_->connection_handle != kNoConnection) {
        return companion::LinkResult::kBusy;
    }
    const int result = ble_store_clear();
    NOTE4_LOGI(kTag, "bonds_cleared", "result=%d", result);
    return result == 0 ? companion::LinkResult::kOk
                       : companion::LinkResult::kTransportError;
}

void BleLink::ProcessAdvertiseRequest() {
    if (impl_ == nullptr || !impl_->initialized) return;
    impl_->ProcessAdvertiseRequest();
}

void BleLink::DisconnectSession(uint32_t expected_session_id) {
    if (impl_ == nullptr || impl_->lock == nullptr) return;
    SemaphoreGuard guard(impl_->lock);
    if (impl_->session_id == expected_session_id && impl_->connection_handle != kNoConnection) {
        ble_gap_terminate(impl_->connection_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

bool BleLink::WithCurrentTransportSession(
    uint32_t expected_session_id, const std::function<void()>& action) {
    if (impl_ == nullptr || impl_->lock == nullptr || !action) return false;
    SemaphoreGuard guard(impl_->lock);
    const bool current = impl_->state == BleState::kTransportReady &&
                         impl_->session_id == expected_session_id;
    if (current) action();
    return current;
}

void BleLink::SetHubAuthEnabled(bool enabled) {
    if (impl_ == nullptr) return;
    impl_->hub_auth_enabled.store(enabled, std::memory_order_release);
}

void BleLink::SetBeaconPayload(const companion::N4HabBeacon& beacon,
                               bool rotate_nonce) {
    if (impl_ == nullptr) return;
    bool wake = false;
    if (impl_->lock != nullptr) {
        SemaphoreGuard guard(impl_->lock);
        const bool changed =
            impl_->beacon_template.version != beacon.version ||
            impl_->beacon_template.status_flags != beacon.status_flags ||
            impl_->beacon_template.battery_pct != beacon.battery_pct ||
            impl_->beacon_template.todo_rev_lo != beacon.todo_rev_lo ||
            impl_->beacon_template.weather_rev_lo != beacon.weather_rev_lo ||
            impl_->beacon_template.reserved != beacon.reserved ||
            impl_->beacon_template.battery_mv != beacon.battery_mv ||
            impl_->beacon_template.panel_temp_deci_c != beacon.panel_temp_deci_c ||
            impl_->beacon_template.epd_refresh_cnt_lo != beacon.epd_refresh_cnt_lo ||
            impl_->beacon_template.wake_cnt_lo != beacon.wake_cnt_lo ||
            impl_->beacon_template.ui_state_flags != beacon.ui_state_flags ||
            impl_->beacon_template.pill_rev_lo != beacon.pill_rev_lo;
        impl_->beacon_template = beacon;
        impl_->beacon_template.boot_nonce = 0;
        if (rotate_nonce) {
            impl_->active_boot_nonce = 0;
        }
        if (changed || rotate_nonce) {
            impl_->beacon_dirty.store(true, std::memory_order_release);
            wake = true;
        }
    } else {
        impl_->beacon_template = beacon;
        impl_->beacon_template.boot_nonce = 0;
        if (rotate_nonce) {
            impl_->active_boot_nonce = 0;
        }
    }
    if (wake) WakeSessionWaiter();
}

uint32_t BleLink::ActiveBootNonce() const {
    if (impl_ == nullptr || impl_->lock == nullptr) return 0;
    SemaphoreGuard guard(impl_->lock);
    return impl_->active_boot_nonce;
}

bool BleLink::CopyOwnMacBe(std::array<uint8_t, 6>* mac_be) const {
    if (impl_ == nullptr || mac_be == nullptr || impl_->lock == nullptr) {
        return false;
    }
    SemaphoreGuard guard(impl_->lock);
    if (!impl_->own_mac_valid) return false;
    *mac_be = impl_->own_mac_be;
    return true;
}

bool BleLink::ConsumeBootNonceInTransportSession(
    uint32_t expected_session_id, uint32_t expected_nonce,
    const std::function<void()>& action) {
    if (impl_ == nullptr || impl_->lock == nullptr || expected_nonce == 0) {
        return false;
    }
    SemaphoreGuard guard(impl_->lock);
    const bool match = impl_->state == BleState::kTransportReady &&
                       impl_->session_id == expected_session_id &&
                       impl_->active_boot_nonce == expected_nonce;
    if (match) {
        impl_->active_boot_nonce = 0;
        if (action) action();
    }
    return match;
}

void BleLink::InvalidateBootNonceForSession(uint32_t expected_session_id) {
    if (impl_ == nullptr || impl_->lock == nullptr) return;
    SemaphoreGuard guard(impl_->lock);
    if (impl_->session_id == expected_session_id) {
        impl_->active_boot_nonce = 0;
    }
}

}  // namespace note4::connectivity
