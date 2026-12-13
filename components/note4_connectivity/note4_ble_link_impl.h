#pragma once

#include "note4_ble_link.h"
#include "note4_bthome.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>

#include "esp_random.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/ble.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "note4_companion_protocol.h"
#include "note4_hub_auth.h"
#include "note4_power_telemetry.h"

#include "note4_log_event.h"

extern "C" void ble_store_config_init(void);

namespace note4::connectivity {
namespace ble_detail {

constexpr char kTag[] = "ble";
constexpr char kDeviceName[] = "Note4";
constexpr char kShortDeviceName[] = "N4";
inline RTC_DATA_ATTR uint8_t kTelemetryPacket = 0;
constexpr int32_t kDefaultPairingWindowMs = 120000;
constexpr int32_t kReconnectAdvertisingForever = BLE_HS_FOREVER;
constexpr uint16_t kNoConnection = BLE_HS_CONN_HANDLE_NONE;
constexpr std::size_t kReceivedQueueCapacity = 4;
constexpr int kMaximumBondedPeers = 8;
constexpr std::size_t kMinimumPacketCapacity =
    companion::kFragmentHeaderSize + 1;

const ble_uuid128_t kServiceUuid = BLE_UUID128_INIT(
    0x9d, 0x29, 0x8f, 0x67, 0x4a, 0xe2, 0x47, 0xbb,
    0x95, 0x08, 0xa9, 0x15, 0x3f, 0x5e, 0xc1, 0x10);
const ble_uuid128_t kPhoneToNoteUuid = BLE_UUID128_INIT(
    0x9d, 0x29, 0x8f, 0x67, 0x4a, 0xe2, 0x47, 0xbb,
    0x95, 0x08, 0xa9, 0x15, 0x3f, 0x5e, 0xc1, 0x11);
const ble_uuid128_t kNoteToPhoneUuid = BLE_UUID128_INIT(
    0x9d, 0x29, 0x8f, 0x67, 0x4a, 0xe2, 0x47, 0xbb,
    0x95, 0x08, 0xa9, 0x15, 0x3f, 0x5e, 0xc1, 0x12);

class SemaphoreGuard {
public:
    explicit SemaphoreGuard(SemaphoreHandle_t semaphore,
                            TickType_t timeout = portMAX_DELAY)
        : semaphore_(semaphore) {
        locked_ = semaphore_ != nullptr &&
                  xSemaphoreTake(semaphore_, timeout) == pdTRUE;
    }
    ~SemaphoreGuard() {
        if (locked_) {
            xSemaphoreGive(semaphore_);
        }
    }

    SemaphoreGuard(const SemaphoreGuard&) = delete;
    SemaphoreGuard& operator=(const SemaphoreGuard&) = delete;

    bool locked() const { return locked_; }

private:
    SemaphoreHandle_t semaphore_ = nullptr;
    bool locked_ = false;
};

inline int NotifyOnlyAccess(uint16_t, uint16_t, ble_gatt_access_ctxt* context,
                     void*) {
    if (context == nullptr) return BLE_ATT_ERR_UNLIKELY;
    switch (context->op) {
        case BLE_GATT_ACCESS_OP_READ_CHR:
            return BLE_ATT_ERR_READ_NOT_PERMITTED;
        case BLE_GATT_ACCESS_OP_WRITE_CHR:
            return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
        default:
            return BLE_ATT_ERR_UNLIKELY;
    }
}

inline bool IsBondedPeer(uint16_t connection_handle) {
    ble_gap_conn_desc descriptor{};
    if (ble_gap_conn_find(connection_handle, &descriptor) != 0) return false;
    std::array<ble_addr_t, kMaximumBondedPeers> peers{};
    int peer_count = 0;
    if (ble_store_util_bonded_peers(peers.data(), &peer_count,
                                    peers.size()) != 0) {
        return false;
    }
    for (int index = 0; index < peer_count; ++index) {
        if (peers[index].type == descriptor.peer_id_addr.type &&
            std::memcmp(peers[index].val, descriptor.peer_id_addr.val,
                        sizeof(peers[index].val)) == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace ble_detail
using namespace ble_detail;

struct BleLink::Impl {
    struct QueuedFrame {
        std::array<uint8_t, companion::kMaximumFrameSize> data{};
        std::size_t size = 0;
        uint32_t session_id = 0;
        uint64_t received_at_ms = 0;
        bool occupied = false;
    };

    enum class AdvertiseIntent : uint8_t {
        kNone = 0,
        kReconnect,
        kPairing,
    };

    static Impl* instance;
    SemaphoreHandle_t lock = nullptr;
    SemaphoreHandle_t session_event = nullptr;
    SemaphoreHandle_t advertise_mutex = nullptr;
    std::atomic<AdvertiseIntent> pending_advertise{AdvertiseIntent::kNone};
    std::atomic<int32_t> advertise_window_ms{kDefaultPairingWindowMs};
    std::atomic<bool> hub_auth_enabled{false};
    std::atomic<bool> beacon_dirty{false};
    BleState state = BleState::kStopped;
    bool initialized = false;
    bool telemetry_only = false;
    std::array<uint8_t, 12> telemetry{};
    companion::N4HabBeacon beacon_template{};
    uint32_t active_boot_nonce = 0;
    bool last_adv_fast_interval = false;
    std::array<uint8_t, 6> own_mac_be{};
    bool own_mac_valid = false;
    bool synchronized = false;
    bool pairing_requested = false;
    bool pairing_authorized = false;
    bool subscribed = false;
    bool transmit_active = false;
    bool received_borrowed = false;
    uint8_t own_address_type = BLE_OWN_ADDR_PUBLIC;
    uint16_t connection_handle = kNoConnection;
    uint16_t notify_value_handle = 0;
    uint32_t session_id = 0;
    uint16_t transmit_frame_id = 1;
    std::size_t transmit_fragment = 0;
    std::size_t transmit_packet_capacity = 20;
    uint16_t negotiated_mtu = 23;
    int64_t conn_started_us = 0;
    uint32_t passkey = 0;
    bool passkey_pending = false;
    bool encrypted = false;
    bool authenticated = false;
    bool bonded = false;
    companion::FragmentReassembler reassembler;
    std::array<uint8_t, companion::kMaximumFrameSize> transmit_frame{};
    std::size_t transmit_size = 0;
    std::array<QueuedFrame, kReceivedQueueCapacity> received{};
    std::size_t received_read = 0;
    std::size_t received_write = 0;
    std::size_t received_count = 0;
    bool discard_received_after_release = false;

    void ReleasePrimitives() {
        auto destroy = [](SemaphoreHandle_t& handle) {
            if (handle != nullptr) {
                vSemaphoreDelete(handle);
                handle = nullptr;
            }
        };
        destroy(session_event);
        destroy(lock);
        destroy(advertise_mutex);
    }

    void ClearReceivedQueue() {
        if (received_borrowed) {
            discard_received_after_release = true;
            return;
        }
        for (auto& frame : received) frame = {};
        received_read = 0;
        received_write = 0;
        received_count = 0;
        discard_received_after_release = false;
    }

    // Host GAP callbacks publish a coalesced advertising intent instead of
    // restarting advertising synchronously from inside the current host event.
    // The session task owns ProcessAdvertiseRequest(); xSemaphoreGive() is a
    // non-blocking wake, so host callbacks never wait on a full event queue.
    void RequestAdvertise(bool pairing, int32_t pairing_window_ms) {
        if (telemetry_only && state != BleState::kIdle) return;
        const AdvertiseIntent intent = pairing
            ? AdvertiseIntent::kPairing
            : AdvertiseIntent::kReconnect;
        if (intent == AdvertiseIntent::kPairing) {
            advertise_window_ms.store(pairing_window_ms,
                                      std::memory_order_release);
            pending_advertise.store(intent, std::memory_order_release);
        } else {
            AdvertiseIntent expected = AdvertiseIntent::kNone;
            pending_advertise.compare_exchange_strong(
                expected, intent, std::memory_order_release,
                std::memory_order_relaxed);
        }
        xSemaphoreGive(session_event);
    }

    static uint32_t GenerateNonZeroNonce() {
        uint32_t nonce = 0;
        do {
            nonce = esp_random();
        } while (nonce == 0);
        return nonce;
    }

    bool WantFastReconnectIntervalLocked() const {
        return (beacon_template.status_flags &
                (companion::kBeaconFlagClockInvalid |
                 companion::kBeaconFlagLowBattRecovery |
                 companion::kBeaconFlagButtonSync)) != 0;
    }

    std::array<uint8_t, companion::kN4HabBeaconV2ServiceDataSize> BuildBeaconServiceDataV2(
        bool ensure_nonce) {
        companion::N4HabBeacon snapshot{};
        {
            SemaphoreGuard guard(lock);
            if (ensure_nonce && active_boot_nonce == 0) {
                active_boot_nonce = GenerateNonZeroNonce();
            }
            snapshot = beacon_template;
            snapshot.version = companion::kN4HabBeaconVersionV2;
            snapshot.boot_nonce = active_boot_nonce;
        }
        std::array<uint8_t, companion::kN4HabBeaconV2ServiceDataSize> encoded{};
        companion::EncodeN4HabBeaconV2ServiceData(snapshot, encoded.data());
        return encoded;
    }

    int SetPrimaryBeaconFields() {
        // Primary ADV_IND (29 B <= 31 B legacy BLE budget):
        //   Flags (3 B) + Shortened Name "N4" (4 B) + 0xFC4E v2 Service Data (22 B).
        // Passive scanners (Home Assistant habluetooth) receive every fresh
        // nonce and live telemetry field on the very first ADV packet with zero
        // SCAN_REQ overhead.
        const auto svc_data = BuildBeaconServiceDataV2(true);
        ble_hs_adv_fields fields{};
        fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
        fields.name = reinterpret_cast<uint8_t*>(
            const_cast<char*>(kShortDeviceName));
        fields.name_len = sizeof(kShortDeviceName) - 1;
        fields.name_is_complete = 0;
        fields.svc_data_uuid16 = svc_data.data();
        fields.svc_data_uuid16_len = svc_data.size();
        const int result = ble_gap_adv_set_fields(&fields);
        if (result != 0) {
            NOTE4_LOGW(kTag, "advertising_failed", "step=primary_beacon error=%d", result);
        }
        return result;
    }

    int SetCompanionScanResponse() {
        // Scan Response (25 B <= 31 B): Complete 128-bit Companion UUID (18 B) +
        // Complete Name "Note4" (7 B). Active scanners (Android companion) merge
        // ADV_IND + SCAN_RSP transparently.
        ble_hs_adv_fields response{};
        response.uuids128 = const_cast<ble_uuid128_t*>(&kServiceUuid);
        response.num_uuids128 = 1;
        response.uuids128_is_complete = 1;
        response.name = reinterpret_cast<uint8_t*>(
            const_cast<char*>(kDeviceName));
        response.name_len = sizeof(kDeviceName) - 1;
        response.name_is_complete = 1;
        const int result = ble_gap_adv_rsp_set_fields(&response);
        if (result != 0) {
            NOTE4_LOGW(kTag, "advertising_failed", "step=scan_response error=%d", result);
        }
        return result;
    }

    int UpdatePrimaryBeacon() {
        if (advertise_mutex == nullptr) return BLE_HS_EBUSY;
        SemaphoreGuard adv_guard(advertise_mutex);
        if (!synchronized || telemetry_only) return 0;
        return SetPrimaryBeaconFields();
    }

    // Runs outside the NimBLE host task, typically from the session owner.
    // Re-checks state before touching GAP so a stale deferred request cannot
    // restart advertising after a newer connection has already been made.
    void ProcessAdvertiseRequest() {
        AdvertiseIntent intent = AdvertiseIntent::kNone;
        int32_t window_ms = kDefaultPairingWindowMs;
        bool refresh_beacon = false;
        bool fast_interval_changed = false;
        const char* skip_reason = nullptr;
        {
            SemaphoreGuard guard(lock);
            intent = pending_advertise.exchange(AdvertiseIntent::kNone,
                                                std::memory_order_acq_rel);
            window_ms = advertise_window_ms.load(std::memory_order_acquire);
            if (!synchronized) {
                skip_reason = "not_synchronized";
            } else if (state == BleState::kFault) {
                skip_reason = "fault";
            } else if (connection_handle != kNoConnection) {
                skip_reason = "connected";
            } else if (!telemetry_only &&
                       beacon_dirty.exchange(false, std::memory_order_acq_rel)) {
                refresh_beacon = true;
                fast_interval_changed =
                    state == BleState::kAdvertising &&
                    WantFastReconnectIntervalLocked() != last_adv_fast_interval;
            }
        }

        if (skip_reason != nullptr) {
            if (intent != AdvertiseIntent::kNone) {
                NOTE4_LOGI(kTag, "advertising_skipped", "reason=%s",
                           note4::log::Token(skip_reason).c_str());
            }
            return;
        }
        if (intent != AdvertiseIntent::kNone) {
            if (ble_gap_adv_active()) {
                NOTE4_LOGI(kTag, "advertising_skipped", "reason=already_active");
                if (refresh_beacon) UpdatePrimaryBeacon();
                return;
            }
            Advertise(intent == AdvertiseIntent::kPairing, window_ms);
            return;
        }
        if (refresh_beacon && ble_gap_adv_active()) {
            if (fast_interval_changed) {
                if (ble_gap_adv_stop() == 0) {
                    Advertise(false, kDefaultPairingWindowMs);
                }
            } else {
                UpdatePrimaryBeacon();
            }
        }
    }

    static int Access(uint16_t connection, uint16_t attribute,
                      ble_gatt_access_ctxt* context, void*) {
        if (instance == nullptr || context == nullptr ||
            context->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        ble_gap_conn_desc descriptor{};
        if (ble_gap_conn_find(connection, &descriptor) != 0) {
            return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
        }
        const bool link_secured = descriptor.sec_state.encrypted &&
                                  descriptor.sec_state.authenticated &&
                                  descriptor.sec_state.bonded;
        if (!link_secured &&
            !instance->hub_auth_enabled.load(std::memory_order_acquire)) {
            return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
        }
        const uint16_t packet_size = OS_MBUF_PKTLEN(context->om);
        if (packet_size <= companion::kFragmentHeaderSize || packet_size > 512) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        std::array<uint8_t, 512> packet{};
        uint16_t copied = 0;
        if (ble_hs_mbuf_to_flat(context->om, packet.data(), packet.size(),
                                &copied) != 0 || copied != packet_size) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        int result = 0;
        bool frame_queued = false;
        {
            SemaphoreGuard guard(instance->lock, 0);
            if (!guard.locked()) {
                return BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            if (!link_secured &&
                (instance->pairing_authorized ||
                 !instance->hub_auth_enabled.load(std::memory_order_acquire))) {
                return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
            }
            const companion::ProtocolStatus status =
                instance->reassembler.Accept(packet.data(), copied);
            if (status == companion::ProtocolStatus::kFrameComplete) {
                if (instance->received_count == kReceivedQueueCapacity) {
                    instance->reassembler.Reset();
                    result = BLE_ATT_ERR_INSUFFICIENT_RES;
                } else {
                    QueuedFrame& destination =
                        instance->received[instance->received_write];
                    destination.size = instance->reassembler.Size();
                    destination.session_id = instance->session_id;
                    destination.received_at_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
                    std::memcpy(destination.data.data(),
                                instance->reassembler.Data(), destination.size);
                    destination.occupied = true;
                    instance->received_write =
                        (instance->received_write + 1) % kReceivedQueueCapacity;
                    ++instance->received_count;
                    instance->reassembler.Reset();
                    frame_queued = true;
                }
            } else if (status != companion::ProtocolStatus::kFragmentAccepted) {
                instance->reassembler.Reset();
                result = BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            }
        }
        if (frame_queued) xSemaphoreGive(instance->session_event);
        return result;
    }

    static void HostTask(void*) {
        nimble_port_run();
        nimble_port_freertos_deinit();
    }

    static void OnReset(int) {
        if (instance == nullptr) return;
        {
            SemaphoreGuard guard(instance->lock);
            instance->synchronized = false;
            instance->state = BleState::kFault;
        }
        xSemaphoreGive(instance->session_event);
        NOTE4_LOGE(kTag, "host_reset", "state=fault");
    }

    static void OnSync() {
        if (instance == nullptr) return;
        uint8_t address_type = BLE_OWN_ADDR_PUBLIC;
        if (ble_hs_util_ensure_addr(0) != 0 ||
            ble_hs_id_infer_auto(0, &address_type) != 0) {
            OnReset(0);
            return;
        }
        std::array<uint8_t, 6> addr_le{};
        std::array<uint8_t, 6> addr_be{};
        const uint8_t copy_type = (address_type == BLE_OWN_ADDR_PUBLIC)
            ? BLE_ADDR_PUBLIC
            : BLE_ADDR_RANDOM;
        const bool mac_ok =
            ble_hs_id_copy_addr(copy_type, addr_le.data(), nullptr) == 0;
        if (mac_ok) {
            companion::ReverseMacBytes(addr_le.data(), addr_be.data());
        }
        bool start_pairing = false;
        {
            SemaphoreGuard guard(instance->lock);
            instance->own_address_type = address_type;
            instance->own_mac_be = addr_be;
            instance->own_mac_valid = mac_ok;
            instance->synchronized = true;
            if (instance->state != BleState::kFault) instance->state = BleState::kIdle;
            start_pairing = instance->pairing_requested;
        }
        if (mac_ok) {
            NOTE4_LOGI(kTag, "ble_addr_ready", "mac=%02x:%02x:%02x:%02x:%02x:%02x",
                       addr_be[0], addr_be[1], addr_be[2],
                       addr_be[3], addr_be[4], addr_be[5]);
        }
        xSemaphoreGive(instance->session_event);
        instance->RequestAdvertise(start_pairing, kDefaultPairingWindowMs);
    }

    static int GapEvent(ble_gap_event* event, void*) {
        if (instance == nullptr || event == nullptr) return 0;
        switch (event->type) {
            case BLE_GAP_EVENT_CONNECT: {
                if (event->connect.status != 0) {
                    NOTE4_LOGW(kTag, "connection_failed", "error=%d", event->connect.status);
                    bool pairing = false;
                    {
                        SemaphoreGuard guard(instance->lock);
                        pairing = instance->pairing_requested;
                    }
                    instance->RequestAdvertise(pairing, kDefaultPairingWindowMs);
                    return 0;
                }
                uint32_t session = 0;
                bool pairing_authorized = false;
                {
                    SemaphoreGuard guard(instance->lock);
                    ++instance->session_id;
                    if (instance->session_id == 0) ++instance->session_id;
                    session = instance->session_id;
                    instance->connection_handle = event->connect.conn_handle;
                    instance->conn_started_us = esp_timer_get_time();
                    instance->negotiated_mtu = 23;
                    instance->transmit_packet_capacity = 20;
                    instance->state = BleState::kConnectedUnsecured;
                    instance->pairing_authorized = instance->pairing_requested;
                    pairing_authorized = instance->pairing_authorized;
                    instance->pairing_requested = false;
                }
                // Best-effort BLE 5.0 2M PHY + LE Data Length Extension (251 B)
                // to halve airtime energy and prevent link-layer fragmentation.
#ifdef BLE_GAP_LE_PHY_2M_MASK
                ble_gap_set_prefered_le_phy(event->connect.conn_handle,
                                            BLE_GAP_LE_PHY_2M_MASK,
                                            BLE_GAP_LE_PHY_2M_MASK,
                                            BLE_GAP_LE_PHY_CODED_ANY);
#endif
                ble_gap_set_data_len(event->connect.conn_handle, 251, 2120);
                xSemaphoreGive(instance->session_event);
                NOTE4_LOGI(kTag, "connected", "session=%lu", static_cast<unsigned long>(session));
                if (!pairing_authorized &&
                    !IsBondedPeer(event->connect.conn_handle)) {
                    if (instance->hub_auth_enabled.load(std::memory_order_acquire)) {
                        // Allow non-bonded N4-HAB v1 hubs to reach GATT Hello
                        // without SMP pairing popups; strict HMAC-SHA256
                        // verification is enforced in ConnectivityService.
                        NOTE4_LOGI(kTag, "hub_candidate_connected", "session=%lu",
                                   static_cast<unsigned long>(session));
                        return 0;
                    }
                    NOTE4_LOGW(kTag, "connection_rejected", "session=%lu reason=untrusted_peer",
                               static_cast<unsigned long>(session));
                    ble_gap_terminate(event->connect.conn_handle,
                                      BLE_ERR_AUTH_FAIL);
                    return 0;
                }
                NOTE4_LOGI(kTag, "security_started", "session=%lu",
                           static_cast<unsigned long>(session));
                ble_gap_security_initiate(event->connect.conn_handle);
                return 0;
            }

            case BLE_GAP_EVENT_DISCONNECT: {
                uint32_t disconnected_session = 0;
                int64_t conn_duration_us = 0;
                {
                    SemaphoreGuard guard(instance->lock);
                    disconnected_session = instance->session_id;
                    if (instance->conn_started_us > 0) {
                        conn_duration_us = esp_timer_get_time() - instance->conn_started_us;
                    }
                    instance->conn_started_us = 0;
                    instance->negotiated_mtu = 23;
                    instance->transmit_packet_capacity = 20;
                    instance->connection_handle = kNoConnection;
                    instance->subscribed = false;
                    instance->transmit_active = false;
                    instance->transmit_size = 0;
                    instance->reassembler.Reset();
                    instance->ClearReceivedQueue();
                    instance->state = BleState::kIdle;
                    instance->pairing_authorized = false;
                    instance->passkey = 0;
                    instance->passkey_pending = false;
                    instance->encrypted = false;
                    instance->authenticated = false;
                    instance->bonded = false;
                    // Rotate boot_nonce after every disconnect to prevent replay.
                    instance->active_boot_nonce = 0;
                    instance->beacon_dirty.store(false, std::memory_order_release);
                }
                if (conn_duration_us > 0) {
                    power::AddBleConnMs(static_cast<uint32_t>(conn_duration_us / 1000));
                }
                xSemaphoreGive(instance->session_event);
                NOTE4_LOGI(kTag, "disconnected", "session=%lu reason=%d",
                           static_cast<unsigned long>(disconnected_session),
                           event->disconnect.reason);
                instance->RequestAdvertise(false, kDefaultPairingWindowMs);
                return 0;
            }

            case BLE_GAP_EVENT_ADV_COMPLETE: {
                bool pairing_expired = false;
                {
                    SemaphoreGuard guard(instance->lock);
                    pairing_expired = instance->state == BleState::kPairing;
                    instance->pairing_requested = false;
                    if (instance->connection_handle == kNoConnection &&
                        instance->state != BleState::kFault) {
                        instance->state = BleState::kIdle;
                    }
                }
                if (pairing_expired) {
                    NOTE4_LOGI(kTag, "pairing_window_closed", "reason=expired");
                }
                if (!instance->telemetry_only) instance->RequestAdvertise(false, kDefaultPairingWindowMs);
                return 0;
            }

            case BLE_GAP_EVENT_ENC_CHANGE: {
                ble_gap_conn_desc descriptor{};
                const bool secure = event->enc_change.status == 0 &&
                    ble_gap_conn_find(event->enc_change.conn_handle,
                                      &descriptor) == 0 &&
                    descriptor.sec_state.encrypted &&
                    descriptor.sec_state.authenticated &&
                    descriptor.sec_state.bonded;
                uint32_t secure_session = 0;
                {
                    SemaphoreGuard guard(instance->lock);
                    secure_session = instance->session_id;
                    instance->state = secure ? BleState::kConnectedSecured
                                             : BleState::kConnectedUnsecured;
                    instance->encrypted = descriptor.sec_state.encrypted;
                    instance->authenticated = descriptor.sec_state.authenticated;
                    instance->bonded = descriptor.sec_state.bonded;
                    if (secure && instance->subscribed) {
                        instance->state = BleState::kTransportReady;
                    }
                    instance->pairing_authorized = false;
                }
                xSemaphoreGive(instance->session_event);
                NOTE4_LOGI(kTag, "security_complete", "session=%lu status=%d secure=%d",
                           static_cast<unsigned long>(secure_session), event->enc_change.status,
                           secure ? 1 : 0);
                if (!secure) {
                    ble_gap_terminate(event->enc_change.conn_handle,
                                      BLE_ERR_AUTH_FAIL);
                }
                return 0;
            }

            case BLE_GAP_EVENT_SUBSCRIBE: {
                if (event->subscribe.attr_handle ==
                    instance->notify_value_handle) {
                    uint32_t subscribe_session = 0;
                    ble_gap_conn_desc descriptor{};
                    const bool secure =
                        ble_gap_conn_find(event->subscribe.conn_handle,
                                          &descriptor) == 0 &&
                        descriptor.sec_state.encrypted &&
                        descriptor.sec_state.authenticated &&
                        descriptor.sec_state.bonded;
                    {
                        SemaphoreGuard guard(instance->lock);
                        subscribe_session = instance->session_id;
                        instance->subscribed = event->subscribe.cur_notify != 0;
                        if (secure) {
                            instance->state = instance->subscribed
                                ? BleState::kTransportReady
                                : BleState::kConnectedSecured;
                        } else if (!instance->pairing_authorized &&
                                   instance->hub_auth_enabled.load(std::memory_order_acquire)) {
                            instance->state = instance->subscribed
                                ? BleState::kTransportReady
                                : BleState::kConnectedUnsecured;
                        }
                    }
                    xSemaphoreGive(instance->session_event);
                    NOTE4_LOGI(kTag, "notification_subscription",
                               "session=%lu enabled=%d secure=%d",
                               static_cast<unsigned long>(subscribe_session),
                               event->subscribe.cur_notify != 0 ? 1 : 0, secure ? 1 : 0);
                }
                return 0;
            }

            case BLE_GAP_EVENT_NOTIFY_TX:
                if (event->notify_tx.attr_handle ==
                        instance->notify_value_handle &&
                    event->notify_tx.status == 0) {
                    instance->PumpTransmit();
                } else if (event->notify_tx.attr_handle ==
                           instance->notify_value_handle) {
                    SemaphoreGuard guard(instance->lock);
                    instance->transmit_active = false;
                    instance->transmit_size = 0;
                }
                return 0;

            case BLE_GAP_EVENT_MTU: {
                SemaphoreGuard guard(instance->lock);
                instance->negotiated_mtu = event->mtu.value;
                instance->transmit_packet_capacity =
                    std::max<std::size_t>(kMinimumPacketCapacity,
                                          event->mtu.value - 3U);
                return 0;
            }

            case BLE_GAP_EVENT_PASSKEY_ACTION:
                if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
                    bool authorized = false;
                    {
                        SemaphoreGuard guard(instance->lock);
                        authorized = instance->pairing_authorized &&
                            instance->connection_handle ==
                                event->passkey.conn_handle;
                    }
                    if (!authorized) return BLE_HS_EAUTHEN;
                    NOTE4_LOGI(kTag, "pairing_challenge", "session=%lu method=display_only",
                               static_cast<unsigned long>(instance->session_id));
                    ble_sm_io io{};
                    io.action = BLE_SM_IOACT_DISP;
                    // Uniform 000000-999999 passkey: reject the tail above
                    // 10^9 to avoid modulo bias, then take mod 10^6.
                    uint32_t random_value = 0;
                    do {
                        random_value = esp_random();
                    } while (random_value >= 1000000000U);
                    io.passkey = random_value % 1000000U;
                    {
                        SemaphoreGuard guard(instance->lock);
                        instance->passkey = io.passkey;
                        instance->passkey_pending = true;
                    }
                    return ble_sm_inject_io(event->passkey.conn_handle, &io);
                }
                return BLE_HS_EAUTHEN;

            case BLE_GAP_EVENT_REPEAT_PAIRING:
                // Never delete an existing bond because a remote peer asks.
                return BLE_GAP_REPEAT_PAIRING_IGNORE;

            default:
                return 0;
        }
    }

    int Advertise(bool pairing, int32_t pairing_window_ms) {
        if (advertise_mutex == nullptr) return BLE_HS_EBUSY;
        SemaphoreGuard adv_guard(advertise_mutex);
        if (!synchronized || ble_gap_adv_active()) {
            return 0;
        }
        int result = 0;
        if (telemetry_only) {
            ble_hs_adv_fields fields{};
            fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
            fields.name = reinterpret_cast<uint8_t*>(
                const_cast<char*>(kDeviceName));
            fields.name_len = sizeof(kDeviceName) - 1;
            fields.name_is_complete = 1;
            fields.svc_data_uuid16 = telemetry.data();
            fields.svc_data_uuid16_len = telemetry.size();
            result = ble_gap_adv_set_fields(&fields);
            if (result != 0) {
                NOTE4_LOGW(kTag, "advertising_failed", "step=fields error=%d", result);
                return result;
            }
            ble_hs_adv_fields response{};
            result = ble_gap_adv_rsp_set_fields(&response);
            if (result != 0) {
                NOTE4_LOGW(kTag, "advertising_failed", "step=scan_response error=%d", result);
                return result;
            }
        } else {
            result = SetPrimaryBeaconFields();
            if (result != 0) return result;
            result = SetCompanionScanResponse();
            if (result != 0) return result;
        }
        bool fast_reconnect = false;
        {
            SemaphoreGuard state_guard(lock);
            fast_reconnect = !pairing && !telemetry_only && WantFastReconnectIntervalLocked();
        }
        // Reconnect advertising is non-pairable general discoverability: bonded
        // companions encrypt via SMP, while N4-HAB v1 hubs authenticate via
        // HMAC-SHA256 over the active boot_nonce when hub_psk is provisioned.
        ble_gap_adv_params parameters{};
        parameters.conn_mode = telemetry_only ? BLE_GAP_CONN_MODE_NON : BLE_GAP_CONN_MODE_UND;
        parameters.disc_mode = BLE_GAP_DISC_MODE_GEN;
        // Advertising intervals in 0.625 ms units: pairing/telemetry 100-150 ms,
        // recovery/clock-invalid reconnect 200-300 ms, idle reconnect 1.6-2.0 s.
        if (pairing || telemetry_only) {
            parameters.itvl_min = 0x00a0;
            parameters.itvl_max = 0x00f0;
        } else if (fast_reconnect) {
            parameters.itvl_min = 0x0140;
            parameters.itvl_max = 0x01e0;
        } else {
            parameters.itvl_min = 0x0a00;
            parameters.itvl_max = 0x0c80;
        }
        const int32_t duration = telemetry_only ? 2000 : pairing ? pairing_window_ms
                                         : kReconnectAdvertisingForever;
        result = ble_gap_adv_start(own_address_type, nullptr, duration,
                                   &parameters, GapEvent, nullptr);
        if (result == 0) {
            {
                SemaphoreGuard state_guard(lock);
                state = pairing ? BleState::kPairing : BleState::kAdvertising;
                last_adv_fast_interval = fast_reconnect;
            }
            NOTE4_LOGI(kTag, "advertising_started", "mode=%s duration_ms=%ld",
                       note4::log::Token(telemetry_only ? "bthome"
                                         : pairing      ? "pairing"
                                                        : "reconnect")
                           .c_str(),
                       static_cast<long>(duration));
        } else {
            NOTE4_LOGW(kTag, "advertising_failed", "step=start error=%d", result);
        }
        return result;
    }

    bool PumpTransmit() {
        std::array<uint8_t, 512> packet{};
        std::size_t packet_size = 0;
        uint16_t connection = kNoConnection;
        uint16_t attribute = 0;
        {
            SemaphoreGuard guard(lock);
            if (!transmit_active) {
                return false;
            }
            const std::size_t count = companion::FragmentCount(
                transmit_size, transmit_packet_capacity);
            if (transmit_fragment >= count) {
                transmit_active = false;
                transmit_size = 0;
                return true;
            }
            const auto status = companion::EncodeFragment(
                transmit_frame.data(), transmit_size, transmit_frame_id,
                transmit_fragment, transmit_packet_capacity, packet.data(),
                packet.size(), &packet_size);
            connection = connection_handle;
            attribute = notify_value_handle;
            if (status != companion::ProtocolStatus::kOk) {
                transmit_active = false;
                transmit_size = 0;
                return false;
            }
            ++transmit_fragment;
        }

        os_mbuf* buffer = ble_hs_mbuf_from_flat(packet.data(), packet_size);
        const int result = buffer == nullptr
            ? BLE_HS_ENOMEM
            : ble_gatts_notify_custom(connection, attribute, buffer);
        if (result != 0) {
            SemaphoreGuard guard(lock);
            transmit_active = false;
            transmit_size = 0;
            return false;
        }
        return true;
    }
};

}  // namespace note4::connectivity
