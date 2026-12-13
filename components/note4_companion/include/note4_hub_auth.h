#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "note4_companion_protocol.h"

namespace note4::companion {

constexpr std::size_t kHubHmacMessageSize = 40;
constexpr uint8_t kN4HabBeaconVersion = 1;
constexpr uint8_t kN4HabBeaconVersionV2 = 2;
constexpr std::size_t kN4HabBeaconServiceDataSize = 2 + kN4HabBeaconSize;
constexpr std::size_t kN4HabBeaconV2ServiceDataSize = 2 + kN4HabBeaconV2Size;

constexpr uint8_t kBeaconFlagUnpaired = 1U << 0;
constexpr uint8_t kBeaconFlagClockInvalid = 1U << 1;
constexpr uint8_t kBeaconFlagExternalPower = 1U << 2;
constexpr uint8_t kBeaconFlagLowBattRecovery = 1U << 3;
constexpr uint8_t kBeaconFlagHubPskProvisioned = 1U << 4;
constexpr uint8_t kBeaconFlagCharging = 1U << 5;
constexpr uint8_t kBeaconFlagChargeFull = 1U << 6;
constexpr uint8_t kBeaconFlagButtonSync = 1U << 7;

constexpr int16_t kBeaconPanelTempUnknown = -32768;
constexpr uint8_t kBeaconCardMask = 0x07U;
constexpr uint8_t kBeaconStateFlagAudioMuted = 1U << 3;
constexpr uint8_t kBeaconStateFlagTimerActive = 1U << 4;

struct N4HabBeacon {
    uint8_t version = kN4HabBeaconVersion;
    uint8_t status_flags = 0;
    uint8_t battery_pct = 255;
    uint8_t todo_rev_lo = 0;
    uint8_t weather_rev_lo = 0;
    uint8_t reserved = 0;  // v2: alert_rev_lo
    uint32_t boot_nonce = 0;
    // N4-HAB v2 passive telemetry fields (bytes 10..17 when version == 2):
    uint16_t battery_mv = 0;
    int16_t panel_temp_deci_c = kBeaconPanelTempUnknown;
    uint8_t epd_refresh_cnt_lo = 0;
    uint8_t wake_cnt_lo = 0;
    uint8_t ui_state_flags = 0;  // bits 0..2: card, bit 3: audio_muted, bit 4: timer_active
    uint8_t pill_rev_lo = 0;     // 0x0105 status pill/timer revision low byte
};

// Piggybacked HelloAck telemetry TLV (type = 7, 36 bytes LE).
constexpr uint8_t kTelemetryTlvVersion = 1;
constexpr uint8_t kTelemetryFlagExternal = 1U << 0;
constexpr uint8_t kTelemetryFlagCharging = 1U << 1;
constexpr uint8_t kTelemetryFlagChargeFull = 1U << 2;
constexpr uint8_t kTelemetryFlagChargeFault = 1U << 3;
constexpr uint8_t kTelemetryFlagAudioMuted = 1U << 4;
constexpr uint8_t kTelemetryFlagQuietHours = 1U << 5;

struct HelloAckTelemetry {
    uint8_t version = kTelemetryTlvVersion;
    uint8_t last_wake_reason = 0;
    uint16_t battery_mv = 0;
    int16_t panel_temp_deci_c = kBeaconPanelTempUnknown;
    uint8_t battery_pct = 255;
    uint8_t power_flags = 0;
    uint32_t wake_count = 0;
    uint32_t active_ms_total = 0;
    uint32_t ble_conn_ms_total = 0;
    uint32_t epd_energy_mj_total = 0;
    uint16_t epd_full_count = 0;
    uint16_t epd_partial_count = 0;
    uint32_t audio_pa_ms_total = 0;
    uint16_t free_heap_kb = 0;
    uint16_t ble_mtu = 23;
};

inline void SecureZero(void* data, std::size_t size) {
    if (data == nullptr || size == 0) return;
    volatile uint8_t* bytes = static_cast<volatile uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = 0;
    }
}

inline bool ConstantTimeEqualBytes(const uint8_t* first, const uint8_t* second,
                                   std::size_t size) {
    if (first == nullptr || second == nullptr) return false;
    volatile uint8_t diff = 0;
    for (std::size_t i = 0; i < size; ++i) {
        diff = static_cast<uint8_t>(diff | static_cast<uint8_t>(first[i] ^ second[i]));
    }
    return diff == 0;
}

inline bool IsAllZeroKey(const uint8_t* data, std::size_t size) {
    if (data == nullptr || size == 0) return true;
    uint8_t acc = 0;
    for (std::size_t i = 0; i < size; ++i) {
        acc |= data[i];
    }
    return acc == 0;
}

// Reverses a 6-byte little-endian NimBLE address into canonical display order
// (big-endian, e.g. 44:B1:76:AF:F2:42 -> {0x44, 0xB1, 0x76, 0xAF, 0xF2, 0x42}).
inline void ReverseMacBytes(const uint8_t nimble_le[6], uint8_t canonical_be[6]) {
    if (nimble_le == nullptr || canonical_be == nullptr) return;
    uint8_t tmp[6]{};
    for (std::size_t i = 0; i < 6; ++i) {
        tmp[i] = nimble_le[5 - i];
    }
    std::memcpy(canonical_be, tmp, sizeof(tmp));
}

namespace hub_auth_detail {

constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
    0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
    0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
    0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
    0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
    0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

inline uint32_t RotR32(uint32_t value, unsigned bits) {
    return (value >> bits) | (value << (32U - bits));
}

inline uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24U) |
           (static_cast<uint32_t>(p[1]) << 16U) |
           (static_cast<uint32_t>(p[2]) << 8U) |
           static_cast<uint32_t>(p[3]);
}

inline void WriteBe32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>((value >> 24U) & 0xffU);
    p[1] = static_cast<uint8_t>((value >> 16U) & 0xffU);
    p[2] = static_cast<uint8_t>((value >> 8U) & 0xffU);
    p[3] = static_cast<uint8_t>(value & 0xffU);
}

inline void WriteLe32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0xffU);
    p[1] = static_cast<uint8_t>((value >> 8U) & 0xffU);
    p[2] = static_cast<uint8_t>((value >> 16U) & 0xffU);
    p[3] = static_cast<uint8_t>((value >> 24U) & 0xffU);
}

inline uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}

inline void WriteLe64(uint8_t* p, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((value >> (8U * i)) & 0xffU);
    }
}

inline int HexNibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

}  // namespace hub_auth_detail

class Sha256 {
public:
    static constexpr std::size_t kBlockSize = 64;
    static constexpr std::size_t kDigestSize = 32;

    Sha256() { Reset(); }
    ~Sha256() { Clear(); }

    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void Reset() {
        state_ = {
            0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
            0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
        };
        total_bytes_ = 0;
        buffer_len_ = 0;
        buffer_.fill(0);
    }

    void Update(const uint8_t* data, std::size_t size) {
        if (data == nullptr || size == 0) return;
        total_bytes_ += size;
        std::size_t offset = 0;
        if (buffer_len_ != 0) {
            const std::size_t fill = kBlockSize - buffer_len_;
            const std::size_t take = size < fill ? size : fill;
            std::memcpy(buffer_.data() + buffer_len_, data, take);
            buffer_len_ += take;
            offset += take;
            if (buffer_len_ == kBlockSize) {
                Compress(buffer_.data());
                buffer_len_ = 0;
            }
        }
        while (offset + kBlockSize <= size) {
            Compress(data + offset);
            offset += kBlockSize;
        }
        if (offset < size) {
            buffer_len_ = size - offset;
            std::memcpy(buffer_.data(), data + offset, buffer_len_);
        }
    }

    void Finalize(uint8_t digest[kDigestSize]) {
        const uint64_t total_bits = total_bytes_ * 8ULL;
        buffer_[buffer_len_++] = 0x80U;
        if (buffer_len_ > kBlockSize - 8) {
            while (buffer_len_ < kBlockSize) {
                buffer_[buffer_len_++] = 0;
            }
            Compress(buffer_.data());
            buffer_len_ = 0;
        }
        while (buffer_len_ < kBlockSize - 8) {
            buffer_[buffer_len_++] = 0;
        }
        hub_auth_detail::WriteBe32(buffer_.data() + 56,
                                   static_cast<uint32_t>(total_bits >> 32U));
        hub_auth_detail::WriteBe32(buffer_.data() + 60,
                                   static_cast<uint32_t>(total_bits & 0xffffffffU));
        Compress(buffer_.data());
        for (std::size_t i = 0; i < 8; ++i) {
            hub_auth_detail::WriteBe32(digest + i * 4, state_[i]);
        }
        Clear();
    }

private:
    void Clear() {
        SecureZero(state_.data(), state_.size() * sizeof(uint32_t));
        SecureZero(buffer_.data(), buffer_.size());
        total_bytes_ = 0;
        buffer_len_ = 0;
    }

    void Compress(const uint8_t block[kBlockSize]) {
        std::array<uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = hub_auth_detail::ReadBe32(block + i * 4);
        }
        for (std::size_t i = 16; i < 64; ++i) {
            const uint32_t s0 = hub_auth_detail::RotR32(w[i - 15], 7) ^
                                hub_auth_detail::RotR32(w[i - 15], 18) ^
                                (w[i - 15] >> 3U);
            const uint32_t s1 = hub_auth_detail::RotR32(w[i - 2], 17) ^
                                hub_auth_detail::RotR32(w[i - 2], 19) ^
                                (w[i - 2] >> 10U);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state_[0];
        uint32_t b = state_[1];
        uint32_t c = state_[2];
        uint32_t d = state_[3];
        uint32_t e = state_[4];
        uint32_t f = state_[5];
        uint32_t g = state_[6];
        uint32_t h = state_[7];

        for (std::size_t i = 0; i < 64; ++i) {
            const uint32_t S1 = hub_auth_detail::RotR32(e, 6) ^
                                hub_auth_detail::RotR32(e, 11) ^
                                hub_auth_detail::RotR32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + S1 + ch + hub_auth_detail::kSha256K[i] + w[i];
            const uint32_t S0 = hub_auth_detail::RotR32(a, 2) ^
                                hub_auth_detail::RotR32(a, 13) ^
                                hub_auth_detail::RotR32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
        SecureZero(w.data(), w.size() * sizeof(uint32_t));
    }

    std::array<uint32_t, 8> state_{};
    std::array<uint8_t, kBlockSize> buffer_{};
    uint64_t total_bytes_ = 0;
    std::size_t buffer_len_ = 0;
};

inline void Sha256Digest(const uint8_t* data, std::size_t size,
                         uint8_t digest[Sha256::kDigestSize]) {
    Sha256 ctx;
    ctx.Update(data, size);
    ctx.Finalize(digest);
}

inline void HmacSha256(const uint8_t* key, std::size_t key_size,
                       const uint8_t* message, std::size_t message_size,
                       uint8_t out_tag[kHubHmacTagSize]) {
    std::array<uint8_t, Sha256::kBlockSize> key_block{};
    if (key != nullptr && key_size > Sha256::kBlockSize) {
        Sha256Digest(key, key_size, key_block.data());
    } else if (key != nullptr && key_size > 0) {
        std::memcpy(key_block.data(), key, key_size);
    }

    std::array<uint8_t, Sha256::kBlockSize> ipad{};
    std::array<uint8_t, Sha256::kBlockSize> opad{};
    for (std::size_t i = 0; i < Sha256::kBlockSize; ++i) {
        ipad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36U);
        opad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5cU);
    }

    std::array<uint8_t, Sha256::kDigestSize> inner{};
    {
        Sha256 inner_ctx;
        inner_ctx.Update(ipad.data(), ipad.size());
        inner_ctx.Update(message, message_size);
        inner_ctx.Finalize(inner.data());
    }
    {
        Sha256 outer_ctx;
        outer_ctx.Update(opad.data(), opad.size());
        outer_ctx.Update(inner.data(), inner.size());
        outer_ctx.Finalize(out_tag);
    }

    SecureZero(key_block.data(), key_block.size());
    SecureZero(ipad.data(), ipad.size());
    SecureZero(opad.data(), opad.size());
    SecureZero(inner.data(), inner.size());
}

// Constructs the normative 40-byte N4-HAB v1 HMAC input M:
//   M[0..5]   = "N4HAB1"
//   M[6..11]  = Note4 BLE MAC in canonical big-endian display order
//   M[12..15] = boot_nonce (uint32 LE)
//   M[16..31] = companion_id (16 bytes)
//   M[32..39] = unix_milliseconds (int64 LE)
inline bool BuildHubHmacMessage(const uint8_t mac_be[6],
                                uint32_t boot_nonce,
                                const uint8_t companion_id[16],
                                int64_t unix_milliseconds,
                                uint8_t out_message[kHubHmacMessageSize]) {
    if (mac_be == nullptr || companion_id == nullptr || out_message == nullptr) {
        return false;
    }
    static constexpr uint8_t kDomain[6] = {'N', '4', 'H', 'A', 'B', '1'};
    std::memcpy(out_message, kDomain, 6);
    std::memcpy(out_message + 6, mac_be, 6);
    hub_auth_detail::WriteLe32(out_message + 12, boot_nonce);
    std::memcpy(out_message + 16, companion_id, 16);
    hub_auth_detail::WriteLe64(out_message + 32, static_cast<uint64_t>(unix_milliseconds));
    return true;
}

inline bool ComputeHubHmac(const uint8_t hub_psk[kHubPskSize],
                           const uint8_t mac_be[6],
                           uint32_t boot_nonce,
                           const uint8_t companion_id[16],
                           int64_t unix_milliseconds,
                           uint8_t out_tag[kHubHmacTagSize]) {
    if (hub_psk == nullptr || out_tag == nullptr || boot_nonce == 0 ||
        IsAllZeroKey(hub_psk, kHubPskSize) ||
        IsAllZeroKey(companion_id, 16)) {
        return false;
    }
    std::array<uint8_t, kHubHmacMessageSize> message{};
    if (!BuildHubHmacMessage(mac_be, boot_nonce, companion_id,
                             unix_milliseconds, message.data())) {
        return false;
    }
    HmacSha256(hub_psk, kHubPskSize, message.data(), message.size(), out_tag);
    SecureZero(message.data(), message.size());
    return true;
}

inline bool VerifyHubHmac(const uint8_t hub_psk[kHubPskSize],
                          const uint8_t mac_be[6],
                          uint32_t boot_nonce,
                          const uint8_t companion_id[16],
                          int64_t unix_milliseconds,
                          const uint8_t expected_tag[kHubHmacTagSize]) {
    if (expected_tag == nullptr) return false;
    std::array<uint8_t, kHubHmacTagSize> computed{};
    const bool ok =
        ComputeHubHmac(hub_psk, mac_be, boot_nonce, companion_id,
                       unix_milliseconds, computed.data()) &&
        ConstantTimeEqualBytes(computed.data(), expected_tag, kHubHmacTagSize);
    SecureZero(computed.data(), computed.size());
    return ok;
}

inline bool ParseHexHubPsk(const char* hex, uint8_t out_psk[kHubPskSize]) {
    if (hex == nullptr || out_psk == nullptr) return false;
    SecureZero(out_psk, kHubPskSize);
    if (std::strlen(hex) != kHubPskSize * 2) return false;
    for (std::size_t i = 0; i < kHubPskSize; ++i) {
        const int hi = hub_auth_detail::HexNibble(hex[i * 2]);
        const int lo = hub_auth_detail::HexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            SecureZero(out_psk, kHubPskSize);
            return false;
        }
        out_psk[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    if (IsAllZeroKey(out_psk, kHubPskSize)) {
        SecureZero(out_psk, kHubPskSize);
        return false;
    }
    return true;
}

inline bool EncodeN4HabBeacon(const N4HabBeacon& beacon,
                              uint8_t out[kN4HabBeaconSize]) {
    if (out == nullptr || beacon.version != kN4HabBeaconVersion) return false;
    out[0] = beacon.version;
    out[1] = beacon.status_flags;
    out[2] = beacon.battery_pct <= 100 ? beacon.battery_pct : 255;
    out[3] = beacon.todo_rev_lo;
    out[4] = beacon.weather_rev_lo;
    out[5] = 0;
    hub_auth_detail::WriteLe32(out + 6, beacon.boot_nonce);
    return true;
}

// Encodes NimBLE 16-bit Service Data value: 2-byte UUID (0xFC4E LE) + 10-byte beacon.
inline bool EncodeN4HabBeaconServiceData(
    const N4HabBeacon& beacon, uint8_t out[kN4HabBeaconServiceDataSize]) {
    if (out == nullptr) return false;
    out[0] = static_cast<uint8_t>(kN4HabBeaconServiceUuid & 0xffU);
    out[1] = static_cast<uint8_t>((kN4HabBeaconServiceUuid >> 8U) & 0xffU);
    return EncodeN4HabBeacon(beacon, out + 2);
}

inline bool DecodeN4HabBeacon(const uint8_t* data, std::size_t size,
                              N4HabBeacon* out) {
    if (data == nullptr || out == nullptr) return false;
    if (size == kN4HabBeaconSize && data[0] == kN4HabBeaconVersion) {
        N4HabBeacon decoded{};
        decoded.version = data[0];
        decoded.status_flags = data[1];
        decoded.battery_pct = data[2];
        decoded.todo_rev_lo = data[3];
        decoded.weather_rev_lo = data[4];
        decoded.reserved = data[5];
        decoded.boot_nonce = hub_auth_detail::ReadLe32(data + 6);
        *out = decoded;
        return true;
    }
    if (size == kN4HabBeaconV2Size && data[0] == kN4HabBeaconVersionV2) {
        N4HabBeacon decoded{};
        decoded.version = data[0];
        decoded.status_flags = data[1];
        decoded.battery_pct = data[2];
        decoded.todo_rev_lo = data[3];
        decoded.weather_rev_lo = data[4];
        decoded.reserved = data[5];  // alert_rev_lo
        decoded.boot_nonce = hub_auth_detail::ReadLe32(data + 6);
        decoded.battery_mv = static_cast<uint16_t>(
            static_cast<uint16_t>(data[10]) | (static_cast<uint16_t>(data[11]) << 8U));
        const uint16_t raw_temp = static_cast<uint16_t>(
            static_cast<uint16_t>(data[12]) | (static_cast<uint16_t>(data[13]) << 8U));
        decoded.panel_temp_deci_c = static_cast<int16_t>(raw_temp);
        decoded.epd_refresh_cnt_lo = data[14];
        decoded.wake_cnt_lo = data[15];
        decoded.ui_state_flags = data[16];
        decoded.pill_rev_lo = data[17];
        *out = decoded;
        return true;
    }
    return false;
}

inline bool EncodeN4HabBeaconV2(const N4HabBeacon& beacon,
                                uint8_t out[kN4HabBeaconV2Size]) {
    if (out == nullptr) return false;
    out[0] = kN4HabBeaconVersionV2;
    out[1] = beacon.status_flags;
    out[2] = beacon.battery_pct <= 100 ? beacon.battery_pct : 255;
    out[3] = beacon.todo_rev_lo;
    out[4] = beacon.weather_rev_lo;
    out[5] = beacon.reserved;  // alert_rev_lo
    hub_auth_detail::WriteLe32(out + 6, beacon.boot_nonce);
    out[10] = static_cast<uint8_t>(beacon.battery_mv & 0xffU);
    out[11] = static_cast<uint8_t>((beacon.battery_mv >> 8U) & 0xffU);
    const uint16_t raw_temp = static_cast<uint16_t>(beacon.panel_temp_deci_c);
    out[12] = static_cast<uint8_t>(raw_temp & 0xffU);
    out[13] = static_cast<uint8_t>((raw_temp >> 8U) & 0xffU);
    out[14] = beacon.epd_refresh_cnt_lo;
    out[15] = beacon.wake_cnt_lo;
    out[16] = beacon.ui_state_flags;
    out[17] = beacon.pill_rev_lo;
    return true;
}

// Encodes NimBLE 16-bit Service Data value: 2-byte UUID (0xFC4E LE) + 18-byte v2 beacon.
inline bool EncodeN4HabBeaconV2ServiceData(
    const N4HabBeacon& beacon, uint8_t out[kN4HabBeaconV2ServiceDataSize]) {
    if (out == nullptr) return false;
    out[0] = static_cast<uint8_t>(kN4HabBeaconServiceUuid & 0xffU);
    out[1] = static_cast<uint8_t>((kN4HabBeaconServiceUuid >> 8U) & 0xffU);
    return EncodeN4HabBeaconV2(beacon, out + 2);
}

inline bool EncodeHelloAckTelemetry(
    const HelloAckTelemetry& t, uint8_t out[kHelloAckTelemetryValueSize]) {
    if (out == nullptr) return false;
    const auto write16 = [](uint8_t* p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v & 0xffU);
        p[1] = static_cast<uint8_t>((v >> 8U) & 0xffU);
    };
    out[0] = t.version;
    out[1] = t.last_wake_reason;
    write16(out + 2, t.battery_mv);
    write16(out + 4, static_cast<uint16_t>(t.panel_temp_deci_c));
    out[6] = t.battery_pct <= 100 ? t.battery_pct : 255;
    out[7] = t.power_flags;
    hub_auth_detail::WriteLe32(out + 8, t.wake_count);
    hub_auth_detail::WriteLe32(out + 12, t.active_ms_total);
    hub_auth_detail::WriteLe32(out + 16, t.ble_conn_ms_total);
    hub_auth_detail::WriteLe32(out + 20, t.epd_energy_mj_total);
    write16(out + 24, t.epd_full_count);
    write16(out + 26, t.epd_partial_count);
    hub_auth_detail::WriteLe32(out + 28, t.audio_pa_ms_total);
    write16(out + 32, t.free_heap_kb);
    write16(out + 34, t.ble_mtu);
    return true;
}

inline bool DecodeHelloAckTelemetry(const uint8_t* data, std::size_t size,
                                    HelloAckTelemetry* out) {
    if (data == nullptr || out == nullptr || size != kHelloAckTelemetryValueSize) {
        return false;
    }
    if (data[0] != kTelemetryTlvVersion) return false;
    const auto read16 = [](const uint8_t* p) -> uint16_t {
        return static_cast<uint16_t>(
            static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U));
    };
    HelloAckTelemetry t{};
    t.version = data[0];
    t.last_wake_reason = data[1];
    t.battery_mv = read16(data + 2);
    t.panel_temp_deci_c = static_cast<int16_t>(read16(data + 4));
    t.battery_pct = data[6];
    t.power_flags = data[7];
    t.wake_count = hub_auth_detail::ReadLe32(data + 8);
    t.active_ms_total = hub_auth_detail::ReadLe32(data + 12);
    t.ble_conn_ms_total = hub_auth_detail::ReadLe32(data + 16);
    t.epd_energy_mj_total = hub_auth_detail::ReadLe32(data + 20);
    t.epd_full_count = read16(data + 24);
    t.epd_partial_count = read16(data + 26);
    t.audio_pa_ms_total = hub_auth_detail::ReadLe32(data + 28);
    t.free_heap_kb = read16(data + 32);
    t.ble_mtu = read16(data + 34);
    *out = t;
    return true;
}

}  // namespace note4::companion
