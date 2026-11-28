// Relay hub stream (v1.1 M8): one NDJSON line from GET /api/v1/stream on the
// relay, parsed into something the firmware can apply. Pure C++ (native tests).
//   {"type":"reset"}
//   {"type":"event","age_ms":N,"event":{...same body a hook posts...}}
//   {"type":"approval","id":"<32 hex>","session_id",...,"remaining_s":N}
//   {"type":"approval_closed","id":"<32 hex>","decision":"cancelled|expired|allow|deny"}
//   {"type":"ping"}
#pragma once
#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>

#include "api.h"
#include "usage.h"

namespace core {

enum class HubKind : uint8_t { Unknown, Reset, Event, Approval, ApprovalClosed, Ping, Usage };

struct HubMsg {
  JsonDocument doc;  // keeps the string pointers below valid
  HubKind kind = HubKind::Unknown;
  Event ev{};            // Event (fromHub set)
  uint32_t ageMs = 0;    // Event: how long ago the hub received it
  ApprovalRequest req{}; // Approval (timeoutS = remaining_s, clamped)
  const char* hubId = nullptr;           // Approval, ApprovalClosed
  Decision closed = Decision::Cancelled; // ApprovalClosed
  Usage usage{};                         // Usage (v1.4)
};

// Returns false for malformed or invalid lines (ignore them).
bool parseHubLine(const char* line, size_t len, HubMsg& out);

bool validHubId(const char* id);

// Monotonic time for a replayed event: `ageMs` before now, never before boot.
inline uint32_t hubEventTime(uint32_t nowMs, uint32_t ageMs) { return ageMs < nowMs ? nowMs - ageMs : 1; }

// Body for POST /api/v1/approvals/{id}/decision. Returns the length, or 0 if
// it doesn't fit or the decision isn't allow/deny.
size_t formatHubDecision(const Approval& a, char* out, size_t cap);

}  // namespace core
