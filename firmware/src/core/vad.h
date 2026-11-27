// Simple energy-based end-of-speech detection for voice questions (M5d).
// Feed 16 kHz mono frames; it decides when you've started talking and when
// you've stopped. Pure C++ (native tests).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

// Root-mean-square level of a block of samples (0..32767).
uint16_t rmsLevel(const int16_t* s, size_t n);

class Endpointer {
 public:
  static constexpr uint32_t kSilenceStopMs = 2000;  // quiet this long after speech: stop
  static constexpr uint32_t kNoSpeechStopMs = 8000;  // never started talking: give up
  static constexpr uint32_t kMaxMs = 30000;          // hard cap
  static constexpr uint16_t kMinSpeechRms = 400;     // absolute floor for "speech"

  enum class Stop : uint8_t { None, Silence, NoSpeech, MaxLength };

  void reset();
  // One frame (e.g. 20 ms). Returns why to stop, or Stop::None to keep going.
  Stop feed(const int16_t* s, size_t n, uint32_t frameMs);

  bool heardSpeech() const { return speech_; }
  uint16_t level() const { return level_; }   // last frame RMS, for a level bar
  uint32_t elapsedMs() const { return elapsed_; }

 private:
  uint32_t elapsed_ = 0;
  uint32_t quiet_ = 0;      // ms of quiet since speech last seen
  uint32_t loud_ = 0;       // consecutive loud ms (speech needs a short run)
  uint16_t level_ = 0;
  uint32_t noise_ = 0;      // noise floor estimate (RMS)
  bool speech_ = false;
};

}  // namespace core
