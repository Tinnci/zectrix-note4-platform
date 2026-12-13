#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "note4_connectivity_policy.h"
#include "note4_hub_auth.h"

namespace note4::connectivity {

enum class BleState : uint8_t {
    kStopped = 0,
    kIdle,
    kAdvertising,
    kPairing,
    kConnectedUnsecured,
    kConnectedSecured,
    kTransportReady,
    kFault,
};

struct ReceivedFrame {
    const uint8_t* data = nullptr;
    std::size_t size = 0;
    uint32_t session_id = 0;
    uint64_t received_at_ms = 0;
};

struct BleSnapshot {
    BleState state = BleState::kStopped;
    uint32_t session_id = 0;
    bool local_pairing_active = false;
    bool encrypted = false;
    bool authenticated = false;
    bool bonded = false;
    bool notifications_enabled = false;
    // A frame is in flight or a complete received frame awaits consumption.
    bool data_active = false;
    uint16_t mtu = 23;
};

class BleLink final : public companion::ConnectivityLink {
public:
    // The implementation type is declared for the C callback bridge only.
    // Its definition and all NimBLE types remain private to the .cc file.
    struct Impl;

    BleLink();
    ~BleLink() override;

    BleLink(const BleLink&) = delete;
    BleLink& operator=(const BleLink&) = delete;

    companion::LinkResult Initialize();
    // Dedicated non-connectable mode; callers stop it after a bounded burst.
    companion::LinkResult InitializeTelemetry(uint8_t percent, uint16_t millivolts, bool charging);

    // Initialize starts slow, non-pairable advertising so an existing bonded
    // peer can reconnect. Start temporarily replaces it with a time-bounded,
    // locally authorized pairing window for one new peer.
    companion::LinkResult Start() override;
    // Opens a time-bounded pairing window with the supplied duration.
    companion::LinkResult Start(uint32_t pairing_window_ms);
    companion::LinkResult Send(const uint8_t* frame,
                               std::size_t frame_size) override;
    companion::LinkResult SendForSession(uint32_t expected_session_id,
                                         const uint8_t* frame,
                                         std::size_t frame_size);
    void Stop() override;
    companion::LinkStatus Status() const override;

    BleState State() const;
    BleSnapshot Snapshot() const;
    bool TrySnapshot(BleSnapshot* snapshot) const;
    bool TakePairingPasskey(uint32_t* passkey);
    // Wait for a link-state change or a complete received frame. Events can
    // coalesce; callers must inspect the current state and drain available
    // frames after each wake.
    bool WaitForSessionEvent(uint32_t timeout_ms);
    void WakeSessionWaiter();
    bool TakeReceivedFrame(ReceivedFrame* frame);
    void ReleaseReceivedFrame();
    companion::LinkResult ClearBonds();
    void DisconnectSession(uint32_t expected_session_id);
    // Drains any deferred advertising intent posted by GAP callbacks. Call
    // from the session owner task, not from a NimBLE host callback.
    void ProcessAdvertiseRequest();
    // Runs action while holding the link lock, only when expected_session_id
    // is still the current transport-ready session. Returns false when the
    // session changed or is not ready; action is not invoked in that case.
    bool WithCurrentTransportSession(uint32_t expected_session_id,
                                     const std::function<void()>& action);

    // N4-HAB v1 hub-auth and 0xFC4E status beacon controls.
    void SetHubAuthEnabled(bool enabled);
    void SetBeaconPayload(const companion::N4HabBeacon& beacon,
                          bool rotate_nonce = false);
    uint32_t ActiveBootNonce() const;
    bool CopyOwnMacBe(std::array<uint8_t, 6>* mac_be) const;
    // Atomically checks and consumes active_boot_nonce inside the link lock
    // while expected_session_id is still transport-ready, then runs action.
    bool ConsumeBootNonceInTransportSession(
        uint32_t expected_session_id, uint32_t expected_nonce,
        const std::function<void()>& action);
    void InvalidateBootNonceForSession(uint32_t expected_session_id);

private:
    bool ReadSnapshot(BleSnapshot* snapshot, bool wait) const;
    Impl* impl_ = nullptr;
};

}  // namespace note4::connectivity
