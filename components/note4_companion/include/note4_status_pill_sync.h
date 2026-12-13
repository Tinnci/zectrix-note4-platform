#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace note4::companion {

// Durable Home Assistant dynamic status pill & kitchen timer key (0x0105).
// Wire format (little-endian, version = 1, max 56 bytes):
//   [0]      uint8  version = 1
//   [1]      uint8  flags (bit0: inverted_pill, bit1: has_timer, bit2: chime_on_expire)
//   [2]      uint8  icon_id (0=none, 1=timer, 2=appliance, 3=package, 4=climate, 5=bell)
//   [3]      uint8  text_len (0..36 UTF-8 bytes)
//   [4..7]   uint32 updated_at (Unix seconds, 0 allowed only when clearing)
//   [8..11]  uint32 expires_at (Unix seconds, 0 = no expiry)
//   [12..15] uint32 timer_end_unix (Unix seconds, 0 = no countdown)
//   [16..19] uint32 timer_total_seconds (duration for progress bar)
//   [20..]   UTF-8 pill/timer text (no control characters, valid UTF-8)
constexpr uint16_t kStatusPillSyncKey = 0x0105;
constexpr uint8_t kStatusPillVersion = 1;
constexpr uint8_t kStatusPillFlagInverted = 1U << 0;
constexpr uint8_t kStatusPillFlagHasTimer = 1U << 1;
constexpr uint8_t kStatusPillFlagChimeOnExpire = 1U << 2;
constexpr uint8_t kStatusPillAllowedFlags =
    kStatusPillFlagInverted | kStatusPillFlagHasTimer | kStatusPillFlagChimeOnExpire;
constexpr uint8_t kStatusPillMaxIconId = 5;
constexpr std::size_t kStatusPillHeaderBytes = 20;
constexpr std::size_t kMaxStatusPillTextBytes = 36;
constexpr std::size_t kMaxStatusPillPayloadBytes =
    kStatusPillHeaderBytes + kMaxStatusPillTextBytes;

struct StatusPillSnapshot {
    bool inverted = true;
    bool has_timer = false;
    bool chime_on_expire = false;
    uint8_t icon_id = 0;
    uint32_t updated_at = 0;
    uint32_t expires_at = 0;
    uint32_t timer_end_unix = 0;
    uint32_t timer_total_seconds = 0;
    std::array<char, kMaxStatusPillTextBytes + 1> text{};

    bool Active(int64_t now_unix) const {
        if (text[0] == '\0' && !has_timer) return false;
        if (expires_at != 0 && now_unix >= static_cast<int64_t>(expires_at)) return false;
        return true;
    }

    bool TimerRunning(int64_t now_unix) const {
        return has_timer && timer_end_unix != 0 &&
               now_unix < static_cast<int64_t>(timer_end_unix);
    }

    uint32_t TimerRemainingSeconds(int64_t now_unix) const {
        if (!TimerRunning(now_unix)) return 0;
        const int64_t diff = static_cast<int64_t>(timer_end_unix) - now_unix;
        return diff > 0 ? static_cast<uint32_t>(diff) : 0;
    }
};

inline bool ValidateStatusPillUtf8(const uint8_t* data, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) {
        const uint8_t c = data[i];
        if (c < 0x20 || c == 0x7f) return false;
        if (c < 0x80) continue;
        const unsigned extra = (c >= 0xc2 && c <= 0xdf) ? 1U
                             : (c >= 0xe0 && c <= 0xef) ? 2U
                             : (c >= 0xf0 && c <= 0xf4) ? 3U
                                                        : 0U;
        if (extra == 0U || extra >= size - i) return false;
        uint32_t cp = c & (extra == 1U ? 0x1fU : (extra == 2U ? 0x0fU : 0x07U));
        for (unsigned n = 0; n < extra; ++n) {
            const uint8_t cont = data[++i];
            if ((cont & 0xc0U) != 0x80U) return false;
            cp = (cp << 6U) | (cont & 0x3fU);
        }
        const uint32_t min_cp = extra == 1U ? 0x80U : (extra == 2U ? 0x800U : 0x10000U);
        if (cp < min_cp || cp > 0x10ffffU || (cp >= 0xd800U && cp <= 0xdfffU)) return false;
    }
    return true;
}

inline bool DecodeStatusPillSnapshot(const uint8_t* data, std::size_t size,
                                     StatusPillSnapshot* out) {
    if (data == nullptr || out == nullptr) return false;
    if (size < kStatusPillHeaderBytes || size > kMaxStatusPillPayloadBytes) return false;
    if (data[0] != kStatusPillVersion) return false;
    const uint8_t flags = data[1];
    if ((flags & ~kStatusPillAllowedFlags) != 0U) return false;
    const uint8_t icon_id = data[2];
    if (icon_id > kStatusPillMaxIconId) return false;
    const std::size_t text_len = data[3];
    if (text_len > kMaxStatusPillTextBytes ||
        size != kStatusPillHeaderBytes + text_len) {
        return false;
    }
    if (!ValidateStatusPillUtf8(data + kStatusPillHeaderBytes, text_len)) return false;
    const auto read32 = [](const uint8_t* p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8U) |
               (static_cast<uint32_t>(p[2]) << 16U) |
               (static_cast<uint32_t>(p[3]) << 24U);
    };
    StatusPillSnapshot snap{};
    snap.inverted = (flags & kStatusPillFlagInverted) != 0U;
    snap.has_timer = (flags & kStatusPillFlagHasTimer) != 0U;
    snap.chime_on_expire = (flags & kStatusPillFlagChimeOnExpire) != 0U;
    snap.icon_id = icon_id;
    snap.updated_at = read32(data + 4);
    snap.expires_at = read32(data + 8);
    snap.timer_end_unix = read32(data + 12);
    snap.timer_total_seconds = read32(data + 16);
    if (snap.expires_at != 0 && snap.updated_at != 0 &&
        snap.expires_at <= snap.updated_at) {
        return false;
    }
    if (snap.has_timer && snap.timer_end_unix == 0) return false;
    if (text_len > 0) {
        std::memcpy(snap.text.data(), data + kStatusPillHeaderBytes, text_len);
        snap.text[text_len] = '\0';
    }
    *out = snap;
    return true;
}

inline bool EncodeStatusPillSnapshot(const StatusPillSnapshot& snap,
                                     uint8_t* out, std::size_t capacity,
                                     std::size_t* out_size) {
    if (out == nullptr || out_size == nullptr) return false;
    if (snap.icon_id > kStatusPillMaxIconId) return false;
    const std::size_t text_len = ::strnlen(snap.text.data(), kMaxStatusPillTextBytes + 1);
    if (text_len > kMaxStatusPillTextBytes) return false;
    if (!ValidateStatusPillUtf8(reinterpret_cast<const uint8_t*>(snap.text.data()), text_len)) {
        return false;
    }
    if (snap.expires_at != 0 && snap.updated_at != 0 &&
        snap.expires_at <= snap.updated_at) {
        return false;
    }
    if (snap.has_timer && snap.timer_end_unix == 0) return false;
    const std::size_t total = kStatusPillHeaderBytes + text_len;
    if (capacity < total) return false;
    const auto write32 = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v & 0xffU);
        p[1] = static_cast<uint8_t>((v >> 8U) & 0xffU);
        p[2] = static_cast<uint8_t>((v >> 16U) & 0xffU);
        p[3] = static_cast<uint8_t>((v >> 24U) & 0xffU);
    };
    uint8_t flags = 0;
    if (snap.inverted) flags |= kStatusPillFlagInverted;
    if (snap.has_timer) flags |= kStatusPillFlagHasTimer;
    if (snap.chime_on_expire) flags |= kStatusPillFlagChimeOnExpire;
    out[0] = kStatusPillVersion;
    out[1] = flags;
    out[2] = snap.icon_id;
    out[3] = static_cast<uint8_t>(text_len);
    write32(out + 4, snap.updated_at);
    write32(out + 8, snap.expires_at);
    write32(out + 12, snap.timer_end_unix);
    write32(out + 16, snap.timer_total_seconds);
    if (text_len > 0) {
        std::memcpy(out + kStatusPillHeaderBytes, snap.text.data(), text_len);
    }
    *out_size = total;
    return true;
}

}  // namespace note4::companion
