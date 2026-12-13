#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace note4::companion {

// Pure header-only Intel/DVI 4-bit IMA-ADPCM decoder (8 kHz -> 16 kHz 2x linear
// upsampling). Matches tools/ha-note4-ble/custom_components/note4_ble/protocol.py.
//
// Wire layout:
//   [0..1] int16 LE initial_predictor
//   [2]    uint8    initial_step_index (0..88)
//   [3]    uint8    reserved (0)
//   [4..]  packed 4-bit nibbles (low nibble = first sample, high nibble = second)
inline constexpr std::size_t kImaAdpcmHeaderBytes = 4;

struct ImaAdpcmState {
    int32_t predictor = 0;
    int32_t step_index = 0;
};

inline constexpr std::array<int8_t, 16> kImaIndexTable = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

inline constexpr std::array<int16_t, 89> kImaStepTable = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

inline int16_t DecodeImaAdpcmNibble(uint8_t nibble, ImaAdpcmState& state) {
    const int32_t step = kImaStepTable[static_cast<std::size_t>(state.step_index)];
    int32_t diff = step >> 3;
    if ((nibble & 1U) != 0U) diff += step >> 2;
    if ((nibble & 2U) != 0U) diff += step >> 1;
    if ((nibble & 4U) != 0U) diff += step;
    if ((nibble & 8U) != 0U) {
        state.predictor -= diff;
    } else {
        state.predictor += diff;
    }
    state.predictor = std::clamp<int32_t>(state.predictor, -32768, 32767);
    state.step_index = std::clamp<int32_t>(
        state.step_index + kImaIndexTable[nibble & 0x0fU], 0, 88);
    return static_cast<int16_t>(state.predictor);
}

inline bool InitImaAdpcmState(const uint8_t* data, std::size_t size,
                              ImaAdpcmState* state) {
    if (data == nullptr || state == nullptr || size <= kImaAdpcmHeaderBytes) {
        return false;
    }
    if (data[2] > 88U || data[3] != 0U) return false;
    const uint16_t raw_pred = static_cast<uint16_t>(
        static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8U));
    state->predictor = static_cast<int16_t>(raw_pred);
    state->step_index = static_cast<int32_t>(data[2]);
    return true;
}

// Decodes a chunk of packed IMA-ADPCM bytes (starting after the 4-byte header)
// into 16 kHz PCM samples (4 int16 samples per input byte via 2x linear interp).
inline std::size_t DecodeImaAdpcmChunk8kTo16k(
    const uint8_t* packed_bytes, std::size_t byte_count,
    ImaAdpcmState& state, int16_t& prev_sample,
    int16_t* out_pcm_16k, std::size_t out_capacity_samples) {
    if (packed_bytes == nullptr || out_pcm_16k == nullptr) return 0;
    std::size_t written = 0;
    for (std::size_t i = 0; i < byte_count; ++i) {
        if (written + 4 > out_capacity_samples) break;
        const uint8_t b = packed_bytes[i];
        const int16_t s0 = DecodeImaAdpcmNibble(b & 0x0fU, state);
        out_pcm_16k[written++] = static_cast<int16_t>((static_cast<int32_t>(prev_sample) + s0) / 2);
        out_pcm_16k[written++] = s0;
        const int16_t s1 = DecodeImaAdpcmNibble((b >> 4U) & 0x0fU, state);
        out_pcm_16k[written++] = static_cast<int16_t>((static_cast<int32_t>(s0) + s1) / 2);
        out_pcm_16k[written++] = s1;
        prev_sample = s1;
    }
    return written;
}

}  // namespace note4::companion
