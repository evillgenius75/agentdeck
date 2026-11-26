// Minimal WAV header parser for alert tones (FR-5.5). Pure C++.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

struct WavInfo {
  uint32_t sampleRate;
  uint16_t channels;
  uint16_t bitsPerSample;
  size_t dataOffset;  // byte offset of the PCM samples
  size_t dataBytes;
};

// Parses a RIFF/WAVE buffer. Returns false unless it is uncompressed PCM with
// a data chunk inside the buffer.
bool parseWav(const uint8_t* buf, size_t len, WavInfo* out);

}  // namespace core
