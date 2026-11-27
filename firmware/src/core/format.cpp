#include "format.h"

#include <stdio.h>
#include <string.h>

namespace core {

void formatDuration(uint32_t ms, char* out, size_t cap) {
  uint32_t s = ms / 1000;
  if (s < 60) snprintf(out, cap, "%us", (unsigned)s);
  else if (s < 3600) snprintf(out, cap, "%um %02us", (unsigned)(s / 60), (unsigned)(s % 60));
  else if (s < 86400) snprintf(out, cap, "%uh %02um", (unsigned)(s / 3600), (unsigned)(s % 3600 / 60));
  else snprintf(out, cap, "%ud %02uh", (unsigned)(s / 86400), (unsigned)(s % 86400 / 3600));
}

void shortId(const char* id, char* out, size_t cap) {
  if (!cap) return;
  size_t n = strlen(id);
  if (n > 8) n = 8;
  if (n > cap - 1) n = cap - 1;
  memcpy(out, id, n);
  out[n] = 0;
}

const char* cardDetail(const Session& s) {
  bool preferMsg = s.state == State::Waiting || s.state == State::Error || s.state == State::Approval;
  if (preferMsg && s.lastMessage[0]) return s.lastMessage;
  if (s.lastTool[0]) return s.lastTool;
  return s.lastMessage;
}

void cardLine(const Session& s, char* out, size_t outLen) {
  if (!outLen) return;
  const char* d = cardDetail(s);
  // ASCII separator: the built-in fonts have no middle dot.
  if (s.host[0] && d[0]) snprintf(out, outLen, "%s | %s", s.host, d);
  else snprintf(out, outLen, "%s", s.host[0] ? s.host : d);
}

uint32_t cardElapsedMs(const Session& s, uint32_t nowMs) {
  if (s.state == State::Done) return s.stateSinceMs - s.runStartMs;
  return nowMs - s.stateSinceMs;
}

}  // namespace core
