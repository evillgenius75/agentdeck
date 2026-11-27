#include "chunked.h"

namespace core {

static int hexValue(uint8_t b) {
  if (b >= '0' && b <= '9') return b - '0';
  if (b >= 'a' && b <= 'f') return b - 'a' + 10;
  if (b >= 'A' && b <= 'F') return b - 'A' + 10;
  return -1;
}

void ChunkedDecoder::endSizeLine() {
  if (!anyDigit_) {
    st_ = Error;
  } else if (remaining_ == 0) {
    st_ = Trailer;
    trailerLen_ = 0;
  } else {
    st_ = Data;
  }
}

int ChunkedDecoder::feed(uint8_t b) {
  switch (st_) {
    case Size: {
      int v = hexValue(b);
      if (v >= 0) {
        if (remaining_ > 0x0FFFFFFF) {  // absurd chunk size: refuse rather than overflow
          st_ = Error;
          return -1;
        }
        remaining_ = remaining_ * 16 + (uint32_t)v;
        anyDigit_ = true;
      } else if (b == ';' || b == ' ' || b == '\t') {
        st_ = Ext;
      } else if (b == '\n') {
        endSizeLine();
      } else if (b != '\r') {
        st_ = Error;
      }
      return -1;
    }
    case Ext:
      if (b == '\n') endSizeLine();
      return -1;
    case Data:
      if (--remaining_ == 0) st_ = DataCR;
      return b;
    case DataCR:
      if (b == '\r') st_ = DataLF;
      else if (b == '\n') st_ = Size, anyDigit_ = false;
      else st_ = Error;
      return -1;
    case DataLF:
      if (b == '\n') st_ = Size, anyDigit_ = false;
      else st_ = Error;
      return -1;
    case Trailer:
      if (b == '\n') {
        if (trailerLen_ == 0) st_ = Done;
        trailerLen_ = 0;
      } else if (b != '\r') {
        trailerLen_++;
      }
      return -1;
    case Done:
    case Error:
      return -1;
  }
  return -1;
}

}  // namespace core
