#include "note4_audio_service.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <new>
#include <utility>
#include <vector>

#include "audio_codec.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "note4_board.h"
#include "note4_ima_adpcm.h"
#include "note4_log_event.h"
#include "note4_power_telemetry.h"

namespace note4::audio {
namespace {

constexpr char kTag[] = "audio";
constexpr int kSampleRate = 16000;
constexpr float kTwoPi = 6.28318530718f;

struct ToneNote {
    float freq_hz;
    uint16_t duration_ms;
    uint16_t gap_ms;
    float amplitude;  // 0..1
};

void AppendNote(std::vector<int16_t>& pcm, const ToneNote& note) {
    const int samples = (kSampleRate * static_cast<int>(note.duration_ms)) / 1000;
    const int gap_samples = (kSampleRate * static_cast<int>(note.gap_ms)) / 1000;
    const int attack = std::max(1, std::min(samples / 8, (kSampleRate * 8) / 1000));
    const float peak = 14000.0f * std::clamp(note.amplitude, 0.05f, 1.0f);
    const float inv_sr = 1.0f / static_cast<float>(kSampleRate);
    for (int i = 0; i < samples; ++i) {
        const float t = static_cast<float>(i) * inv_sr;
        const float env_attack = i < attack ? (static_cast<float>(i) / static_cast<float>(attack)) : 1.0f;
        const float progress = static_cast<float>(i) / static_cast<float>(std::max(1, samples));
        const float env_decay = std::exp(-4.2f * progress);
        // Fundamental + gentle 2nd harmonic for warm marimba-like timbre
        const float wave = 0.85f * std::sin(kTwoPi * note.freq_hz * t) +
                           0.15f * std::sin(kTwoPi * (note.freq_hz * 2.0f) * t);
        const float sample = peak * env_attack * env_decay * wave;
        pcm.push_back(static_cast<int16_t>(std::clamp(sample, -32000.0f, 32000.0f)));
    }
    for (int i = 0; i < gap_samples; ++i) {
        pcm.push_back(0);
    }
}

void SynthesizeChime(ChimeId chime, std::vector<int16_t>& out) {
    out.clear();
    // 40 ms lead-in silence so PA powers up click-free
    out.insert(out.end(), (kSampleRate * 40) / 1000, 0);
    switch (chime) {
        case ChimeId::kGentleBell:
            AppendNote(out, {1046.5f, 160, 20, 0.70f});  // C6
            AppendNote(out, {1318.5f, 260, 0, 0.65f});   // E6
            break;
        case ChimeId::kRainDrop:
            AppendNote(out, {1174.7f, 120, 15, 0.65f});  // D6
            AppendNote(out, {987.8f, 120, 15, 0.60f});   // B5
            AppendNote(out, {784.0f, 240, 0, 0.55f});    // G5
            break;
        case ChimeId::kTimerDone:
            AppendNote(out, {1046.5f, 130, 35, 0.80f});  // C6
            AppendNote(out, {1318.5f, 130, 35, 0.80f});  // E6
            AppendNote(out, {1568.0f, 320, 0, 0.85f});   // G6
            break;
        case ChimeId::kUrgentAlert:
            AppendNote(out, {880.0f, 110, 40, 0.85f});   // A5
            AppendNote(out, {1760.0f, 180, 70, 0.90f});  // A6
            AppendNote(out, {1760.0f, 220, 0, 0.90f});   // A6
            break;
        case ChimeId::kSoftClick:
            AppendNote(out, {1500.0f, 18, 0, 0.35f});
            break;
        default:
            break;
    }
    // 60 ms tail silence before shutting down PA
    out.insert(out.end(), (kSampleRate * 60) / 1000, 0);
}

struct PlaybackJob {
    Note4Board* board = nullptr;
    std::atomic<bool>* busy = nullptr;
    std::atomic<bool>* cancel = nullptr;
    bool is_adpcm = false;
    ChimeId chime = ChimeId::kNone;
    uint8_t volume = 70;
    std::unique_ptr<uint8_t[]> adpcm_data;
    std::size_t adpcm_size = 0;
};

void PlaybackTask(void* arg) {
    std::unique_ptr<PlaybackJob> job(static_cast<PlaybackJob*>(arg));
    const int64_t started_us = esp_timer_get_time();
    AudioCodec* codec = job->board ? job->board->PrepareAudio() : nullptr;
    if (codec != nullptr && codec->valid()) {
        codec->SetOutputVolume(std::clamp<int>(job->volume, 10, 100));
        codec->EnableOutput(true);
        vTaskDelay(pdMS_TO_TICKS(30));

        if (!job->is_adpcm) {
            std::vector<int16_t> pcm;
            SynthesizeChime(job->chime, pcm);
            std::size_t pos = 0;
            constexpr std::size_t kChunk = 320;  // 20 ms
            std::vector<int16_t> chunk;
            chunk.reserve(kChunk);
            while (pos < pcm.size() && !job->cancel->load(std::memory_order_acquire)) {
                const std::size_t n = std::min(kChunk, pcm.size() - pos);
                chunk.assign(pcm.begin() + pos, pcm.begin() + pos + n);
                codec->OutputData(chunk);
                pos += n;
            }
        } else if (job->adpcm_data && job->adpcm_size > companion::kImaAdpcmHeaderBytes) {
            companion::ImaAdpcmState state{};
            if (companion::InitImaAdpcmState(job->adpcm_data.get(), job->adpcm_size, &state)) {
                int16_t prev = static_cast<int16_t>(state.predictor);
                std::vector<int16_t> lead((kSampleRate * 30) / 1000, 0);
                codec->OutputData(lead);

                constexpr std::size_t kInBytes = 80;       // 20 ms @ 8 kHz (160 samples)
                constexpr std::size_t kOutSamples = kInBytes * 4;  // 320 samples @ 16 kHz
                std::vector<int16_t> out_chunk(kOutSamples);
                const uint8_t* ptr = job->adpcm_data.get() + companion::kImaAdpcmHeaderBytes;
                std::size_t remaining = job->adpcm_size - companion::kImaAdpcmHeaderBytes;
                bool first_chunk = true;
                while (remaining > 0 && !job->cancel->load(std::memory_order_acquire)) {
                    const std::size_t take = std::min(kInBytes, remaining);
                    const std::size_t produced = companion::DecodeImaAdpcmChunk8kTo16k(
                        ptr, take, state, prev, out_chunk.data(), out_chunk.size());
                    if (produced == 0) break;
                    out_chunk.resize(produced);
                    if (first_chunk) {
                        const std::size_t fade = std::min<std::size_t>(produced, 160);
                        for (std::size_t i = 0; i < fade; ++i) {
                            out_chunk[i] = static_cast<int16_t>(
                                (static_cast<int32_t>(out_chunk[i]) * static_cast<int32_t>(i)) /
                                static_cast<int32_t>(fade));
                        }
                        first_chunk = false;
                    }
                    if (take == remaining) {
                        const std::size_t fade = std::min<std::size_t>(produced, 160);
                        for (std::size_t i = 0; i < fade; ++i) {
                            const std::size_t idx = produced - fade + i;
                            out_chunk[idx] = static_cast<int16_t>(
                                (static_cast<int32_t>(out_chunk[idx]) *
                                 static_cast<int32_t>(fade - i)) /
                                static_cast<int32_t>(fade));
                        }
                    }
                    codec->OutputData(out_chunk);
                    out_chunk.resize(kOutSamples);
                    ptr += take;
                    remaining -= take;
                }
                std::vector<int16_t> tail((kSampleRate * 50) / 1000, 0);
                codec->OutputData(tail);
            }
        }
        codec->EnableOutput(false);
    } else {
        NOTE4_LOGW(kTag, "audio_codec_unavailable", "");
    }
    const int64_t elapsed_ms = (esp_timer_get_time() - started_us) / 1000;
    if (elapsed_ms > 0) {
        power::AddAudioPaMs(static_cast<uint32_t>(elapsed_ms));
    }
    job->busy->store(false, std::memory_order_release);
    vTaskDelete(nullptr);
}

}  // namespace

esp_err_t AudioService::Attach(Note4Board& board, AudioService** out_service) {
    if (out_service == nullptr) return ESP_ERR_INVALID_ARG;
    auto* svc = new (std::nothrow) AudioService(board);
    if (svc == nullptr) return ESP_ERR_NO_MEM;
    *out_service = svc;
    return ESP_OK;
}

AudioService::~AudioService() {
    StopAndJoin();
}

void AudioService::StopAndJoin() {
    cancel_.store(true, std::memory_order_release);
    for (int i = 0; i < 100 && busy_.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    cancel_.store(false, std::memory_order_release);
}

bool AudioService::PlayChime(ChimeId chime, uint8_t volume) {
    if (board_ == nullptr || chime == ChimeId::kNone) return false;
    if (muted_.load(std::memory_order_acquire)) return false;
    bool expected = false;
    if (!busy_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return false;
    }
    cancel_.store(false, std::memory_order_release);
    auto* job = new (std::nothrow) PlaybackJob();
    if (job == nullptr) {
        busy_.store(false, std::memory_order_release);
        return false;
    }
    job->board = board_;
    job->busy = &busy_;
    job->cancel = &cancel_;
    job->is_adpcm = false;
    job->chime = chime;
    job->volume = volume;
    if (xTaskCreate(PlaybackTask, "note4_audio", 4096, job, 3, nullptr) != pdPASS) {
        delete job;
        busy_.store(false, std::memory_order_release);
        return false;
    }
    NOTE4_LOGI(kTag, "chime_started", "id=%u vol=%u",
               static_cast<unsigned>(chime), static_cast<unsigned>(volume));
    return true;
}

bool AudioService::PlayAdpcm8k(std::unique_ptr<uint8_t[]> data, std::size_t size,
                               uint8_t volume) {
    if (board_ == nullptr || !data || size <= companion::kImaAdpcmHeaderBytes) return false;
    if (muted_.load(std::memory_order_acquire)) return false;
    bool expected = false;
    if (!busy_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return false;
    }
    cancel_.store(false, std::memory_order_release);
    auto* job = new (std::nothrow) PlaybackJob();
    if (job == nullptr) {
        busy_.store(false, std::memory_order_release);
        return false;
    }
    job->board = board_;
    job->busy = &busy_;
    job->cancel = &cancel_;
    job->is_adpcm = true;
    job->volume = volume;
    job->adpcm_data = std::move(data);
    job->adpcm_size = size;
    if (xTaskCreate(PlaybackTask, "note4_audio", 4096, job, 3, nullptr) != pdPASS) {
        delete job;
        busy_.store(false, std::memory_order_release);
        return false;
    }
    NOTE4_LOGI(kTag, "adpcm_started", "bytes=%u vol=%u",
               static_cast<unsigned>(size), static_cast<unsigned>(volume));
    return true;
}

}  // namespace note4::audio
