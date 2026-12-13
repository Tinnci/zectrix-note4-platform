#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "esp_err.h"

class Note4Board;

namespace note4::audio {

enum class ChimeId : uint8_t {
    kNone = 0,
    kGentleBell = 1,   // Warm two-note marimba (general HA event)
    kRainDrop = 2,     // Airy descending droplet triad (weather/rain alert)
    kTimerDone = 3,    // Friendly triple harmonic kitchen bell
    kUrgentAlert = 4,  // Crisp double octave ping (storm / urgent warning)
    kSoftClick = 5,    // Subtle 8 ms tactile confirmation click
};

// Quiet-hours policy: 22:30 .. 07:30 local time (inclusive of 22:30, exclusive of 07:30).
inline bool IsQuietHours(int hour, int minute) {
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) return false;
    const int mins = hour * 60 + minute;
    return mins >= (22 * 60 + 30) || mins < (7 * 60 + 30);
}

class AudioService {
public:
    static esp_err_t Attach(Note4Board& board, AudioService** out_service);
    ~AudioService();

    AudioService(const AudioService&) = delete;
    AudioService& operator=(const AudioService&) = delete;

    // Non-blocking playback on a short-lived bounded worker task.
    // Returns false if busy, muted, or allocation fails.
    bool PlayChime(ChimeId chime, uint8_t volume = 70);
    bool PlayAdpcm8k(std::unique_ptr<uint8_t[]> data, std::size_t size,
                     uint8_t volume = 75);
    void SetMuted(bool muted) { muted_.store(muted, std::memory_order_release); }
    bool Muted() const { return muted_.load(std::memory_order_acquire); }
    bool Busy() const { return busy_.load(std::memory_order_acquire); }
    void StopAndJoin();

private:
    explicit AudioService(Note4Board& board) : board_(&board) {}
    Note4Board* board_ = nullptr;
    std::atomic<bool> muted_{false};
    std::atomic<bool> busy_{false};
    std::atomic<bool> cancel_{false};
};

}  // namespace note4::audio
