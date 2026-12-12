#include "note4_ble_link_impl.h"

namespace note4::connectivity {


BleLink::Impl* BleLink::Impl::instance = nullptr;

namespace {

ble_gatt_chr_def kCharacteristics[] = {
    {
        .uuid = &kPhoneToNoteUuid.u,
        .access_cb = BleLink::Impl::Access,
        .arg = nullptr,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_AUTHEN,
        .min_key_size = 16,
        .val_handle = nullptr,
        .cpfd = nullptr,
    },
    {
        .uuid = &kNoteToPhoneUuid.u,
        .access_cb = NotifyOnlyAccess,
        .arg = nullptr,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .min_key_size = 16,
        .val_handle = nullptr,
        .cpfd = nullptr,
    },
    {},
};

ble_gatt_svc_def kServices[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &kServiceUuid.u,
        .includes = nullptr,
        .characteristics = kCharacteristics,
    },
    {},
};

}  // namespace

BleLink::BleLink() : impl_(new (std::nothrow) Impl()) {}

BleLink::~BleLink() {
    Stop();
    if (impl_ != nullptr && impl_->session_event != nullptr) {
        vSemaphoreDelete(impl_->session_event);
        impl_->session_event = nullptr;
    }
    if (impl_ != nullptr && impl_->lock != nullptr) {
        vSemaphoreDelete(impl_->lock);
        impl_->lock = nullptr;
    }
    if (impl_ != nullptr && impl_->advertise_mutex != nullptr) {
        vSemaphoreDelete(impl_->advertise_mutex);
        impl_->advertise_mutex = nullptr;
    }
    delete impl_;
}

companion::LinkResult BleLink::Initialize() {
    if (impl_ == nullptr) return companion::LinkResult::kUnavailable;
    if (impl_->initialized) return companion::LinkResult::kOk;
    if (Impl::instance != nullptr) return companion::LinkResult::kBusy;
    impl_->lock = xSemaphoreCreateMutex();
    if (impl_->lock == nullptr) return companion::LinkResult::kUnavailable;
    impl_->session_event = xSemaphoreCreateBinary();
    if (impl_->session_event == nullptr) {
        vSemaphoreDelete(impl_->lock);
        impl_->lock = nullptr;
        return companion::LinkResult::kUnavailable;
    }
    impl_->advertise_mutex = xSemaphoreCreateMutex();
    if (impl_->advertise_mutex == nullptr) {
        vSemaphoreDelete(impl_->lock);
        impl_->lock = nullptr;
        vSemaphoreDelete(impl_->session_event);
        impl_->session_event = nullptr;
        return companion::LinkResult::kUnavailable;
    }
    const auto release_primitives = [this]() {
        vSemaphoreDelete(impl_->lock);
        impl_->lock = nullptr;
        vSemaphoreDelete(impl_->session_event);
        impl_->session_event = nullptr;
        vSemaphoreDelete(impl_->advertise_mutex);
        impl_->advertise_mutex = nullptr;
    };
    Impl::instance = impl_;
    const esp_err_t result = nimble_port_init();
    if (result != ESP_OK) {
        NOTE4_LOGE(kTag, "ble_init_failed", "step=port error=%s",
                   note4::log::Token(esp_err_to_name(result)).c_str());
        Impl::instance = nullptr;
        release_primitives();
        return companion::LinkResult::kTransportError;
    }
    NOTE4_LOGD(kTag, "ble_init", "step=port");
    ble_hs_cfg.reset_cb = Impl::OnReset;
    ble_hs_cfg.sync_cb = Impl::OnSync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    // LE Secure Connections is enabled and preferred; legacy authenticated
    // pairing remains available as a fallback because
    // CONFIG_BT_NIMBLE_SM_SC_ONLY is not enabled. This is not an SC-only gate.
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC |
                                 BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC |
                                   BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    const int name_result = ble_svc_gap_device_name_set(kDeviceName);
    if (name_result != 0) {
        NOTE4_LOGE(kTag, "ble_init_failed", "step=name error=%d", name_result);
        nimble_port_deinit();
        Impl::instance = nullptr;
        release_primitives();
        return companion::LinkResult::kTransportError;
    }
    if (!impl_->telemetry_only) {
    kCharacteristics[1].val_handle = &impl_->notify_value_handle;
    const int count_result = ble_gatts_count_cfg(kServices);
    if (count_result != 0) {
        NOTE4_LOGE(kTag, "ble_init_failed", "step=gatts_count error=%d", count_result);
        nimble_port_deinit();
        Impl::instance = nullptr;
        release_primitives();
        return companion::LinkResult::kTransportError;
    }
    const int add_result = ble_gatts_add_svcs(kServices);
    if (add_result != 0) {
        NOTE4_LOGE(kTag, "ble_init_failed", "step=gatts_add error=%d", add_result);
        nimble_port_deinit();
        Impl::instance = nullptr;
        release_primitives();
        return companion::LinkResult::kTransportError;
    }
    NOTE4_LOGD(kTag, "ble_init", "step=gatts");
    ble_store_config_init();
    }
    impl_->initialized = true;
    impl_->state = BleState::kIdle;
    nimble_port_freertos_init(Impl::HostTask);
    NOTE4_LOGD(kTag, "ble_init", "step=host");
    return companion::LinkResult::kOk;
}

companion::LinkResult BleLink::InitializeTelemetry(uint8_t percent, uint16_t millivolts, bool charging) {
    if (!impl_ || impl_->initialized) return companion::LinkResult::kBusy;
    impl_->telemetry_only = true;
    impl_->telemetry = BTHomePower(++kTelemetryPacket, percent, millivolts, charging);
    return Initialize();
}

companion::LinkResult BleLink::Start() {
    return Start(static_cast<uint32_t>(kDefaultPairingWindowMs));
}

companion::LinkResult BleLink::Start(uint32_t pairing_window_ms) {
    if (impl_ && impl_->telemetry_only) return companion::LinkResult::kUnavailable;
    if (impl_ == nullptr || !impl_->initialized) {
        return companion::LinkResult::kUnavailable;
    }
    if (pairing_window_ms == 0 || pairing_window_ms > 0x7fffffffU) {
        return companion::LinkResult::kInvalidArgument;
    }
    xSemaphoreTake(impl_->lock, portMAX_DELAY);
    if (impl_->connection_handle != kNoConnection ||
        impl_->pairing_requested || impl_->state == BleState::kPairing) {
        xSemaphoreGive(impl_->lock);
        return companion::LinkResult::kBusy;
    }
    impl_->pairing_requested = true;
    const bool synchronized = impl_->synchronized;
    xSemaphoreGive(impl_->lock);
    NOTE4_LOGI(kTag, "pairing_window_opened", "duration_ms=%lu",
               static_cast<unsigned long>(pairing_window_ms));
    if (!synchronized) return companion::LinkResult::kOk;
    if (ble_gap_adv_active()) {
        if (ble_gap_adv_stop() != 0) {
            xSemaphoreTake(impl_->lock, portMAX_DELAY);
            impl_->pairing_requested = false;
            xSemaphoreGive(impl_->lock);
            return companion::LinkResult::kTransportError;
        }
    }
    if (impl_->Advertise(true, static_cast<int32_t>(pairing_window_ms)) != 0) {
        xSemaphoreTake(impl_->lock, portMAX_DELAY);
        impl_->pairing_requested = false;
        xSemaphoreGive(impl_->lock);
        return companion::LinkResult::kTransportError;
    }
    return companion::LinkResult::kOk;
}

companion::LinkResult BleLink::Send(const uint8_t* frame,
                                    std::size_t frame_size) {
    return SendForSession(0, frame, frame_size);
}

companion::LinkResult BleLink::SendForSession(uint32_t expected_session_id,
                                              const uint8_t* frame,
                                              std::size_t frame_size) {
    if (impl_ == nullptr || frame == nullptr || frame_size == 0) {
        return companion::LinkResult::kInvalidArgument;
    }
    if (frame_size > companion::kMaximumFrameSize) {
        return companion::LinkResult::kPayloadTooLarge;
    }
    companion::FrameView validated{};
    if (companion::DecodeFrame(frame, frame_size, companion::kProtocolMajor,
                               companion::kProtocolMinor, &validated) !=
        companion::ProtocolStatus::kOk) {
        return companion::LinkResult::kInvalidArgument;
    }
    xSemaphoreTake(impl_->lock, portMAX_DELAY);
    if (expected_session_id != 0 &&
        impl_->session_id != expected_session_id) {
        xSemaphoreGive(impl_->lock);
        return companion::LinkResult::kUnavailable;
    }
    if (impl_->state != BleState::kTransportReady || !impl_->subscribed) {
        xSemaphoreGive(impl_->lock);
        return companion::LinkResult::kUnavailable;
    }
    if (impl_->transmit_active) {
        xSemaphoreGive(impl_->lock);
        return companion::LinkResult::kBusy;
    }
    std::memcpy(impl_->transmit_frame.data(), frame, frame_size);
    impl_->transmit_size = frame_size;
    impl_->transmit_fragment = 0;
    ++impl_->transmit_frame_id;
    if (impl_->transmit_frame_id == 0) impl_->transmit_frame_id = 1;
    impl_->transmit_active = true;
    xSemaphoreGive(impl_->lock);
    return impl_->PumpTransmit() ? companion::LinkResult::kOk
                                 : companion::LinkResult::kTransportError;
}


}  // namespace note4::connectivity
