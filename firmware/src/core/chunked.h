// HTTP/1.1 chunked transfer-encoding decoder, one byte at a time.
// Tailscale Funnel re-chunks the relay's streamed reply for HTTP/1.1 clients,
// so the chat client runs the body through this. Pure C++ (native tests).
#pragma once
#include <stdint.h>

namespace core {

class ChunkedDecoder {
 public:
  // Feed one byte from the wire. Returns the body byte (0..255), or -1 when
  // the byte was framing (chunk size, CRLF, trailer) or the stream is over.
  int feed(uint8_t b);
  bool done() const { return st_ == Done; }
  bool error() const { return st_ == Error; }

 private:
  enum State : uint8_t { Size, Ext, Data, DataCR, DataLF, Trailer, Done, Error };
  void endSizeLine();
  State st_ = Size;
  uint32_t remaining_ = 0;
  bool anyDigit_ = false;
  uint16_t trailerLen_ = 0;
};

}  // namespace core
