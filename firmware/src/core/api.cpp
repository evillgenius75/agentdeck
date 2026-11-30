#include "api.h"

#include <string.h>

namespace core {

static const char* optStr(JsonVariantConst v) {
  return v.is<const char*>() ? v.as<const char*>() : nullptr;
}

ParseStatus parseEvent(const char* body, size_t len, EventRequest& out) {
  out.ev = Event{};
  if (deserializeJson(out.doc, body, len) != DeserializationError::Ok) return ParseStatus::BadJson;
  if (!out.doc.is<JsonObject>()) return ParseStatus::BadJson;
  return parseEventObject(out.doc.as<JsonObjectConst>(), out.ev);
}

ParseStatus parseEventObject(JsonObjectConst o, Event& ev) {
  ev = Event{};
  const char* sid = optStr(o["session_id"]);
  const char* evName = optStr(o["event"]);
  if (!sid || !*sid || !evName) return ParseStatus::MissingField;
  EventType t = parseEventType(evName);
  // Approval events are created by the device itself, not posted by hooks.
  if (t == EventType::Unknown || t == EventType::ApprovalCreated || t == EventType::ApprovalResolved)
    return ParseStatus::BadValue;

  ev.sessionId = sid;
  ev.type = t;
  ev.project = optStr(o["project"]);
  ev.host = optStr(o["host"]);
  ev.tool = optStr(o["tool"]);
  ev.message = optStr(o["message"]);
  // "error" may be a bool or a message string; any truthy value counts.
  JsonVariantConst err = o["error"];
  if (err.is<bool>()) ev.error = err.as<bool>();
  else if (err.is<const char*>()) {
    const char* e = err.as<const char*>();
    ev.error = e && *e;
    if (ev.error && !ev.message) ev.message = e;
  }
  return ParseStatus::Ok;
}

ParseStatus parseLegacyStatus(const char* body, size_t len, EventRequest& out) {
  out.ev = Event{};
  if (deserializeJson(out.doc, body, len) != DeserializationError::Ok) return ParseStatus::BadJson;
  if (!out.doc.is<JsonObject>()) return ParseStatus::BadJson;
  JsonObject o = out.doc.as<JsonObject>();

  const char* st = optStr(o["state"]);
  if (!st) return ParseStatus::MissingField;
  State state;
  // The Pi Zero API has no "approval" state.
  if (!parseState(st, &state) || state == State::Approval) return ParseStatus::BadValue;

  const char* source = optStr(o["source"]);
  if (!source || !*source) source = "default";
  // Keep the derived id inside the document so its lifetime matches.
  char id[kIdLen];
  snprintf(id, sizeof(id), "legacy:%s", source);
  o["_id"] = id;  // copied into the document's pool

  out.ev.sessionId = o["_id"].as<const char*>();
  out.ev.project = source;
  out.ev.message = optStr(o["text"]);
  out.ev.hasExplicitState = true;
  out.ev.explicitState = state;
  out.ev.type = EventType::Unknown;
  return ParseStatus::Ok;
}

ParseStatus parseApproval(const char* body, size_t len, ApprovalBody& out) {
  out.req = ApprovalRequest{};
  if (deserializeJson(out.doc, body, len) != DeserializationError::Ok) return ParseStatus::BadJson;
  if (!out.doc.is<JsonObject>()) return ParseStatus::BadJson;
  return parseApprovalObject(out.doc.as<JsonObjectConst>(), out.req);
}

ParseStatus parseApprovalObject(JsonObjectConst o, ApprovalRequest& req) {
  req = ApprovalRequest{};
  const char* sid = optStr(o["session_id"]);
  const char* tool = optStr(o["tool"]);
  if (!sid || !*sid || !tool || !*tool) return ParseStatus::MissingField;
  JsonVariantConst t = o["timeout_s"];
  if (!t.isNull() && !t.is<int64_t>()) return ParseStatus::BadValue;
  req.sessionId = sid;
  req.tool = tool;
  req.project = optStr(o["project"]);
  req.host = optStr(o["host"]);
  req.summary = optStr(o["summary"]);
  req.detail = optStr(o["detail"]);
  req.timeoutS = clampApprovalTimeout(t.isNull() ? 0 : t.as<int64_t>());
  int64_t hb = o["hidden_bytes"] | (int64_t)0;   // v1.4.4 (S-4)
  req.hiddenBytes = hb <= 0 ? 0 : hb > 0x3fffffff ? 0x3fffffff : (uint32_t)hb;
  return ParseStatus::Ok;
}

void writeApproval(const Approval& a, uint32_t nowMs, JsonObject out) {
  out["id"] = a.id;
  bool done = a.answered(nowMs);
  out["decision"] = done ? decisionName(a.decision) : "pending";
  out["remaining_s"] = done ? 0 : (a.remainingMs(nowMs) + 999) / 1000;
  if (done && a.message[0]) out["message"] = a.message;
}

bool bearerMatches(const char* headerValue, const char* expectedToken) {
  if (!headerValue || !expectedToken || !*expectedToken) return false;
  static const char kPrefix[] = "Bearer ";
  if (strncmp(headerValue, kPrefix, sizeof(kPrefix) - 1) != 0) return false;
  const char* given = headerValue + sizeof(kPrefix) - 1;
  size_t gl = strlen(given), el = strlen(expectedToken);
  // Always walk the full expected token so timing doesn't reveal the prefix
  // length that matched.
  unsigned char diff = (unsigned char)(gl != el);
  for (size_t i = 0; i < el; i++) {
    unsigned char g = i < gl ? (unsigned char)given[i] : 0;
    diff |= g ^ (unsigned char)expectedToken[i];
  }
  return diff == 0;
}

bool AuthRateLimiter::blocked(uint32_t ip, uint32_t nowMs) const {
  for (const auto& s : slots_) {
    if (s.used && s.ip == ip) return nowMs - s.windowStartMs < kWindowMs && s.failures >= kMaxFailures;
  }
  return false;
}

void AuthRateLimiter::recordFailure(uint32_t ip, uint32_t nowMs) {
  Slot* slot = nullptr;
  Slot* oldest = &slots_[0];
  for (auto& s : slots_) {
    if (s.used && s.ip == ip) { slot = &s; break; }
    if (!s.used) { if (!slot) slot = &s; continue; }
    if (nowMs - s.windowStartMs > nowMs - oldest->windowStartMs) oldest = &s;
  }
  if (slot && slot->used && slot->ip == ip) {
    if (nowMs - slot->windowStartMs >= kWindowMs) {
      slot->windowStartMs = nowMs;
      slot->failures = 0;
    }
    if (slot->failures < 255) slot->failures++;
    return;
  }
  if (!slot) slot = oldest;
  *slot = Slot{ip, nowMs, 1, true};
}

static void writeTime(JsonObject o, const char* key, uint32_t atMs, uint32_t nowMs, uint32_t epochNow) {
  if (epochNow) o[key] = epochNow - (nowMs - atMs) / 1000;
  else o[key] = nullptr;
}

void writeSessions(const SessionStore& store, uint32_t nowMs, uint32_t epochNow, JsonArray out) {
  const Session* list[kMaxSessions];
  size_t n = store.sorted(list, kMaxSessions);
  for (size_t i = 0; i < n; i++) {
    const Session& s = *list[i];
    JsonObject o = out.add<JsonObject>();
    o["session_id"] = s.id;
    o["project"] = s.project;
    o["host"] = s.host;
    o["state"] = stateName(s.state);
    o["stale"] = s.stale(nowMs);
    o["last_tool"] = s.lastTool;
    o["last_message"] = s.lastMessage;
    writeTime(o, "started_at", s.startedMs, nowMs, epochNow);
    writeTime(o, "state_since", s.stateSinceMs, nowMs, epochNow);
    o["elapsed_s"] = (nowMs - s.stateSinceMs) / 1000;
    JsonArray tools = o["tools"].to<JsonArray>();
    for (uint8_t k = 0; k < s.toolsCount; k++) {
      const ToolUse& t = s.tools[(s.toolsHead + kToolHistory - 1 - k) % kToolHistory];
      JsonObject to = tools.add<JsonObject>();
      to["tool"] = t.tool;
      writeTime(to, "at", t.atMs, nowMs, epochNow);
    }
  }
}

void writeLegacySessions(const SessionStore& store, uint32_t nowMs, JsonArray out) {
  const Session* list[kMaxSessions];
  size_t n = store.sorted(list, kMaxSessions);
  for (size_t i = 0; i < n; i++) {
    const Session& s = *list[i];
    JsonObject o = out.add<JsonObject>();
    o["source"] = s.project;
    // Legacy clients only know five states.
    o["state"] = s.state == State::Approval ? "waiting" : stateName(s.state);
    // v1.5.0 (re-audit N-5): no prompt or reply text; this endpoint has no auth.
    o["elapsed_s"] = (nowMs - s.stateSinceMs) / 1000;
  }
}

}  // namespace core
