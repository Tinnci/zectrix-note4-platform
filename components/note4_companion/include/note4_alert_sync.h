#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace note4::companion {

constexpr uint16_t kAlertSyncKey = 0x0104;
constexpr uint8_t kAlertWireVersion = 1;
constexpr std::size_t kAlertHeaderBytes = 14;
constexpr std::size_t kMaxAlertTitleBytes = 36;
constexpr std::size_t kMaxAlertBodyBytes = 72;
constexpr std::size_t kMaxAlertPayloadBytes =
    kAlertHeaderBytes + kMaxAlertTitleBytes + kMaxAlertBodyBytes;

constexpr uint8_t kAlertFlagAutoFocus = 1u << 0;

constexpr uint8_t kAlertSeverityNone = 0;
constexpr uint8_t kAlertSeverityInfo = 1;
constexpr uint8_t kAlertSeverityAdvisory = 2;
constexpr uint8_t kAlertSeverityStorm = 3;
constexpr uint8_t kAlertMaxSeverity = kAlertSeverityStorm;

struct AlertSnapshot {
    uint8_t severity = kAlertSeverityNone;  // 0=none, 1=info, 2=advisory, 3=storm
    uint8_t wmo_code = 0;
    bool auto_focus = false;
    uint32_t issued_at = 0;
    uint32_t expires_at = 0;  // 0 = no expiry
    std::array<char, kMaxAlertTitleBytes + 1> title{};
    std::array<char, kMaxAlertBodyBytes + 1> body{};

    bool Active(int64_t now) const {
        if (severity == kAlertSeverityNone || severity > kAlertMaxSeverity) return false;
        if (issued_at == 0) return false;
        if (now < static_cast<int64_t>(issued_at) - 300) return false;
        if (expires_at != 0 && now >= static_cast<int64_t>(expires_at)) return false;
        return true;
    }

    bool ShouldAutoFocus(int64_t now) const {
        return auto_focus && Active(now);
    }
};

namespace alert_detail {

inline constexpr bool IsValidAlertWmoCode(uint8_t code) {
    constexpr uint8_t kValidCodes[] = {
        0, 1, 2, 3, 45, 48, 51, 53, 55, 56, 57, 61, 63, 65,
        66, 67, 71, 73, 75, 77, 80, 81, 82, 85, 86, 95, 96, 99,
    };
    for (const uint8_t valid : kValidCodes) {
        if (code == valid) return true;
    }
    return false;
}

inline bool IsValidAlertUtf8(const uint8_t* data, std::size_t size, bool allow_newline) {
    if (size == 0) return true;
    if (!data) return false;
    for (std::size_t i = 0; i < size; ++i) {
        const uint8_t c = data[i];
        if (allow_newline && c == 0x0AU) continue;
        if (c < 32U || c == 127U) return false;
        if (c < 128U) continue;
        const unsigned extra =
            c >= 0xc2U && c <= 0xdfU ? 1U :
            c >= 0xe0U && c <= 0xefU ? 2U :
            c >= 0xf0U && c <= 0xf4U ? 3U : 0U;
        if (!extra || extra >= size - i) return false;
        uint32_t cp = c & (extra == 1U ? 31U : extra == 2U ? 15U : 7U);
        for (unsigned n = 0; n < extra; ++n) {
            if ((data[++i] & 0xc0U) != 0x80U) return false;
            cp = (cp << 6) | (data[i] & 63U);
        }
        if (cp < (extra == 1U ? 0x80U : extra == 2U ? 0x800U : 0x10000U) ||
            cp > 0x10ffffU || (cp >= 0xd800U && cp <= 0xdfffU)) {
            return false;
        }
    }
    return true;
}

inline uint32_t ReadAlertU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void WriteAlertU32Le(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0xffU);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xffU);
    p[2] = static_cast<uint8_t>((value >> 16) & 0xffU);
    p[3] = static_cast<uint8_t>((value >> 24) & 0xffU);
}

}  // namespace alert_detail

inline bool EncodeAlertSnapshot(const AlertSnapshot& input, uint8_t* output,
                                std::size_t capacity, std::size_t* out_size) {
    if (!output || !out_size || capacity < kAlertHeaderBytes) return false;
    if (input.severity > kAlertMaxSeverity) return false;
    if (!alert_detail::IsValidAlertWmoCode(input.wmo_code)) return false;
    if (input.expires_at != 0 && input.expires_at <= input.issued_at) return false;

    std::size_t title_len = 0;
    while (title_len < input.title.size() && input.title[title_len] != '\0') ++title_len;
    if (title_len > kMaxAlertTitleBytes) return false;

    std::size_t body_len = 0;
    while (body_len < input.body.size() && input.body[body_len] != '\0') ++body_len;
    if (body_len > kMaxAlertBodyBytes) return false;

    const auto* title_bytes = reinterpret_cast<const uint8_t*>(input.title.data());
    const auto* body_bytes = reinterpret_cast<const uint8_t*>(input.body.data());
    if (!alert_detail::IsValidAlertUtf8(title_bytes, title_len, false)) return false;
    if (!alert_detail::IsValidAlertUtf8(body_bytes, body_len, true)) return false;

    const std::size_t total = kAlertHeaderBytes + title_len + body_len;
    if (total > capacity || total > kMaxAlertPayloadBytes) return false;

    output[0] = kAlertWireVersion;
    output[1] = input.severity;
    output[2] = input.wmo_code;
    output[3] = input.auto_focus ? kAlertFlagAutoFocus : 0U;
    alert_detail::WriteAlertU32Le(output + 4, input.issued_at);
    alert_detail::WriteAlertU32Le(output + 8, input.expires_at);
    output[12] = static_cast<uint8_t>(title_len);
    output[13] = static_cast<uint8_t>(body_len);
    if (title_len > 0) std::memcpy(output + kAlertHeaderBytes, title_bytes, title_len);
    if (body_len > 0) std::memcpy(output + kAlertHeaderBytes + title_len, body_bytes, body_len);
    *out_size = total;
    return true;
}

inline bool DecodeAlertSnapshot(const uint8_t* data, std::size_t size, AlertSnapshot* output) {
    if (!data || !output || size < kAlertHeaderBytes || size > kMaxAlertPayloadBytes) return false;
    if (data[0] != kAlertWireVersion) return false;
    if (data[1] > kAlertMaxSeverity) return false;
    if (!alert_detail::IsValidAlertWmoCode(data[2])) return false;
    if ((data[3] & static_cast<uint8_t>(~kAlertFlagAutoFocus)) != 0) return false;

    const uint32_t issued_at = alert_detail::ReadAlertU32Le(data + 4);
    const uint32_t expires_at = alert_detail::ReadAlertU32Le(data + 8);
    if (expires_at != 0 && expires_at <= issued_at) return false;

    const std::size_t title_len = data[12];
    const std::size_t body_len = data[13];
    if (title_len > kMaxAlertTitleBytes || body_len > kMaxAlertBodyBytes) return false;
    if (size != kAlertHeaderBytes + title_len + body_len) return false;

    const uint8_t* title_ptr = data + kAlertHeaderBytes;
    const uint8_t* body_ptr = title_ptr + title_len;
    if (!alert_detail::IsValidAlertUtf8(title_ptr, title_len, false)) return false;
    if (!alert_detail::IsValidAlertUtf8(body_ptr, body_len, true)) return false;

    AlertSnapshot value;
    value.severity = data[1];
    value.wmo_code = data[2];
    value.auto_focus = (data[3] & kAlertFlagAutoFocus) != 0;
    value.issued_at = issued_at;
    value.expires_at = expires_at;
    if (title_len > 0) std::memcpy(value.title.data(), title_ptr, title_len);
    value.title[title_len] = '\0';
    if (body_len > 0) std::memcpy(value.body.data(), body_ptr, body_len);
    value.body[body_len] = '\0';
    *output = value;
    return true;
}

}  // namespace note4::companion
