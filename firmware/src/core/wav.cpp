#include "wav.h"

#include <string.h>

namespace core {

static uint32_t le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

bool parseWav(const uint8_t* buf, size_t len, WavInfo* out) {
  if (len < 12 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) return false;
  bool haveFmt = false;
  size_t pos = 12;
  while (pos + 8 <= len) {
    const uint8_t* ck = buf + pos;
    uint32_t size = le32(ck + 4);
    size_t body = pos + 8;
    if (memcmp(ck, "fmt ", 4) == 0) {
      if (size < 16 || body + 16 > len) return false;
      if (le16(buf + body) != 1) return false;  // PCM only
      out->channels = le16(buf + body + 2);
      out->sampleRate = le32(buf + body + 4);
      out->bitsPerSample = le16(buf + body + 14);
      haveFmt = true;
    } else if (memcmp(ck, "data", 4) == 0) {
      if (!haveFmt) return false;
      out->dataOffset = body;
      out->dataBytes = size <= len - body ? size : len - body;  // tolerate truncation
      return out->dataBytes > 0;
    }
    pos = body + size + (size & 1);  // chunks are word-aligned
  }
  return false;
}

}  // namespace core
