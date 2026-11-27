// IMA ADPCM encoder (M5e): 4:1 compression for voice uploads.
// Standard WAV-style mono blocks of 256 bytes: int16 first sample (LE),
// uint8 step index, uint8 0, then 252 bytes of 4-bit codes (low nibble first)
// = 505 samples per block. A partial last block is padded with silence.
// The relay decodes it (host/agentdeck_relay.py). Pure C++ (native tests).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

class AdpcmEncoder {
 public:
  static constexpr size_t kBlockBytes = 256;
  static constexpr size_t kSamplesPerBlock = 505;

  // Write into `buf` (capacity `cap` bytes; whole blocks only).
  void begin(uint8_t* buf, size_t cap);
  // Append samples. Returns false once the buffer is full (extra samples dropped).
  bool add(const int16_t* s, size_t n);
  // Pad and close the last block. Returns the total byte count (whole blocks).
  size_t finish();

  size_t samples() const { return samples_; }  // samples actually encoded

 private:
  void startBlock(int16_t first);
  void putNibble(uint8_t nib);
  uint8_t encodeOne(int16_t s);

  uint8_t* buf_ = nullptr;
  size_t cap_ = 0;
  size_t block_ = 0;     // byte offset of the current block
  size_t inBlock_ = 0;   // samples in the current block (0 = no block open)
  size_t samples_ = 0;
  int32_t pred_ = 0;
  int index_ = 0;
  bool full_ = false;
};

// Shared tables (also used by the reference decoder in the tests).
extern const int16_t kAdpcmStep[89];
extern const int8_t kAdpcmIndex[16];

}  // namespace core
