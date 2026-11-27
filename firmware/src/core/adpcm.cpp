#include "adpcm.h"

#include <string.h>

namespace core {

const int16_t kAdpcmStep[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

const int8_t kAdpcmIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

void AdpcmEncoder::begin(uint8_t* buf, size_t cap) {
  buf_ = buf;
  cap_ = cap - cap % kBlockBytes;
  block_ = 0;
  inBlock_ = 0;
  samples_ = 0;
  pred_ = 0;
  index_ = 0;
  full_ = cap_ == 0;
}

void AdpcmEncoder::startBlock(int16_t first) {
  uint8_t* h = buf_ + block_;
  h[0] = (uint8_t)(first & 0xFF);
  h[1] = (uint8_t)((uint16_t)first >> 8);
  h[2] = (uint8_t)index_;
  h[3] = 0;
  memset(h + 4, 0, kBlockBytes - 4);
  pred_ = first;  // the header sample resets the predictor exactly
  inBlock_ = 1;
}

void AdpcmEncoder::putNibble(uint8_t nib) {
  size_t k = inBlock_ - 1;  // code number within the block (0..503)
  uint8_t* p = buf_ + block_ + 4 + k / 2;
  if (k % 2 == 0) *p = nib;           // low nibble first
  else *p |= (uint8_t)(nib << 4);
}

uint8_t AdpcmEncoder::encodeOne(int16_t s) {
  int32_t diff = (int32_t)s - pred_;
  uint8_t nib = 0;
  if (diff < 0) {
    nib = 8;
    diff = -diff;
  }
  int32_t step = kAdpcmStep[index_];
  int32_t delta = step >> 3;
  if (diff >= step) { nib |= 4; diff -= step; delta += step; }
  step >>= 1;
  if (diff >= step) { nib |= 2; diff -= step; delta += step; }
  step >>= 1;
  if (diff >= step) { nib |= 1; delta += step; }
  pred_ += (nib & 8) ? -delta : delta;
  if (pred_ > 32767) pred_ = 32767;
  if (pred_ < -32768) pred_ = -32768;
  index_ += kAdpcmIndex[nib];
  if (index_ < 0) index_ = 0;
  if (index_ > 88) index_ = 88;
  return nib;
}

bool AdpcmEncoder::add(const int16_t* s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (full_) return false;
    if (inBlock_ == 0) {
      startBlock(s[i]);
    } else {
      putNibble(encodeOne(s[i]));
      inBlock_++;
    }
    samples_++;
    if (inBlock_ == kSamplesPerBlock) {  // block complete
      block_ += kBlockBytes;
      inBlock_ = 0;
      if (block_ + kBlockBytes > cap_) full_ = true;
    }
  }
  return !full_;
}

size_t AdpcmEncoder::finish() {
  if (inBlock_ > 0) {  // pad the open block with silence-ish codes (zeros keep the predictor)
    block_ += kBlockBytes;
    inBlock_ = 0;
  }
  return block_;
}

}  // namespace core
