#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace note4::companion {

constexpr uint16_t kCardBitmapWidth = 400;
constexpr uint16_t kCardBitmapHeight = 300;
constexpr std::size_t kCardBitmapBytes =
    (static_cast<std::size_t>(kCardBitmapWidth) / 8U) * kCardBitmapHeight;  // 15000

// Standard PackBits RLE decoder for 1bpp E-Ink bitmap cards:
//   header 0..127   -> copy (header + 1) literal bytes
//   header 129..255 -> repeat next byte (257 - header) times
//   header 128      -> no-op
// Returns true iff the entire input decodes cleanly into exact expected_output_size.
inline bool DecodePackBitsRle(const uint8_t* src, std::size_t src_size,
                              uint8_t* dst, std::size_t dst_capacity,
                              std::size_t* out_size) {
    if (!src || !dst || !out_size) return false;
    std::size_t in = 0;
    std::size_t out = 0;
    while (in < src_size) {
        const uint8_t hdr = src[in++];
        if (hdr < 128U) {
            const std::size_t count = static_cast<std::size_t>(hdr) + 1U;
            if (in + count > src_size || out + count > dst_capacity) return false;
            std::memcpy(dst + out, src + in, count);
            in += count;
            out += count;
        } else if (hdr > 128U) {
            const std::size_t count = 257U - static_cast<std::size_t>(hdr);
            if (in >= src_size || out + count > dst_capacity) return false;
            const uint8_t val = src[in++];
            std::memset(dst + out, val, count);
            out += count;
        }
        // hdr == 128 is a no-op per PackBits specification.
    }
    *out_size = out;
    return true;
}

// PackBits RLE encoder (used by host tests & verification).
inline bool EncodePackBitsRle(const uint8_t* src, std::size_t src_size,
                              uint8_t* dst, std::size_t dst_capacity,
                              std::size_t* out_size) {
    if (!src || !dst || !out_size) return false;
    std::size_t in = 0;
    std::size_t out = 0;
    while (in < src_size) {
        // Check for a run of >= 3 identical bytes.
        std::size_t run = 1;
        while (in + run < src_size && run < 128U && src[in + run] == src[in]) {
            ++run;
        }
        if (run >= 3U) {
            if (out + 2U > dst_capacity) return false;
            dst[out++] = static_cast<uint8_t>(257U - run);
            dst[out++] = src[in];
            in += run;
            continue;
        }
        // Accumulate literal bytes up to 128 or until a run of >= 3 begins.
        const std::size_t lit_start = in;
        std::size_t lit_len = 0;
        while (in < src_size && lit_len < 128U) {
            if (in + 2U < src_size && src[in] == src[in + 1U] && src[in] == src[in + 2U]) {
                break;
            }
            ++in;
            ++lit_len;
        }
        if (lit_len == 0U) {
            // Shouldn't happen, but guard against infinite loop.
            lit_len = 1U;
            ++in;
        }
        if (out + 1U + lit_len > dst_capacity) return false;
        dst[out++] = static_cast<uint8_t>(lit_len - 1U);
        std::memcpy(dst + out, src + lit_start, lit_len);
        out += lit_len;
    }
    *out_size = out;
    return true;
}

}  // namespace note4::companion
