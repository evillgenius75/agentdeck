// HTTP request parsing, auth and rate limiting (PRD FR-2). Pure C++.
#pragma once
#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>

#include "approvals.h"
#include "session_store.h"

namespace core {

constexpr size_t kMaxBodyBytes = 8 * 1024;  // FR-2.2

enum class ParseStatus : uint8_t { Ok, BadJson, MissingField, BadValue };

// A parsed request keeps its JSON document alive so the Event's string
// pointers stay valid.
struct EventRequest {
  JsonDocument doc;
  Event ev{};
};

// POST /api/v1/events
// {"session_id","project","event","tool"?,"message"?,"host"?,"error"?}
ParseStatus parseEvent(const char* body, size_t len, EventRequest& out);
// Same rules, for an event object inside another document (v1.1 hub stream).
ParseStatus parseEventObject(JsonObjectConst o, Event& ev);

// Legacy Pi Zero POST /status {"state","text","source"}.
// Source defaults to "default"; the session id is "legacy:<source>".
ParseStatus parseLegacyStatus(const char* body, size_t len, EventRequest& out);

// POST /api/v1/approvals
// {"session_id","project"?,"host"?,"tool","summary"?,"detail"?,"timeout_s"?}
struct ApprovalBody {
  JsonDocument doc;
  ApprovalRequest req{};
};
ParseStatus parseApproval(const char* body, size_t len, ApprovalBody& out);
ParseStatus parseApprovalObject(JsonObjectConst o, ApprovalRequest& req);

// GET /api/v1/approvals/{id}: {"id","decision","remaining_s"}
void writeApproval(const Approval& a, uint32_t nowMs, JsonObject out);

// Compare an "Authorization" header value against "Bearer <token>" in time
// independent of where the first mismatch is. Empty expected token never
// matches.
bool bearerMatches(const char* headerValue, const char* expectedToken);

// Per-IP limiter for failed auth attempts: 5 failures per rolling minute
// (NFR-7). IPv4 addresses as uint32.
class AuthRateLimiter {
 public:
  static constexpr uint8_t kMaxFailures = 5;
  static constexpr uint32_t kWindowMs = 60 * 1000;
  static constexpr size_t kSlots = 16;

  bool blocked(uint32_t ip, uint32_t nowMs) const;
  void recordFailure(uint32_t ip, uint32_t nowMs);

 private:
  struct Slot {
    uint32_t ip;
    uint32_t windowStartMs;
    uint8_t failures;
    bool used;
  };
  Slot slots_[kSlots]{};
};

// Serialise sessions for GET /api/v1/sessions. epochNow is the current Unix
// time in seconds, or 0 if the clock isn't synced (timestamps become null).
void writeSessions(const SessionStore& store, uint32_t nowMs, uint32_t epochNow, JsonArray out);

// Legacy GET /status shape: [{"source","state","text","elapsed_s"}].
void writeLegacySessions(const SessionStore& store, uint32_t nowMs, JsonArray out);

}  // namespace core
