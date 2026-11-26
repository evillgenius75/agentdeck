// Speaker output over I2S. Tones are generated on a background task so callers
// never block.
#pragma once
#include <Arduino.h>

namespace audio {

constexpr uint32_t kSampleRate = 16000;

void begin();

// Queue a tone. volume 0..100. Returns false if the queue is full.
bool tone(uint16_t freqHz, uint16_t durationMs, uint8_t volume = 60);

// Queue silence (for gaps between beeps).
bool pause(uint16_t durationMs);

// Queue 16 kHz mono 16-bit PCM. The buffer must stay valid (alert clips are
// loaded once at boot and never freed).
bool playClip(const int16_t* pcm, uint32_t samples, uint8_t volume = 60);

}  // namespace audio
