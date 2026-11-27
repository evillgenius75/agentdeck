#include "vad.h"

#include <math.h>

namespace core {

uint16_t rmsLevel(const int16_t* s, size_t n) {
  if (!n) return 0;
  uint64_t sum = 0;
  for (size_t i = 0; i < n; i++) sum += (int64_t)s[i] * s[i];
  double r = sqrt((double)sum / n);
  return r > 32767 ? 32767 : (uint16_t)r;
}

void Endpointer::reset() { *this = Endpointer(); }

Endpointer::Stop Endpointer::feed(const int16_t* s, size_t n, uint32_t frameMs) {
  level_ = rmsLevel(s, n);
  elapsed_ += frameMs;

  // Threshold from the noise floor so far. The floor starts low (so talking
  // straight away still counts as speech) and only learns from quiet frames:
  // down quickly, up slowly.
  if (!noise_) noise_ = level_ < kMinSpeechRms / 4 ? level_ : kMinSpeechRms / 4;
  uint32_t threshold = noise_ * 3;
  if (threshold < kMinSpeechRms) threshold = kMinSpeechRms;
  bool loud = level_ >= threshold;
  if (!loud) {
    if (level_ < noise_) noise_ = (noise_ * 3 + level_) / 4;
    else noise_ = (noise_ * 31 + level_) / 32;
    if (!noise_) noise_ = 1;
  }

  if (loud) {
    loud_ += frameMs;
    quiet_ = 0;
    if (loud_ >= 100) speech_ = true;  // ~100 ms of sound, not a click
  } else {
    loud_ = 0;
    if (speech_) quiet_ += frameMs;
  }

  if (elapsed_ >= kMaxMs) return Stop::MaxLength;
  if (speech_ && quiet_ >= kSilenceStopMs) return Stop::Silence;
  if (!speech_ && elapsed_ >= kNoSpeechStopMs) return Stop::NoSpeech;
  return Stop::None;
}

}  // namespace core
