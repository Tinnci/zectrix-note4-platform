#pragma once

#include "note4_connectivity_service.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <memory>
#include <new>

#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "note4_log_event.h"
#include "sdkconfig.h"

#include "note4_alert_sync.h"
#include "note4_bitmap_rle.h"
#include "note4_ble_link.h"
#include "note4_connectivity_settings.h"
#include "note4_companion_identity.h"
#include "note4_companion_protocol.h"
#include "note4_clock_sync.h"
#include "note4_hub_auth.h"
#include "note4_status_pill_sync.h"
#include "note4_todo_sync.h"
#include "note4_weather_sync.h"
#include "note4_enrollment_publisher.h"
#include "note4_nfc_service.h"
#include "note4_pairing_bootstrap.h"
#include "note4_power_service.h"
#include "note4_power_telemetry.h"
#include "note4_storage_service.h"
#include "note4_sync_session.h"
#if CONFIG_NOTE4_ENABLE_WIFI
#include "note4_wifi_credentials.h"
#include "note4_wifi_esp_driver.h"
#endif
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
#include "note4_book_web.h"
#endif

namespace note4::connectivity {
namespace detail {

constexpr char kTag[] = "connectivity";
constexpr char kCompanionIdentityKey[] = "comp_identity";
constexpr uint32_t kCompanionIdentityMagic = 0x3150435aU;  // "ZCP1" LE
constexpr uint16_t kCompanionIdentityVersion = 1;

constexpr uint16_t kEnrollmentErrorNone = 0;
constexpr uint16_t kEnrollmentErrorMalformedProof = 1;
constexpr uint16_t kEnrollmentErrorSessionBindFailed = 2;
constexpr uint16_t kEnrollmentErrorInvalidProof = 3;
constexpr uint16_t kEnrollmentErrorMissingBootstrap = 4;
constexpr uint16_t kEnrollmentErrorIdentityMismatch = 5;
constexpr uint16_t kEnrollmentErrorNoStoredIdentity = 6;
constexpr uint16_t kEnrollmentErrorUnknownRequiredField = 7;
constexpr uint16_t kEnrollmentErrorDuplicateField = 8;
constexpr uint16_t kEnrollmentErrorStore = 9;
constexpr uint16_t kEnrollmentErrorSyncRequired = 10;
constexpr uint16_t kEnrollmentErrorSyncCursors = 11;
constexpr uint16_t kEnrollmentErrorClockSample = 12;
constexpr uint16_t kEnrollmentErrorUnsecuredLink = 13;
constexpr uint16_t kEnrollmentErrorHubPskNotProvisioned = 14;
constexpr uint16_t kEnrollmentErrorInvalidHubHmac = 15;
constexpr char kSyncStateKey[] = "comp_sync";
constexpr char kHubPskKey[] = "hub_psk";
constexpr uint32_t kUnbondedHubSessionTimeoutMs = 15000;
constexpr uint32_t kUnbondedHubRejectedGraceMs = 2000;

inline ConnectivityResult Map(companion::LinkResult result) {
    switch (result) {
        case companion::LinkResult::kOk: return ConnectivityResult::kOk;
        case companion::LinkResult::kBusy: return ConnectivityResult::kBusy;
        case companion::LinkResult::kUnavailable:
            return ConnectivityResult::kUnavailable;
        case companion::LinkResult::kInvalidArgument:
            return ConnectivityResult::kInvalidState;
        default: return ConnectivityResult::kTransportError;
    }
}

class EspBootstrapClock final : public companion::PairingBootstrapClock {
public:
    uint32_t MonotonicMilliseconds() const override {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    }
};

class EspBootstrapRandom final : public companion::PairingBootstrapRandom {
public:
    bool Fill(companion::BootstrapToken* token) override {
        if (token == nullptr) return false;
        for (auto& value : *token) {
            value = static_cast<uint8_t>(esp_random() & 0xffU);
        }
        return true;
    }
};

inline bool IsAllZero(const uint8_t* data, std::size_t size) {
    if (data == nullptr) return true;
    for (std::size_t index = 0; index < size; ++index) {
        if (data[index] != 0) return false;
    }
    return true;
}

inline bool ConstantTimeEqual(const uint8_t* first, const uint8_t* second,
                       std::size_t size) {
    if (first == nullptr || second == nullptr) return false;
    uint8_t difference = 0;
    for (std::size_t index = 0; index < size; ++index) {
        difference |= static_cast<uint8_t>(first[index] ^ second[index]);
    }
    return difference == 0;
}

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

inline void LogEnrollmentRejection(const char* reason, uint32_t session_id) {
    NOTE4_LOGW(kTag, "enrollment_proof_rejected", "session=%lu reason=%s",
               static_cast<unsigned long>(session_id), note4::log::Token(reason).c_str());
}

#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
class BookRadio final : public BookTransferRadio {
public:
    WifiDriverResult Start(BookTransferMode mode, const WifiCredentials& credentials) override {
        return mode == BookTransferMode::Hotspot ? driver_.StartAccessPoint(credentials) : driver_.StartStation(credentials);
    }
    WifiDriverResult Poll(BookTransferMode mode, char* address, std::size_t capacity) override {
        auto result = mode == BookTransferMode::Hotspot ? driver_.PollAccessPoint() : driver_.PollAssociation();
        if (result == WifiDriverResult::kReady && mode == BookTransferMode::Station) result = driver_.PollIp();
        if (result == WifiDriverResult::kReady && !driver_.LocalAddress(address, capacity)) return WifiDriverResult::kIpFailure;
        return result;
    }
    WifiDriverResult Stop() override { return driver_.StopStation(); }
    WifiLinkSnapshot Snapshot() const { return driver_.CachedSnapshot(); }
private:
    EspWifiBackendDriver driver_;
};

struct BookShare {
    BookRadio radio;
    EspBookWebServer server;
    BookTransfer transfer{radio, server};
};

inline bool BookPowerAllowed(const companion::ConnectivityConditions& conditions) {
    return conditions.power_state == companion::ProductPowerState::kActive &&
        (conditions.external_power || conditions.battery_percent >= 20);
}

inline bool BookPolicyAllowed(const companion::ConnectivityConditions& conditions) {
    return conditions.user_policy != companion::UserConnectivityPolicy::kOffline &&
        conditions.user_policy != companion::UserConnectivityPolicy::kPhoneOnly;
}

#endif

}  // namespace detail
using namespace detail;

struct ConnectivityService::Impl : PhoneResourceSender, companion::SyncStore,
                                   companion::SyncFrameSender {
    BleLink ble;
    nfc::NfcService* nfc_service = nullptr;
    storage::StorageService* storage_service = nullptr;
    EspBootstrapClock bootstrap_clock;
    EspBootstrapRandom bootstrap_random;
    std::unique_ptr<companion::PairingBootstrap> bootstrap;
    companion::EnrollmentPublisher enrollment_publisher;
    std::atomic<bool> initialized{false};
    bool initialization_started = false;
    std::atomic<bool> stop_session_task{false};
    std::atomic<bool> protocol_negotiated_local{false};
    std::atomic<bool> peer_authorized{false};
    std::atomic<uint32_t> protocol_session_id{0};
    std::atomic<uint32_t> peer_authorized_session_id{0};
    SemaphoreHandle_t session_task_done = nullptr;
    SemaphoreHandle_t clear_bonds_mutex = nullptr;
    SemaphoreHandle_t clear_bonds_done = nullptr;
    SemaphoreHandle_t resource_mutex = nullptr;
    std::atomic<bool> clear_bonds_requested{false};
    std::atomic<ConnectivityResult> clear_bonds_result{
        ConnectivityResult::kTransportError};
    std::array<uint8_t, 16> stored_companion_id{};
    bool stored_companion_id_valid = false;
    std::array<uint8_t, companion::kHubPskSize> hub_psk{};
    std::atomic<bool> hub_psk_valid{false};
    std::atomic<bool> beacon_clock_valid{false};
    std::atomic<bool> beacon_low_batt_recovery{false};
    std::atomic<bool> beacon_external_power{false};
    std::atomic<bool> beacon_charging{false};
    std::atomic<bool> beacon_charge_full{false};
    std::atomic<bool> beacon_charge_fault{false};
    std::atomic<uint8_t> beacon_battery_pct{255};
    std::atomic<uint16_t> beacon_battery_mv{0};
    std::atomic<uint8_t> beacon_active_card{0};
    std::atomic<bool> beacon_audio_muted{false};
    std::atomic<bool> beacon_quiet_hours{false};
    std::atomic<bool> beacon_timer_active{false};
    std::atomic<uint32_t> button_sync_deadline_ms{0};
    std::atomic<uint32_t> last_sync_ms{0};
    uint32_t clock_sample_session_id = 0;

    // Staging state for BLE kStream IMA-ADPCM audio clips (protected by resource_mutex).
    struct AudioStreamStaging {
        bool active = false;
        uint32_t session_id = 0;
        uint16_t stream_id = 0;
        uint8_t volume = 70;
        bool ignore_quiet_hours = false;
        uint32_t total_bytes = 0;
        uint32_t received_bytes = 0;
        uint32_t expected_crc32 = 0;
        std::unique_ptr<uint8_t[]> buffer;
        void Reset() {
            active = false;
            session_id = 0;
            stream_id = 0;
            total_bytes = 0;
            received_bytes = 0;
            expected_crc32 = 0;
            buffer.reset();
        }
    } audio_stream;
    ConnectivityService::AudioCommand pending_audio_command{};

    // Staging state for BLE kStream 400x300 1bpp PackBits RLE bitmap cards.
    struct CardStreamStaging {
        bool active = false;
        uint32_t session_id = 0;
        uint16_t stream_id = 0;
        bool auto_focus = false;
        uint32_t revision = 0;
        uint32_t total_bytes = 0;
        uint32_t received_bytes = 0;
        uint32_t expected_crc32 = 0;
        std::unique_ptr<uint8_t[]> buffer;
        void Reset() {
            active = false;
            session_id = 0;
            stream_id = 0;
            auto_focus = false;
            revision = 0;
            total_bytes = 0;
            received_bytes = 0;
            expected_crc32 = 0;
            buffer.reset();
        }
    } card_stream;
    ConnectivityService::CardBitmapUpdate pending_card_bitmap{};

    ~Impl() override {
        companion::SecureZero(hub_psk.data(), hub_psk.size());
        hub_psk_valid.store(false, std::memory_order_release);
    }
#if CONFIG_NOTE4_ENABLE_WIFI
    std::unique_ptr<StoredWifiCredentials> wifi_credentials;
#endif
#if CONFIG_NOTE4_ENABLE_WIFI_HTTP
    EspWifiBackendDriver wifi_driver;
#endif
    std::unique_ptr<WifiBackend> wifi_backend;
    std::unique_ptr<ResourceClient> resource_client;
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
    std::unique_ptr<BookShare> book_share;
    BookTransferSnapshot book_status;
#endif

    bool BookBusy() const {
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
        return book_share && book_share->transfer.Busy();
#else
        return false;
#endif
    }
    companion::ConnectivityConditions resource_conditions{};
    // Provisioning status is independent of whether HTTPS was compiled in.
    bool wifi_credentials_available = false;
    uint32_t resource_sequence = 0;
    uint32_t resource_phone_session = 0;
    uint32_t next_outbound_sequence = 1;
    std::array<uint8_t, 64> resource_payload{};
    std::array<uint8_t, companion::kMaximumFrameSize> resource_frame{};
    companion::SyncEngine sync_engine;
    companion::SyncSession sync_session{sync_engine};
    RadioArbiter radio_arbiter;
    companion::ClockMailbox clock_mailbox;

    companion::StoreReadStatus Load(uint8_t* output, std::size_t capacity,
                                    std::size_t* output_size) override {
        if (storage_service == nullptr) return companion::StoreReadStatus::kError;
        std::size_t size = 0;
        const auto result = storage_service->GetBlob(kSyncStateKey, nullptr, &size);
        if (result == ESP_ERR_NOT_FOUND) return companion::StoreReadStatus::kNotFound;
        if (result != ESP_OK) return companion::StoreReadStatus::kError;
        *output_size = size;
        if (size > capacity) return companion::StoreReadStatus::kOk;
        return storage_service->GetBlob(kSyncStateKey, output, output_size) == ESP_OK
            ? companion::StoreReadStatus::kOk : companion::StoreReadStatus::kError;
    }

    bool Save(const uint8_t* input, std::size_t size) override {
        return storage_service != nullptr &&
            storage_service->SetBlob(kSyncStateKey, input, size) == ESP_OK;
    }

    companion::LinkResult SendSyncFrame(const uint8_t* frame, std::size_t size) override {
        return ble.SendForSession(protocol_session_id.load(), frame, size);
    }

    bool IsSessionPeerAuthorized(const BleSnapshot& link) const {
        return link.state == BleState::kTransportReady &&
               peer_authorized.load(std::memory_order_acquire) &&
               peer_authorized_session_id.load(std::memory_order_acquire) ==
                   link.session_id;
    }

    void SetSessionPeerAuthorized(uint32_t session_id) {
        peer_authorized_session_id.store(session_id, std::memory_order_release);
        peer_authorized.store(true, std::memory_order_release);
        last_sync_ms.store(MonotonicMilliseconds() | 1U, std::memory_order_release);
    }

    void ResetSessionPeerAuthorizedIfNeeded(uint32_t session_id) {
        if (peer_authorized_session_id.load(std::memory_order_acquire) !=
            session_id) {
            peer_authorized.store(false, std::memory_order_release);
        }
    }

    void ReleasePrimitives() {
        auto destroy = [](SemaphoreHandle_t& handle) {
            if (handle != nullptr) {
                vSemaphoreDelete(handle);
                handle = nullptr;
            }
        };
        destroy(session_task_done);
        destroy(clear_bonds_done);
        destroy(clear_bonds_mutex);
        destroy(resource_mutex);
    }

    // Runs in the session task only. ClearPeerBonds() submits the request
    // through clear_bonds_requested and blocks on clear_bonds_done so that
    // bootstrap/identity state is only ever mutated by the session owner.
    void ProcessPendingCommands() {
        if (!clear_bonds_requested.exchange(false, std::memory_order_acquire)) {
            return;
        }
        ConnectivityResult result = Map(ble.ClearBonds());
        if (result == ConnectivityResult::kOk) {
            peer_authorized.store(false, std::memory_order_release);
            peer_authorized_session_id.store(0, std::memory_order_release);
            {
                SemaphoreGuard guard(resource_mutex);
                clock_mailbox.Clear();
                clock_sample_session_id = 0;
                sync_session.Disconnect();
                if (storage_service != nullptr &&
                    storage_service->IsInitialized()) {
                    // Forget durable state before allowing a different identity.
                    esp_err_t erased = storage_service->Erase(kSyncStateKey);
                    if (erased == ESP_OK || erased == ESP_ERR_NOT_FOUND) {
                        if (sync_engine.Initialize(*this) == companion::SyncStatus::kOk) {
                            erased = storage_service->Erase(kCompanionIdentityKey);
                        } else erased = ESP_FAIL;
                    }
                    if (erased != ESP_OK && erased != ESP_ERR_NOT_FOUND) {
                        result = ConnectivityResult::kTransportError;
                        NOTE4_LOGW(kTag, "companion_reset_failed", "reason=%s",
                                   note4::log::Token(esp_err_to_name(erased)).c_str());
                    } else {
                        stored_companion_id_valid = false;
                        stored_companion_id.fill(0);
                    }
                } else result = ConnectivityResult::kUnavailable;
                if (bootstrap != nullptr) bootstrap->Cancel();
                enrollment_publisher.Reset();
                if (resource_client != nullptr) {
                    resource_client->PhoneDisconnected(MonotonicMilliseconds());
                }
                RefreshBeaconStateLocked(true);
            }
        }
        clear_bonds_result.store(result, std::memory_order_release);
        xSemaphoreGive(clear_bonds_done);
    }

    bool WriteNfcEnrollment(const companion::BootstrapMaterial& material) {
        nfc::EnrollmentNdefInfo info{};
        std::array<uint8_t, 6> mac{};
        if (esp_read_mac(mac.data(), ESP_MAC_BT) == ESP_OK) {
            info.ble_address_type = 0;  // public address
            info.ble_address = mac;
            std::copy(mac.begin(), mac.end(), info.device_id.begin());
        }
        const esp_err_t err = nfc_service->PrepareEnrollmentNdef(
            material.generation, material.token, info);
        if (err != ESP_OK) {
            NOTE4_LOGW(kTag, "nfc_enrollment_prepare_failed", "reason=%s",
                       note4::log::Token(esp_err_to_name(err)).c_str());
            return false;
        }
        NOTE4_LOGI(kTag, "nfc_enrollment_prepared", "generation=%lu",
                   static_cast<unsigned long>(material.generation));
        return true;
    }

    void MaybeRefreshNfcEnrollment() {
        if (nfc_service == nullptr || bootstrap == nullptr) return;
        const nfc::NfcSnapshot nfc = nfc_service->Snapshot();
        enrollment_publisher.Refresh(*bootstrap, bootstrap_clock.MonotonicMilliseconds(),
            nfc.field_present, [this](const companion::BootstrapMaterial& material) {
                return WriteNfcEnrollment(material);
            });
    }

    bool PollNfcFieldAndOpenPairing() {
        if (nfc_service == nullptr || bootstrap == nullptr) return false;
        nfc::NfcFieldEvent event{};
        if (!nfc_service->TakeFieldEvent(&event)) return false;
        if (event != nfc::NfcFieldEvent::kRising) return true;
        const companion::BootstrapStatus status = enrollment_publisher.OpenPairingWindow(*bootstrap);
        if (status != companion::BootstrapStatus::kOk) {
            NOTE4_LOGW(kTag, "nfc_pairing_window_rejected", "reason=%d", static_cast<int>(status));
            return true;
        }
        const companion::LinkResult start =
            ble.Start(bootstrap->pairing_window_ms());
        NOTE4_LOGI(kTag, "nfc_pairing_window_opened", "start_result=%d", static_cast<int>(start));
        return true;
    }

    uint32_t NextSessionWakeMs() const {
        uint32_t wake = UINT32_MAX;
        if (bootstrap != nullptr && nfc_service != nullptr) {
            wake = enrollment_publisher.NextWakeMs(*bootstrap,
                bootstrap_clock.MonotonicMilliseconds(), nfc_service->Snapshot().field_present);
        }
        const uint32_t sync_deadline = button_sync_deadline_ms.load(std::memory_order_acquire);
        if (sync_deadline != 0) {
            const uint32_t now_ms = MonotonicMilliseconds();
            const uint32_t rem = DeadlineReached(now_ms, sync_deadline) ? 1U : (sync_deadline - now_ms);
            wake = std::min(wake, rem);
        }
        return wake;
    }

    struct HelloAckDecision {
        uint8_t status = companion::kHelloAckStatusOk;
        bool peer_authorized = false;
        uint16_t error_reason = kEnrollmentErrorNone;
        bool has_clock = false;
        companion::ClockSample clock{};
    };

    struct ParsedHelloFields {
        bool has_proof = false;
        bool has_identity = false;
        bool has_cursors = false;
        bool has_clock = false;
        bool has_hub_hmac = false;
        companion::SyncCursors peer_cursors{};
        companion::ClockSample clock{};
        uint32_t proof_generation = 0;
        uint32_t hub_nonce = 0;
        std::array<uint8_t, 16> proof_token{};
        std::array<uint8_t, 16> proof_companion_id{};
        std::array<uint8_t, 16> identity_companion_id{};
        std::array<uint8_t, companion::kHubHmacTagSize> hub_hmac_tag{};
    };

    static bool ParseHelloFields(uint32_t session_id,
                                 const companion::FrameView& frame,
                                 ParsedHelloFields* parsed,
                                 HelloAckDecision* decision) {
        bool clock_seen = false;
        companion::TlvReader reader(frame.payload, frame.payload_size);
        companion::TlvField field{};
        bool present = false;
        while (true) {
            const companion::ProtocolStatus status = reader.Next(&field, &present);
            if (status != companion::ProtocolStatus::kOk) {
                LogEnrollmentRejection("malformed_tlv", session_id);
                decision->status = companion::kHelloAckStatusRejected;
                decision->error_reason = kEnrollmentErrorMalformedProof;
                return false;
            }
            if (!present) break;
            if (field.type == companion::kHelloEnrollmentProofType) {
                if (parsed->has_proof) {
                    LogEnrollmentRejection("duplicate_proof", session_id);
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorDuplicateField;
                    return false;
                }
                parsed->has_proof = true;
                if (companion::DecodeEnrollmentProofValue(
                        field.value, field.value_size, &parsed->proof_generation,
                        parsed->proof_token.data(),
                        parsed->proof_companion_id.data()) !=
                        companion::ProtocolStatus::kOk ||
                    IsAllZero(parsed->proof_companion_id.data(),
                              parsed->proof_companion_id.size())) {
                    LogEnrollmentRejection("malformed_proof", session_id);
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorMalformedProof;
                    return false;
                }
            } else if (field.type == companion::kHelloCompanionIdentityType) {
                if (parsed->has_identity) {
                    LogEnrollmentRejection("duplicate_identity", session_id);
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorDuplicateField;
                    return false;
                }
                parsed->has_identity = true;
                if (companion::DecodeCompanionIdentityValue(
                        field.value, field.value_size,
                        parsed->identity_companion_id.data()) !=
                        companion::ProtocolStatus::kOk ||
                    IsAllZero(parsed->identity_companion_id.data(),
                              parsed->identity_companion_id.size())) {
                    LogEnrollmentRejection("malformed_identity", session_id);
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorMalformedProof;
                    return false;
                }
            } else if (field.type == companion::kHelloSyncCursorsType) {
                if (parsed->has_cursors ||
                    companion::DecodeSyncCursors(
                        field.value, field.value_size, &parsed->peer_cursors) !=
                        companion::ProtocolStatus::kOk) {
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorSyncCursors;
                    return false;
                }
                parsed->has_cursors = true;
            } else if (field.type == companion::kHelloClockSampleType) {
                parsed->has_clock =
                    !clock_seen &&
                    companion::DecodeClockSampleValue(
                        field.value, field.value_size, &parsed->clock) ==
                        companion::ProtocolStatus::kOk;
                clock_seen = true;
                // An optional bad clock hint must not prevent ordinary sync.
                if (!parsed->has_clock && field.required) {
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorClockSample;
                    return false;
                }
            } else if (field.type == companion::kHelloHubHmacType) {
                if (parsed->has_hub_hmac) {
                    LogEnrollmentRejection("duplicate_hub_hmac", session_id);
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorDuplicateField;
                    return false;
                }
                parsed->has_hub_hmac = true;
                if (companion::DecodeHelloHubHmacValue(
                        field.value, field.value_size, &parsed->hub_nonce,
                        parsed->hub_hmac_tag.data()) !=
                        companion::ProtocolStatus::kOk ||
                    parsed->hub_nonce == 0) {
                    LogEnrollmentRejection("malformed_hub_hmac", session_id);
                    decision->status = companion::kHelloAckStatusRejected;
                    decision->error_reason = kEnrollmentErrorInvalidHubHmac;
                    return false;
                }
            } else if (field.required) {
                LogEnrollmentRejection("unknown_required_field", session_id);
                decision->status = companion::kHelloAckStatusRejected;
                decision->error_reason = kEnrollmentErrorUnknownRequiredField;
                return false;
            }
        }

        if (!parsed->has_cursors || (parsed->has_proof && parsed->has_identity) ||
            (parsed->has_proof && parsed->has_hub_hmac)) {
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = !parsed->has_cursors
                ? kEnrollmentErrorSyncRequired
                : kEnrollmentErrorDuplicateField;
            return false;
        }
        if (!parsed->has_proof && !parsed->has_identity) {
            NOTE4_LOGI(kTag, "hello_received", "session=%lu proof=absent",
                       static_cast<unsigned long>(session_id));
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorNoStoredIdentity;
            return false;
        }
        return true;
    }

    void AuthorizeWithEnrollmentProof(uint32_t session_id,
                                      const ParsedHelloFields& parsed,
                                      HelloAckDecision* decision) {
        if (stored_companion_id_valid &&
            !ConstantTimeEqual(parsed.proof_companion_id.data(),
                               stored_companion_id.data(),
                               stored_companion_id.size())) {
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorIdentityMismatch;
            return;
        }
        if (bootstrap == nullptr) {
            LogEnrollmentRejection("missing_bootstrap", session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorMissingBootstrap;
            return;
        }

        companion::BootstrapStatus status =
            companion::BootstrapStatus::kInvalidState;
        // Consume the single-use token only while the session is still current
        // and transport-ready, then release the BLE link lock before NVS flash
        // I/O so GATT/GAP callbacks are never stalled by storage writes.
        bool session_current = ble.WithCurrentTransportSession(
            session_id, [&]() {
                status = bootstrap->ValidateEnrollmentProof(
                    session_id, parsed.proof_generation,
                    parsed.proof_token.data(), parsed.proof_token.size());
            });
        if (session_current && status == companion::BootstrapStatus::kOk) {
            if (!PersistCompanionIdentity(parsed.proof_companion_id.data(),
                                          parsed.proof_generation)) {
                status = companion::BootstrapStatus::kStoreError;
            } else if (!ble.WithCurrentTransportSession(session_id, [&]() {
                           SetSessionPeerAuthorized(session_id);
                       })) {
                session_current = false;
            }
        }

        if (!session_current) {
            LogEnrollmentRejection("session_changed", session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorSessionBindFailed;
        } else if (status == companion::BootstrapStatus::kStoreError) {
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorStore;
        } else if (status != companion::BootstrapStatus::kOk) {
            LogEnrollmentRejection("invalid_proof", session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorInvalidProof;
        } else {
            NOTE4_LOGI(kTag, "companion_enrolled", "session=%lu generation=%lu",
                       static_cast<unsigned long>(session_id),
                       static_cast<unsigned long>(parsed.proof_generation));
        }
    }

    void AuthorizeWithStoredIdentity(uint32_t session_id,
                                     const ParsedHelloFields& parsed,
                                     HelloAckDecision* decision) {
        if (!stored_companion_id_valid) {
            LogEnrollmentRejection("no_stored_identity", session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorNoStoredIdentity;
        } else if (!ConstantTimeEqual(parsed.identity_companion_id.data(),
                                      stored_companion_id.data(),
                                      stored_companion_id.size())) {
            LogEnrollmentRejection("identity_mismatch", session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorIdentityMismatch;
        } else if (!ble.WithCurrentTransportSession(session_id, [&]() {
                       SetSessionPeerAuthorized(session_id);
                   })) {
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorSessionBindFailed;
        }
    }

    void StartHelloSyncSession(const BleSnapshot& link,
                               const companion::SyncCursors& peer_cursors,
                               uint32_t sequence,
                               HelloAckDecision* decision) {
        decision->peer_authorized = IsSessionPeerAuthorized(link);
        companion::SyncStatus status = companion::SyncStatus::kNotInitialized;
        {
            SemaphoreGuard guard(resource_mutex);
            status = sync_session.Start(peer_cursors, MonotonicMilliseconds(),
                                        sequence);
        }
        if (status != companion::SyncStatus::kOk) {
            decision->status = companion::kHelloAckStatusRejected;
            decision->peer_authorized = false;
            decision->error_reason =
                status == companion::SyncStatus::kStoreError ||
                status == companion::SyncStatus::kNotInitialized
                    ? kEnrollmentErrorStore
                    : kEnrollmentErrorSyncCursors;
            NOTE4_LOGW(kTag, "sync_reconcile_failed", "status=%u",
                       static_cast<unsigned>(status));
        }
    }

    void AuthorizeWithHubHmac(uint32_t session_id,
                              const ParsedHelloFields& parsed,
                              HelloAckDecision* decision) {
        if (!hub_psk_valid.load(std::memory_order_acquire)) {
            LogEnrollmentRejection("hub_psk_not_provisioned", session_id);
            ble.InvalidateBootNonceForSession(session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorHubPskNotProvisioned;
            return;
        }
        if (!parsed.has_identity) {
            LogEnrollmentRejection("hub_missing_identity", session_id);
            ble.InvalidateBootNonceForSession(session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorNoStoredIdentity;
            return;
        }
        if (!parsed.has_clock) {
            LogEnrollmentRejection("hub_missing_clock", session_id);
            ble.InvalidateBootNonceForSession(session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorClockSample;
            return;
        }

        std::array<uint8_t, companion::kHubPskSize> local_psk{};
        bool have_psk = false;
        {
            SemaphoreGuard guard(resource_mutex);
            if (hub_psk_valid.load(std::memory_order_acquire)) {
                local_psk = hub_psk;
                have_psk = true;
            }
        }

        std::array<uint8_t, 6> own_mac_be{};
        const bool mac_ok = ble.CopyOwnMacBe(&own_mac_be);
        const uint32_t active_nonce = ble.ActiveBootNonce();
        const bool verified =
            have_psk && mac_ok && active_nonce != 0 &&
            parsed.hub_nonce == active_nonce &&
            companion::VerifyHubHmac(
                local_psk.data(), own_mac_be.data(), parsed.hub_nonce,
                parsed.identity_companion_id.data(),
                parsed.clock.unix_milliseconds, parsed.hub_hmac_tag.data());
        companion::SecureZero(local_psk.data(), local_psk.size());

        if (!verified) {
            LogEnrollmentRejection("invalid_hub_hmac", session_id);
            ble.InvalidateBootNonceForSession(session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorInvalidHubHmac;
            return;
        }

        if (!ble.ConsumeBootNonceInTransportSession(
                session_id, parsed.hub_nonce,
                [&]() { SetSessionPeerAuthorized(session_id); })) {
            LogEnrollmentRejection("hub_nonce_consumed", session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision->status = companion::kHelloAckStatusRejected;
            decision->error_reason = kEnrollmentErrorSessionBindFailed;
            return;
        }

        NOTE4_LOGI(kTag, "hub_hmac_authorized", "session=%lu",
                   static_cast<unsigned long>(session_id));
    }

    HelloAckDecision ProcessHelloPayload(uint32_t session_id,
                                         const BleSnapshot& link,
                                         const companion::FrameView& frame) {
        HelloAckDecision decision{};
        ParsedHelloFields parsed{};
        if (!ParseHelloFields(session_id, frame, &parsed, &decision)) {
            return decision;
        }
        decision.has_clock = parsed.has_clock;
        decision.clock = parsed.clock;

        const bool link_bonded_secure =
            link.encrypted && link.authenticated && link.bonded;
        if (parsed.has_hub_hmac) {
            AuthorizeWithHubHmac(session_id, parsed, &decision);
        } else if (!link_bonded_secure) {
            LogEnrollmentRejection("unsecured_link", session_id);
            peer_authorized.store(false, std::memory_order_release);
            decision.status = companion::kHelloAckStatusRejected;
            decision.error_reason = kEnrollmentErrorUnsecuredLink;
        } else if (parsed.has_proof) {
            AuthorizeWithEnrollmentProof(session_id, parsed, &decision);
        } else if (parsed.has_identity) {
            AuthorizeWithStoredIdentity(session_id, parsed, &decision);
        }

        if (decision.status == companion::kHelloAckStatusOk) {
            StartHelloSyncSession(link, parsed.peer_cursors,
                                  frame.header.sequence, &decision);
        }
        if (decision.status != companion::kHelloAckStatusOk) {
            peer_authorized.store(false);
        }
        return decision;
    }

    bool PersistCompanionIdentity(const uint8_t companion_id[16],
                                  uint32_t generation) {
        if (storage_service == nullptr || !storage_service->IsInitialized()) {
            NOTE4_LOGW(kTag, "companion_identity_persist_skipped", "");
            return false;
        }
        companion::CompanionIdentityRecord record{};
        record.magic = kCompanionIdentityMagic;
        record.version = kCompanionIdentityVersion;
        std::memcpy(record.companion_id, companion_id,
                    sizeof(record.companion_id));
        record.enrollment_generation = generation;
        std::array<uint8_t, companion::kCompanionIdentityRecordSize> encoded{};
        companion::EncodeCompanionIdentityRecord(record, encoded.data());
        const esp_err_t err = storage_service->SetBlob(
            kCompanionIdentityKey, encoded.data(), encoded.size());
        if (err != ESP_OK) {
            NOTE4_LOGW(kTag, "companion_identity_persist_failed", "reason=%s",
                       note4::log::Token(esp_err_to_name(err)).c_str());
            return false;
        }
        std::memcpy(stored_companion_id.data(), companion_id,
                    stored_companion_id.size());
        stored_companion_id_valid = true;
        RefreshBeaconState(false);
        NOTE4_LOGI(kTag, "companion_identity_persisted", "generation=%lu",
                   static_cast<unsigned long>(generation));
        return true;
    }

    void LoadCompanionIdentity() {
        if (storage_service == nullptr || !storage_service->IsInitialized()) {
            return;
        }
        std::array<uint8_t, companion::kCompanionIdentityRecordSize> encoded{};
        std::size_t length = encoded.size();
        const esp_err_t err = storage_service->GetBlob(
            kCompanionIdentityKey, encoded.data(), &length);
        if (err != ESP_OK) return;
        companion::CompanionIdentityRecord record{};
        if (!companion::DecodeCompanionIdentityRecord(
                encoded.data(), length, &record) ||
            record.magic != kCompanionIdentityMagic ||
            record.version != kCompanionIdentityVersion ||
            record.reserved != 0 ||
            IsAllZero(record.companion_id, sizeof(record.companion_id))) {
            NOTE4_LOGW(kTag, "companion_identity_invalid", "");
            return;
        }
        std::memcpy(stored_companion_id.data(), record.companion_id,
                    stored_companion_id.size());
        stored_companion_id_valid = true;
        NOTE4_LOGI(kTag, "companion_identity_loaded", "generation=%lu",
                   static_cast<unsigned long>(record.enrollment_generation));
    }

    void LoadHubPsk() {
        companion::SecureZero(hub_psk.data(), hub_psk.size());
        hub_psk_valid.store(false, std::memory_order_release);
        if (storage_service == nullptr || !storage_service->IsInitialized()) {
            return;
        }
        std::array<uint8_t, companion::kHubPskSize> buffer{};
        std::size_t length = buffer.size();
        const esp_err_t err = storage_service->GetBlob(
            kHubPskKey, buffer.data(), &length);
        if (err == ESP_OK && length == companion::kHubPskSize &&
            !IsAllZero(buffer.data(), buffer.size())) {
            hub_psk = buffer;
            hub_psk_valid.store(true, std::memory_order_release);
            NOTE4_LOGI(kTag, "hub_psk_loaded", "");
        } else if (err == ESP_OK) {
            NOTE4_LOGW(kTag, "hub_psk_invalid", "");
        }
        companion::SecureZero(buffer.data(), buffer.size());
    }

    companion::N4HabBeacon BuildBeaconLocked() const {
        companion::N4HabBeacon beacon{};
        beacon.version = companion::kN4HabBeaconVersionV2;
        const bool psk = hub_psk_valid.load(std::memory_order_acquire);
        const uint32_t sync_deadline = button_sync_deadline_ms.load(std::memory_order_acquire);
        const bool button_sync = sync_deadline != 0 &&
            !DeadlineReached(MonotonicMilliseconds(), sync_deadline);
        uint8_t flags = 0;
        if (!stored_companion_id_valid && !psk) {
            flags |= companion::kBeaconFlagUnpaired;
        }
        if (!beacon_clock_valid.load(std::memory_order_acquire)) {
            flags |= companion::kBeaconFlagClockInvalid;
        }
        if (beacon_external_power.load(std::memory_order_acquire)) {
            flags |= companion::kBeaconFlagExternalPower;
        }
        if (beacon_low_batt_recovery.load(std::memory_order_acquire)) {
            flags |= companion::kBeaconFlagLowBattRecovery;
        }
        if (psk) {
            flags |= companion::kBeaconFlagHubPskProvisioned;
        }
        if (beacon_charging.load(std::memory_order_acquire)) {
            flags |= companion::kBeaconFlagCharging;
        }
        if (beacon_charge_full.load(std::memory_order_acquire)) {
            flags |= companion::kBeaconFlagChargeFull;
        }
        if (button_sync) {
            flags |= companion::kBeaconFlagButtonSync;
        }
        beacon.status_flags = flags;
        beacon.battery_pct = beacon_battery_pct.load(std::memory_order_acquire);
        beacon.battery_mv = beacon_battery_mv.load(std::memory_order_acquire);
        beacon.todo_rev_lo = 0;
        beacon.weather_rev_lo = 0;
        beacon.reserved = 0;  // alert_rev_lo
        beacon.pill_rev_lo = 0;
        if (sync_engine.IsInitialized()) {
            const auto cursors = sync_engine.Cursors();
            for (std::size_t i = 0; i < cursors.count; ++i) {
                const auto& entry = cursors.entries[i];
                if (entry.key == companion::kTodoSyncKey) {
                    beacon.todo_rev_lo =
                        static_cast<uint8_t>(entry.inbound_applied & 0xffU);
                } else if (entry.key == companion::kWeatherSyncKey) {
                    beacon.weather_rev_lo =
                        static_cast<uint8_t>(entry.inbound_applied & 0xffU);
                } else if (entry.key == companion::kAlertSyncKey) {
                    beacon.reserved =
                        static_cast<uint8_t>(entry.inbound_applied & 0xffU);
                } else if (entry.key == companion::kStatusPillSyncKey) {
                    beacon.pill_rev_lo =
                        static_cast<uint8_t>(entry.inbound_applied & 0xffU);
                }
            }
        }
        const auto telemetry = power::ReadPowerTelemetry(MonotonicMilliseconds());
        beacon.panel_temp_deci_c = telemetry.panel_temp_deci_c;
        beacon.epd_refresh_cnt_lo = static_cast<uint8_t>(
            (static_cast<uint32_t>(telemetry.epd_full_count) +
             static_cast<uint32_t>(telemetry.epd_partial_count)) & 0xffU);
        beacon.wake_cnt_lo = static_cast<uint8_t>(telemetry.wake_count & 0xffU);
        uint8_t ui_flags = beacon_active_card.load(std::memory_order_acquire) &
                           companion::kBeaconCardMask;
        if (beacon_audio_muted.load(std::memory_order_acquire)) {
            ui_flags |= companion::kBeaconStateFlagAudioMuted;
        }
        if (beacon_timer_active.load(std::memory_order_acquire)) {
            ui_flags |= companion::kBeaconStateFlagTimerActive;
        }
        beacon.ui_state_flags = ui_flags;
        beacon.boot_nonce = 0;
        return beacon;
    }

    companion::HelloAckTelemetry BuildHelloAckTelemetry(uint16_t ble_mtu) const {
        const auto pt = power::ReadPowerTelemetry(MonotonicMilliseconds());
        companion::HelloAckTelemetry t{};
        t.version = companion::kTelemetryTlvVersion;
        t.last_wake_reason = static_cast<uint8_t>(pt.last_wake_reason);
        t.battery_mv = beacon_battery_mv.load(std::memory_order_acquire);
        t.panel_temp_deci_c = pt.panel_temp_deci_c;
        t.battery_pct = beacon_battery_pct.load(std::memory_order_acquire);
        uint8_t flags = 0;
        if (beacon_external_power.load(std::memory_order_acquire)) flags |= companion::kTelemetryFlagExternal;
        if (beacon_charging.load(std::memory_order_acquire)) flags |= companion::kTelemetryFlagCharging;
        if (beacon_charge_full.load(std::memory_order_acquire)) flags |= companion::kTelemetryFlagChargeFull;
        if (beacon_charge_fault.load(std::memory_order_acquire)) flags |= companion::kTelemetryFlagChargeFault;
        if (beacon_audio_muted.load(std::memory_order_acquire)) flags |= companion::kTelemetryFlagAudioMuted;
        if (beacon_quiet_hours.load(std::memory_order_acquire)) flags |= companion::kTelemetryFlagQuietHours;
        t.power_flags = flags;
        t.wake_count = pt.wake_count;
        t.active_ms_total = pt.active_ms_total;
        t.ble_conn_ms_total = pt.ble_conn_ms_total;
        t.epd_energy_mj_total = pt.epd_energy_mj_total;
        t.epd_full_count = pt.epd_full_count;
        t.epd_partial_count = pt.epd_partial_count;
        t.audio_pa_ms_total = pt.audio_pa_ms_total;
        t.free_heap_kb = static_cast<uint16_t>(
            std::min<uint32_t>(esp_get_free_internal_heap_size() / 1024U, 65535U));
        t.ble_mtu = ble_mtu;
        return t;
    }

    void RefreshBeaconStateLocked(bool rotate_nonce = false) {
        const auto beacon = BuildBeaconLocked();
        ble.SetBeaconPayload(beacon, rotate_nonce);
    }

    void RefreshBeaconState(bool rotate_nonce = false) {
        if (resource_mutex != nullptr) {
            SemaphoreGuard guard(resource_mutex);
            RefreshBeaconStateLocked(rotate_nonce);
        } else {
            RefreshBeaconStateLocked(rotate_nonce);
        }
    }

    static uint32_t MonotonicMilliseconds() {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    }

    static bool DeadlineReached(uint32_t now, uint32_t deadline) {
        return static_cast<int32_t>(now - deadline) >= 0;
    }

    void ResourceSessionChanged() {
        if (resource_mutex == nullptr) return;
        SemaphoreGuard guard(resource_mutex);
        next_outbound_sequence = 1;
        sync_session.Disconnect();
        resource_phone_session = 0;
        if (resource_client != nullptr) {
            resource_client->PhoneDisconnected(MonotonicMilliseconds());
        }
    }

    // All callers hold resource_mutex, including foreground cancellation.
    void UpdateRadio(uint32_t now_ms) {
#if CONFIG_NOTE4_ENABLE_WIFI
        const bool claimed = EspWifiBackendDriver::RadioClaimed();
#else
        constexpr bool claimed = false;
#endif
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
        const auto& books = book_status;
#else
        const BookTransferSnapshot books{};
#endif
        radio_arbiter.Update(resource_client->WifiState(), books, claimed, now_ms);
    }

    uint32_t NextResourceWakeMs() {
        if (resource_mutex == nullptr) return UINT32_MAX;
        SemaphoreGuard guard(resource_mutex);
        const uint32_t now_ms = MonotonicMilliseconds();
        const uint32_t resource_next = resource_client == nullptr ? UINT32_MAX
            : resource_client->NextWakeMs(now_ms);
        uint32_t next = std::min(resource_next, radio_arbiter.NextSyncWakeMs(sync_session, now_ms,
            resource_client != nullptr && resource_client->AwaitingPhone()));
        if (BookBusy()) next = std::min(next, uint32_t{100});
        return next;
    }

    void PollResource(const BleSnapshot& link) {
        if (resource_mutex == nullptr || resource_client == nullptr) return;
        SemaphoreGuard guard(resource_mutex);
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
        if (book_share && book_share->transfer.Busy()) {
            book_share->transfer.Poll(MonotonicMilliseconds(), BookPowerAllowed(resource_conditions), BookPolicyAllowed(resource_conditions));
            book_status = book_share->transfer.Snapshot();
        }
#endif
        UpdateRadio(MonotonicMilliseconds());
        if (IsSessionPeerAuthorized(link) && protocol_negotiated_local.load()) {
            radio_arbiter.PollSync(sync_session, *this, next_outbound_sequence, MonotonicMilliseconds(),
                                   resource_client->AwaitingPhone());
            const auto status = sync_session.Status();
            if (status != companion::SyncSessionStatus::kActive &&
                status != companion::SyncSessionStatus::kDisconnected) {
                NOTE4_LOGW(kTag, "sync_session_failed", "session=%lu status=%u",
                           static_cast<unsigned long>(link.session_id),
                           static_cast<unsigned>(status));
                peer_authorized.store(false);
                ble.DisconnectSession(link.session_id);
            }
        }
        resource_conditions.phone = IsSessionPeerAuthorized(link) &&
            protocol_negotiated_local.load() &&
            (sync_session.Converged() || resource_client->AwaitingPhone())
                ? companion::PhoneAvailability::kConnected
                : companion::PhoneAvailability::kUnavailable;
        resource_client->Poll(resource_conditions, MonotonicMilliseconds());
        UpdateRadio(MonotonicMilliseconds());
    }

    // Called by ResourceClient on the session owner while resource_mutex is
    // held. Session validation is repeated by BleLink before the send.
    companion::LinkResult SendResource(
        uint32_t request_id,
        const companion::ResourceRequestMessage& request) override {
        const BleSnapshot link = ble.Snapshot();
        if (!IsSessionPeerAuthorized(link) || !protocol_negotiated_local.load() || !sync_session.Converged()) {
            return companion::LinkResult::kUnavailable;
        }
        const uint32_t sequence = next_outbound_sequence++;
        if (next_outbound_sequence == 0) next_outbound_sequence = 1;
        std::size_t payload_size = 0;
        std::size_t frame_size = 0;
        companion::FrameHeader header{};
        header.message_class = companion::MessageClass::kCommand;
        header.flags = companion::kAckRequested | companion::kRetriable;
        header.message_type = companion::kResourceRequestMessageType;
        header.request_id = request_id;
        header.sequence = sequence;
        if (companion::EncodeResourceRequestPayload(
                request, resource_payload.data(), resource_payload.size(),
                &payload_size) != companion::ProtocolStatus::kOk ||
            companion::EncodeFrame(
                header, resource_payload.data(), payload_size,
                resource_frame.data(), resource_frame.size(), &frame_size) !=
                companion::ProtocolStatus::kOk) {
            return companion::LinkResult::kInvalidArgument;
        }
        const auto result = ble.SendForSession(link.session_id,
                                               resource_frame.data(), frame_size);
        if (result == companion::LinkResult::kOk) {
            resource_sequence = sequence;
            resource_phone_session = link.session_id;
        }
        return result;
    }

    bool ProcessResourceResponse(uint32_t session_id,
                                  const companion::FrameView& frame) {
        if (frame.header.message_class != companion::MessageClass::kCommand ||
            frame.header.message_type != companion::kResourceRequestMessageType ||
            (frame.header.flags & companion::kResponse) == 0 ||
            resource_mutex == nullptr || resource_client == nullptr) return false;
        companion::ResourceResponseMessage decoded{};
        if (companion::DecodeResourceResponsePayload(
                frame.payload, frame.payload_size, &decoded) !=
                companion::ProtocolStatus::kOk) {
            decoded = {};
        }
        SemaphoreGuard guard(resource_mutex);
        bool consumed = false;
        if (resource_sequence == frame.header.sequence &&
            resource_phone_session == session_id) {
            // Lock ordering is resource -> BLE everywhere. A disconnect cannot
            // revoke authorization between this check and accepting the reply.
            ble.WithCurrentTransportSession(session_id, [&]() {
                if (peer_authorized.load() &&
                    peer_authorized_session_id.load() == session_id) {
                    consumed = resource_client->AcceptPhoneResponse(
                        frame.header.request_id, decoded, MonotonicMilliseconds());
                }
            });
        }
        return consumed;
    }

    void SendSimpleReply(uint32_t session_id, companion::MessageClass msg_class,
                         uint16_t msg_type, uint32_t request_id, uint32_t sequence,
                         const uint8_t* payload, std::size_t payload_size) {
        std::array<uint8_t, companion::kFrameHeaderSize + 16> frame_buf{};
        if (payload_size > 16) return;
        std::size_t frame_size = 0;
        companion::FrameHeader h{};
        h.message_class = msg_class;
        h.flags = companion::kResponse;
        h.message_type = msg_type;
        h.request_id = request_id;
        h.sequence = sequence;
        if (companion::EncodeFrame(h, payload, payload_size, frame_buf.data(),
                                   frame_buf.size(), &frame_size) ==
            companion::ProtocolStatus::kOk) {
            ble.SendForSession(session_id, frame_buf.data(), frame_size);
        }
    }

    bool ProcessAudioCommandFrame(uint32_t session_id, const companion::FrameView& frame) {
        if (frame.header.message_class != companion::MessageClass::kCommand ||
            (frame.header.flags & companion::kResponse) != 0) {
            return false;
        }
        if (!peer_authorized.load(std::memory_order_acquire) ||
            peer_authorized_session_id.load(std::memory_order_acquire) != session_id) {
            return false;
        }
        if (frame.header.message_type == companion::kCommandPlayChimeMessageType) {
            if (frame.payload_size != 4 || frame.payload[0] != 1) return false;
            const uint8_t chime_id = frame.payload[1];
            const uint8_t volume = std::min<uint8_t>(frame.payload[2], 100);
            const bool ignore_quiet = (frame.payload[3] & 1U) != 0U;
            const bool blocked =
                !ignore_quiet &&
                (beacon_audio_muted.load(std::memory_order_acquire) ||
                 beacon_quiet_hours.load(std::memory_order_acquire));
            uint8_t status = 0;
            if (blocked) {
                status = 1;  // muted or quiet hours
            } else if (resource_mutex != nullptr) {
                SemaphoreGuard guard(resource_mutex);
                if (pending_audio_command.kind != ConnectivityService::AudioCommand::Kind::kNone) {
                    status = 2;  // busy
                } else {
                    pending_audio_command = {};
                    pending_audio_command.kind = ConnectivityService::AudioCommand::Kind::kPlayChime;
                    pending_audio_command.chime_id = chime_id;
                    pending_audio_command.volume = volume;
                    pending_audio_command.ignore_quiet_hours = ignore_quiet;
                }
            } else {
                status = 3;
            }
            SendSimpleReply(session_id, companion::MessageClass::kCommand,
                            companion::kCommandPlayChimeMessageType,
                            frame.header.request_id, frame.header.sequence, &status, 1);
            return true;
        }
        if (frame.header.message_type == companion::kCommandAudioMuteMessageType) {
            if (frame.payload_size != 2 || frame.payload[0] != 1 || frame.payload[1] > 1) {
                return false;
            }
            const bool muted = frame.payload[1] != 0;
            beacon_audio_muted.store(muted, std::memory_order_release);
            if (resource_mutex != nullptr) {
                SemaphoreGuard guard(resource_mutex);
                pending_audio_command = {};
                pending_audio_command.kind = ConnectivityService::AudioCommand::Kind::kSetMute;
                pending_audio_command.muted = muted;
                RefreshBeaconStateLocked(false);
            }
            const uint8_t status = 0;
            SendSimpleReply(session_id, companion::MessageClass::kCommand,
                            companion::kCommandAudioMuteMessageType,
                            frame.header.request_id, frame.header.sequence, &status, 1);
            return true;
        }
        return false;
    }

    bool ProcessAudioStreamFrame(uint32_t session_id, const companion::FrameView& frame) {
        if (frame.header.message_class != companion::MessageClass::kStream ||
            (frame.header.flags & companion::kResponse) != 0) {
            return false;
        }
        if (!peer_authorized.load(std::memory_order_acquire) ||
            peer_authorized_session_id.load(std::memory_order_acquire) != session_id ||
            resource_mutex == nullptr) {
            return false;
        }
        const auto read16 = [](const uint8_t* p) -> uint16_t {
            return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U));
        };
        const auto read32 = [](const uint8_t* p) -> uint32_t {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
                   (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
        };
        auto send_ack = [&](uint16_t stream_id, uint8_t status, uint32_t received) {
            uint8_t ack[7]{};
            ack[0] = static_cast<uint8_t>(stream_id & 0xffU);
            ack[1] = static_cast<uint8_t>((stream_id >> 8U) & 0xffU);
            ack[2] = status;
            ack[3] = static_cast<uint8_t>(received & 0xffU);
            ack[4] = static_cast<uint8_t>((received >> 8U) & 0xffU);
            ack[5] = static_cast<uint8_t>((received >> 16U) & 0xffU);
            ack[6] = static_cast<uint8_t>((received >> 24U) & 0xffU);
            SendSimpleReply(session_id, companion::MessageClass::kStream,
                            companion::kStreamAudioAckMessageType,
                            frame.header.request_id, frame.header.sequence, ack, sizeof(ack));
        };

        if (frame.header.message_type == companion::kStreamAudioBeginMessageType) {
            if (frame.payload_size != 14 || frame.payload[0] != 1) return false;
            const uint8_t codec = frame.payload[1];
            const uint8_t volume = std::min<uint8_t>(frame.payload[2], 100);
            const bool ignore_quiet = (frame.payload[3] & 1U) != 0U;
            const uint16_t stream_id = read16(frame.payload + 4);
            const uint32_t total_bytes = read32(frame.payload + 6);
            const uint32_t crc = read32(frame.payload + 10);
            if (codec != companion::kAudioStreamCodecImaAdpcm8k ||
                total_bytes == 0 || total_bytes > companion::kMaxAudioStreamBytes) {
                send_ack(stream_id, 3, 0);  // too_large / unsupported
                return true;
            }
            const bool blocked =
                !ignore_quiet &&
                (beacon_audio_muted.load(std::memory_order_acquire) ||
                 beacon_quiet_hours.load(std::memory_order_acquire));
            if (blocked) {
                send_ack(stream_id, 1, 0);  // muted or quiet hours
                return true;
            }
            std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[total_bytes]);
            if (!buf) {
                send_ack(stream_id, 2, 0);  // out of memory / busy
                return true;
            }
            SemaphoreGuard guard(resource_mutex);
            audio_stream.Reset();
            audio_stream.active = true;
            audio_stream.session_id = session_id;
            audio_stream.stream_id = stream_id;
            audio_stream.volume = volume;
            audio_stream.ignore_quiet_hours = ignore_quiet;
            audio_stream.total_bytes = total_bytes;
            audio_stream.received_bytes = 0;
            audio_stream.expected_crc32 = crc;
            audio_stream.buffer = std::move(buf);
            send_ack(stream_id, 0, 0);
            return true;
        }
        if (frame.header.message_type == companion::kStreamAudioChunkMessageType) {
            if (frame.payload_size <= 6) return false;
            const uint16_t stream_id = read16(frame.payload);
            const uint32_t offset = read32(frame.payload + 2);
            const std::size_t chunk_len = frame.payload_size - 6;
            uint8_t status = 0;
            uint32_t received = 0;
            {
                SemaphoreGuard guard(resource_mutex);
                if (!audio_stream.active || audio_stream.session_id != session_id ||
                    audio_stream.stream_id != stream_id || !audio_stream.buffer) {
                    status = 5;  // no active stream
                } else if (offset != audio_stream.received_bytes ||
                           chunk_len > audio_stream.total_bytes - audio_stream.received_bytes) {
                    status = 6;  // out of order / overflow
                    received = audio_stream.received_bytes;
                } else {
                    std::memcpy(audio_stream.buffer.get() + offset,
                                frame.payload + 6, chunk_len);
                    audio_stream.received_bytes += static_cast<uint32_t>(chunk_len);
                    received = audio_stream.received_bytes;
                }
            }
            if ((frame.header.flags & companion::kAckRequested) != 0 || status != 0) {
                send_ack(stream_id, status, received);
            }
            return true;
        }
        if (frame.header.message_type == companion::kStreamAudioEndMessageType) {
            if (frame.payload_size != 6) return false;
            const uint16_t stream_id = read16(frame.payload);
            const uint32_t end_crc = read32(frame.payload + 2);
            uint8_t status = 0;
            uint32_t received = 0;
            {
                SemaphoreGuard guard(resource_mutex);
                if (!audio_stream.active || audio_stream.session_id != session_id ||
                    audio_stream.stream_id != stream_id || !audio_stream.buffer) {
                    status = 5;
                } else {
                    received = audio_stream.received_bytes;
                    const uint32_t computed_crc =
                        companion::Crc32(audio_stream.buffer.get(), received);
                    if (received != audio_stream.total_bytes ||
                        computed_crc != audio_stream.expected_crc32 ||
                        computed_crc != end_crc) {
                        status = 4;  // bad crc / length
                        audio_stream.Reset();
                    } else {
                        pending_audio_command = {};
                        pending_audio_command.kind =
                            ConnectivityService::AudioCommand::Kind::kPlayAdpcm;
                        pending_audio_command.volume = audio_stream.volume;
                        pending_audio_command.ignore_quiet_hours =
                            audio_stream.ignore_quiet_hours;
                        pending_audio_command.adpcm_data = std::move(audio_stream.buffer);
                        pending_audio_command.adpcm_size = received;
                        audio_stream.Reset();
                    }
                }
            }
            send_ack(stream_id, status, received);
            return true;
        }
        auto send_card_ack = [&](uint16_t stream_id, uint8_t status, uint32_t received) {
            uint8_t ack[7]{};
            ack[0] = static_cast<uint8_t>(stream_id & 0xffU);
            ack[1] = static_cast<uint8_t>((stream_id >> 8U) & 0xffU);
            ack[2] = status;
            ack[3] = static_cast<uint8_t>(received & 0xffU);
            ack[4] = static_cast<uint8_t>((received >> 8U) & 0xffU);
            ack[5] = static_cast<uint8_t>((received >> 16U) & 0xffU);
            ack[6] = static_cast<uint8_t>((received >> 24U) & 0xffU);
            SendSimpleReply(session_id, companion::MessageClass::kStream,
                            companion::kStreamCardAckMessageType,
                            frame.header.request_id, frame.header.sequence, ack, sizeof(ack));
        };
        if (frame.header.message_type == companion::kStreamCardBeginMessageType) {
            if (frame.payload_size != 22 || frame.payload[0] != 1) return false;
            const uint8_t codec = frame.payload[1];
            const uint8_t flags = frame.payload[2];
            const uint16_t stream_id = read16(frame.payload + 4);
            const uint16_t width = read16(frame.payload + 6);
            const uint16_t height = read16(frame.payload + 8);
            const uint32_t revision = read32(frame.payload + 10);
            const uint32_t total_bytes = read32(frame.payload + 14);
            const uint32_t crc = read32(frame.payload + 18);
            if ((flags & companion::kCardStreamFlagClear) != 0U) {
                SemaphoreGuard guard(resource_mutex);
                card_stream.Reset();
                pending_card_bitmap = {};
                pending_card_bitmap.valid = true;
                pending_card_bitmap.clear = true;
                pending_card_bitmap.revision = revision;
                last_sync_ms.store(MonotonicMilliseconds() | 1U, std::memory_order_release);
                send_card_ack(stream_id, 0, 0);
                NOTE4_LOGI(kTag, "card_bitmap_cleared", "rev=%lu",
                           static_cast<unsigned long>(revision));
                return true;
            }
            if (codec != companion::kCardStreamCodecPackBits1Bpp ||
                width != companion::kCardBitmapWidth ||
                height != companion::kCardBitmapHeight ||
                total_bytes == 0 || total_bytes > companion::kMaxCardStreamBytes) {
                send_card_ack(stream_id, 3, 0);
                return true;
            }
            std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[total_bytes]);
            if (!buf) {
                send_card_ack(stream_id, 2, 0);
                return true;
            }
            SemaphoreGuard guard(resource_mutex);
            card_stream.Reset();
            card_stream.active = true;
            card_stream.session_id = session_id;
            card_stream.stream_id = stream_id;
            card_stream.auto_focus = (flags & companion::kCardStreamFlagAutoFocus) != 0U;
            card_stream.revision = revision;
            card_stream.total_bytes = total_bytes;
            card_stream.received_bytes = 0;
            card_stream.expected_crc32 = crc;
            card_stream.buffer = std::move(buf);
            send_card_ack(stream_id, 0, 0);
            return true;
        }
        if (frame.header.message_type == companion::kStreamCardChunkMessageType) {
            if (frame.payload_size <= 6) return false;
            const uint16_t stream_id = read16(frame.payload);
            const uint32_t offset = read32(frame.payload + 2);
            const std::size_t chunk_len = frame.payload_size - 6;
            uint8_t status = 0;
            uint32_t received = 0;
            {
                SemaphoreGuard guard(resource_mutex);
                if (!card_stream.active || card_stream.session_id != session_id ||
                    card_stream.stream_id != stream_id || !card_stream.buffer) {
                    status = 5;
                } else if (offset != card_stream.received_bytes ||
                           chunk_len > card_stream.total_bytes - card_stream.received_bytes) {
                    status = 6;
                    received = card_stream.received_bytes;
                } else {
                    std::memcpy(card_stream.buffer.get() + offset,
                                frame.payload + 6, chunk_len);
                    card_stream.received_bytes += static_cast<uint32_t>(chunk_len);
                    received = card_stream.received_bytes;
                }
            }
            if ((frame.header.flags & companion::kAckRequested) != 0 || status != 0) {
                send_card_ack(stream_id, status, received);
            }
            return true;
        }
        if (frame.header.message_type == companion::kStreamCardEndMessageType) {
            if (frame.payload_size != 6) return false;
            const uint16_t stream_id = read16(frame.payload);
            const uint32_t end_crc = read32(frame.payload + 2);
            uint8_t status = 0;
            uint32_t received = 0;
            {
                SemaphoreGuard guard(resource_mutex);
                if (!card_stream.active || card_stream.session_id != session_id ||
                    card_stream.stream_id != stream_id || !card_stream.buffer) {
                    status = 5;
                } else {
                    received = card_stream.received_bytes;
                    const uint32_t computed_crc =
                        companion::Crc32(card_stream.buffer.get(), received);
                    if (received != card_stream.total_bytes ||
                        computed_crc != card_stream.expected_crc32 ||
                        computed_crc != end_crc) {
                        status = 4;
                        card_stream.Reset();
                    } else {
                        std::unique_ptr<uint8_t[]> decoded(
                            new (std::nothrow) uint8_t[companion::kCardBitmapBytes]);
                        std::size_t out_size = 0;
                        if (!decoded) {
                            status = 2;
                        } else if (!companion::DecodePackBitsRle(
                                       card_stream.buffer.get(), received,
                                       decoded.get(), companion::kCardBitmapBytes,
                                       &out_size) ||
                                   out_size != companion::kCardBitmapBytes) {
                            status = 4;
                        } else {
                            pending_card_bitmap = {};
                            pending_card_bitmap.valid = true;
                            pending_card_bitmap.clear = false;
                            pending_card_bitmap.auto_focus = card_stream.auto_focus;
                            pending_card_bitmap.revision = card_stream.revision;
                            pending_card_bitmap.pixels_1bpp = std::move(decoded);
                            pending_card_bitmap.size = out_size;
                            last_sync_ms.store(MonotonicMilliseconds() | 1U,
                                               std::memory_order_release);
                            NOTE4_LOGI(kTag, "card_bitmap_received",
                                       "rev=%lu rle=%lu bytes=%u",
                                       static_cast<unsigned long>(card_stream.revision),
                                       static_cast<unsigned long>(received),
                                       static_cast<unsigned>(out_size));
                        }
                        card_stream.Reset();
                    }
                }
            }
            send_card_ack(stream_id, status, received);
            return true;
        }
        return false;
    }

    bool ProcessSyncFrame(uint32_t session_id, const companion::FrameView& frame) {
        SemaphoreGuard guard(resource_mutex);
        bool consumed = false;
        ble.WithCurrentTransportSession(session_id, [&]() {
            if (peer_authorized.load() && peer_authorized_session_id.load() == session_id) {
                consumed = sync_session.Receive(frame);
            }
        });
        if (consumed) {
            last_sync_ms.store(MonotonicMilliseconds() | 1U, std::memory_order_release);
            RefreshBeaconStateLocked(false);
        }
        return consumed;
    }

    static void SessionTask(void* argument) {
        auto* self = static_cast<Impl*>(argument);
        uint32_t unbonded_session_id = 0;
        uint32_t unbonded_session_deadline_ms = 0;
        while (!self->stop_session_task.load()) {
            self->ProcessPendingCommands();
            // Clear expired button-sync high-frequency burst flag automatically.
            const uint32_t sync_deadline =
                self->button_sync_deadline_ms.load(std::memory_order_acquire);
            if (sync_deadline != 0 &&
                DeadlineReached(MonotonicMilliseconds(), sync_deadline)) {
                self->button_sync_deadline_ms.store(0, std::memory_order_release);
                self->RefreshBeaconState(false);
            }
            self->ble.ProcessAdvertiseRequest();
            self->PollNfcFieldAndOpenPairing();
            self->MaybeRefreshNfcEnrollment();

            BleSnapshot link = self->ble.Snapshot();
            if (link.session_id != self->protocol_session_id.load()) {
                self->protocol_session_id.store(link.session_id);
                self->protocol_negotiated_local.store(false);
                if (self->resource_mutex != nullptr) {
                    SemaphoreGuard guard(self->resource_mutex);
                    self->audio_stream.Reset();
                }
                self->ResourceSessionChanged();
            }
            self->ResetSessionPeerAuthorizedIfNeeded(link.session_id);
            self->PollResource(link);

            // Bound unauthenticated non-bonded hub connections so a stray
            // scanner cannot hold Note4's single BLE connection slot.
            uint32_t unbonded_wake_ms = UINT32_MAX;
            const bool unbonded_pending =
                link.session_id != 0 &&
                (link.state == BleState::kConnectedUnsecured ||
                 link.state == BleState::kTransportReady) &&
                !link.bonded && !link.local_pairing_active &&
                !self->IsSessionPeerAuthorized(link);
            if (unbonded_pending) {
                const uint32_t now_ms = MonotonicMilliseconds();
                if (unbonded_session_id != link.session_id) {
                    unbonded_session_id = link.session_id;
                    unbonded_session_deadline_ms = now_ms + kUnbondedHubSessionTimeoutMs;
                }
                if (DeadlineReached(now_ms, unbonded_session_deadline_ms)) {
                    NOTE4_LOGW(kTag, "hub_session_timeout", "session=%lu",
                               static_cast<unsigned long>(link.session_id));
                    self->ble.DisconnectSession(link.session_id);
                    unbonded_session_id = 0;
                } else {
                    unbonded_wake_ms = unbonded_session_deadline_ms - now_ms;
                }
            } else {
                unbonded_session_id = 0;
            }

            const uint32_t session_wake_ms = std::min(
                unbonded_wake_ms,
                std::min(self->NextSessionWakeMs(), self->NextResourceWakeMs()));

            if (link.state != BleState::kTransportReady) {
                self->protocol_negotiated_local.store(false);
                self->ble.WaitForSessionEvent(session_wake_ms);
                continue;
            }
            if (self->protocol_negotiated_local.load()) {
                ReceivedFrame received{};
                if (!self->ble.TakeReceivedFrame(&received)) {
                    self->ble.WaitForSessionEvent(std::min(
                        unbonded_wake_ms,
                        std::min(self->NextSessionWakeMs(),
                                 self->NextResourceWakeMs())));
                    continue;
                }
                const uint32_t received_session_id = received.session_id;
                link = self->ble.Snapshot();
                if (received_session_id != link.session_id ||
                    link.state != BleState::kTransportReady) {
                    self->ble.ReleaseReceivedFrame();
                    NOTE4_LOGW(kTag, "stale_frame_discarded", "session=%lu frame_session=%lu",
                               static_cast<unsigned long>(link.session_id),
                               static_cast<unsigned long>(received_session_id));
                    continue;
                }
                companion::FrameView frame{};
                const companion::ProtocolStatus decoded =
                    companion::DecodeFrame(
                        received.data, received.size,
                        companion::kProtocolMajor,
                        companion::kProtocolMinor, &frame);
                const bool consumed =
                    decoded == companion::ProtocolStatus::kOk &&
                    (self->ProcessSyncFrame(received_session_id, frame) ||
                     self->ProcessResourceResponse(received_session_id, frame) ||
                     self->ProcessAudioCommandFrame(received_session_id, frame) ||
                     self->ProcessAudioStreamFrame(received_session_id, frame));
                self->ble.ReleaseReceivedFrame();
                if (!consumed) {
                    NOTE4_LOGW(kTag, "protocol_frame_rejected",
                               "session=%lu reason=unexpected_message",
                               static_cast<unsigned long>(link.session_id));
                }
                continue;
            }
            ReceivedFrame received{};
            if (!self->ble.TakeReceivedFrame(&received)) {
                self->ble.WaitForSessionEvent(session_wake_ms);
                continue;
            }
            const uint32_t received_session_id = received.session_id;
            // Re-read the link after borrowing the frame. The first snapshot
            // may predate a disconnect/reconnect, and a proof from the old
            // session must not consume the bootstrap token.
            link = self->ble.Snapshot();
            if (received_session_id != link.session_id ||
                link.state != BleState::kTransportReady) {
                self->ble.ReleaseReceivedFrame();
                NOTE4_LOGW(kTag, "stale_frame_discarded", "session=%lu frame_session=%lu",
                           static_cast<unsigned long>(link.session_id),
                           static_cast<unsigned long>(received_session_id));
                continue;
            }
            companion::FrameView frame{};
            const companion::ProtocolStatus decoded = companion::DecodeFrame(
                received.data, received.size, companion::kProtocolMajor,
                companion::kProtocolMinor, &frame);
            const bool hello =
                decoded == companion::ProtocolStatus::kOk &&
                frame.header.message_class == companion::MessageClass::kControl &&
                frame.header.message_type ==
                    static_cast<uint16_t>(companion::ControlMessage::kHello) &&
                frame.header.flags == 0 && frame.header.request_id != 0 &&
                frame.header.sequence == 1;
            if (!hello) {
                self->ble.ReleaseReceivedFrame();
                NOTE4_LOGW(kTag, "protocol_frame_rejected", "session=%lu reason=expected_hello",
                           static_cast<unsigned long>(link.session_id));
                continue;
            }
            const uint32_t request_id = frame.header.request_id;
            const uint32_t sequence = frame.header.sequence;

            const Impl::HelloAckDecision decision =
                self->ProcessHelloPayload(received_session_id, link, frame);
            self->ble.ReleaseReceivedFrame();

            std::array<uint8_t, 4> status_value{};
            std::size_t status_size = 0;
            companion::EncodeHelloAckStatusValue(
                decision.status,
                decision.peer_authorized
                    ? companion::kHelloAckPeerAuthorizedFlag
                    : 0,
                decision.error_reason, status_value.data(),
                status_value.size(), &status_size);

            std::array<uint8_t, 8 + 4 + companion::kSyncCursorValueSize +
                                    4 + companion::kHelloAckTelemetryValueSize> payload{};
            companion::TlvWriter writer(payload.data(), payload.size());
            writer.Add(companion::kRequiredFieldBit | companion::kHelloAckStatusType,
                       status_value.data(), status_size);
            if (decision.status == companion::kHelloAckStatusOk && decision.peer_authorized) {
                std::array<uint8_t, companion::kSyncCursorValueSize> cursors{};
                std::size_t cursor_size = 0;
                {
                    SemaphoreGuard guard(self->resource_mutex);
                    companion::EncodeSyncCursors(self->sync_engine.Cursors(), cursors.data(), cursors.size(), &cursor_size);
                }
                writer.Add(companion::kRequiredFieldBit | companion::kHelloSyncCursorsType,
                           cursors.data(), cursor_size);
                const auto telemetry = self->BuildHelloAckTelemetry(link.mtu);
                std::array<uint8_t, companion::kHelloAckTelemetryValueSize> telemetry_buf{};
                if (companion::EncodeHelloAckTelemetry(telemetry, telemetry_buf.data())) {
                    // Optional (non-required) TLV: older peers safely ignore it.
                    writer.Add(companion::kHelloAckTelemetryType,
                               telemetry_buf.data(), telemetry_buf.size());
                }
            }
            std::array<uint8_t, companion::kFrameHeaderSize + payload.size()> response{};
            std::size_t response_size = 0;
            companion::FrameHeader header{};
            header.message_class = companion::MessageClass::kControl;
            header.flags = companion::kResponse;
            header.message_type = static_cast<uint16_t>(
                companion::ControlMessage::kHelloAck);
            header.request_id = request_id;
            header.sequence = sequence;
            if (companion::EncodeFrame(header, payload.data(), writer.Size(),
                                       response.data(), response.size(),
                                       &response_size) ==
                    companion::ProtocolStatus::kOk &&
                received_session_id == link.session_id &&
                self->ble.SendForSession(received_session_id, response.data(),
                                         response_size) ==
                    companion::LinkResult::kOk) {
                self->protocol_negotiated_local.store(decision.status == companion::kHelloAckStatusOk);
                if (decision.status == companion::kHelloAckStatusOk && decision.peer_authorized) {
                    self->button_sync_deadline_ms.store(0, std::memory_order_release);
                }
                if (decision.status == companion::kHelloAckStatusOk && decision.peer_authorized && decision.has_clock) {
                    SemaphoreGuard guard(self->resource_mutex);
                    self->ble.WithCurrentTransportSession(received_session_id, [&]() {
                        if (self->peer_authorized.load() && self->peer_authorized_session_id.load() == received_session_id) {
                            self->clock_mailbox.Offer(decision.clock, received_session_id, received.received_at_ms);
                            self->clock_sample_session_id = received_session_id;
                        }
                    });
                } else if (decision.status != companion::kHelloAckStatusOk && !link.bonded) {
                    unbonded_session_id = received_session_id;
                    unbonded_session_deadline_ms = MonotonicMilliseconds() + kUnbondedHubRejectedGraceMs;
                }
                NOTE4_LOGI(
                    kTag, "protocol_negotiated_local", "session=%lu request=%lu authorized=%d",
                    static_cast<unsigned long>(link.session_id),
                    static_cast<unsigned long>(request_id), decision.peer_authorized ? 1 : 0);
            } else {
                NOTE4_LOGW(kTag, "hello_ack_failed", "session=%lu",
                           static_cast<unsigned long>(link.session_id));
            }
        }
        if (self->resource_client != nullptr) {
            {
                SemaphoreGuard guard(self->resource_mutex);
                self->resource_conditions.power_state = companion::ProductPowerState::kShutdown;
                self->resource_client->Cancel(MonotonicMilliseconds());
            }
            while (true) {
                bool busy = false;
                {
                    SemaphoreGuard guard(self->resource_mutex);
                    self->resource_client->Poll(self->resource_conditions, MonotonicMilliseconds());
                    self->UpdateRadio(MonotonicMilliseconds());
                    busy = self->resource_client->WifiBusy();
                }
                if (!busy) break;
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        }
#if CONFIG_NOTE4_ENABLE_BOOK_TRANSFER
        if (self->book_share) {
            const auto started = MonotonicMilliseconds();
            do {
                bool stopped = false;
                {
                    SemaphoreGuard guard(self->resource_mutex);
                    stopped = self->book_share->transfer.Stop();
                    self->book_status = self->book_share->transfer.Snapshot();
                    self->UpdateRadio(MonotonicMilliseconds());
                }
                if (stopped) break;
                vTaskDelay(pdMS_TO_TICKS(20));
            } while (MonotonicMilliseconds() - started < 2000);
        }
#endif
        xSemaphoreGive(self->session_task_done);
        vTaskDelete(nullptr);
    }
};

}  // namespace note4::connectivity
