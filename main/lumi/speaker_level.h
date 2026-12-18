// How loud the speaker is right now, so Lumi's mouth can move with its voice.
#pragma once

#include <cstddef>
#include <cstdint>

namespace lumi {
// 0..1 loudness of the audio being played, or -1 if nothing has played for a moment.
float SpeakerLevel();
}  // namespace lumi

// Called by the audio output task for every chunk it sends to the speaker.
// Declared weak at the call site, so boards without Lumi build unchanged.
extern "C" void lumi_report_speaker_pcm(const int16_t* pcm, size_t samples);
