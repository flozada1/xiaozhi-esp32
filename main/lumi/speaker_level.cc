#include "speaker_level.h"

#include <esp_timer.h>

#include <atomic>
#include <cmath>

namespace {
std::atomic<float> g_level{0.f};
std::atomic<int64_t> g_when_us{0};
}  // namespace

extern "C" void lumi_report_speaker_pcm(const int16_t* pcm, size_t samples) {
    if (!pcm || samples == 0) return;
    double sum = 0;
    for (size_t i = 0; i < samples; i++) sum += (double)pcm[i] * pcm[i];
    const float rms = std::sqrt(sum / samples) / 32768.f;
    // loudness in dB mapped to 0..1: about -45 dBFS (quiet) .. -12 dBFS (loud)
    const float db = 20.f * std::log10(rms + 1e-6f);
    float level = (db + 45.f) / 33.f;
    level = level < 0 ? 0 : (level > 1 ? 1 : level);
    g_level.store(level, std::memory_order_relaxed);
    g_when_us.store(esp_timer_get_time(), std::memory_order_relaxed);
}

namespace lumi {
float SpeakerLevel() {
    // A chunk is ~60 ms; if nothing new arrived for 150 ms, the speaker has stopped.
    if (esp_timer_get_time() - g_when_us.load(std::memory_order_relaxed) > 150000) return -1.f;
    return g_level.load(std::memory_order_relaxed);
}
}  // namespace lumi
