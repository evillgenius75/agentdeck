#include "hub.h"

#include <string.h>

namespace core {

bool validHubId(const char* id) {
  if (!id || strlen(id) != kHubIdLen - 1) return false;
  for (const char* p = id; *p; p++)
    if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return false;
  return true;
}

bool parseHubLine(const char* line, size_t len, HubMsg& out) {
  out.kind = HubKind::Unknown;
  out.ev = Event{};
  out.req = ApprovalRequest{};
  out.hubId = nullptr;
  out.ageMs = 0;
  if (deserializeJson(out.doc, line, len) != DeserializationError::Ok) return false;
  if (!out.doc.is<JsonObject>()) return false;
  JsonObjectConst o = out.doc.as<JsonObjectConst>();
  const char* type = o["type"] | "";
  if (!strcmp(type, "reset")) {
    out.kind = HubKind::Reset;
  } else if (!strcmp(type, "ping")) {
    out.kind = HubKind::Ping;
  } else if (!strcmp(type, "event")) {
    JsonObjectConst e = o["event"];
    if (e.isNull() || parseEventObject(e, out.ev) != ParseStatus::Ok) return false;
    out.ev.fromHub = true;
    int64_t age = o["age_ms"] | (int64_t)0;
    out.ageMs = age < 0 ? 0 : age > 0x7fffffff ? 0x7fffffff : (uint32_t)age;
    out.kind = HubKind::Event;
  } else if (!strcmp(type, "approval")) {
    const char* id = o["id"] | "";
    if (!validHubId(id) || parseApprovalObject(o, out.req) != ParseStatus::Ok) return false;
    int64_t rem = o["remaining_s"] | (int64_t)0;
    if (rem <= 0) return false;  // already over
    // S-6: the hub's own remaining time, not raised to the 5 s minimum, so the
    // device never shows time the hub no longer has.
    out.req.timeoutS = rem > (int64_t)kMaxApprovalTimeoutS ? kMaxApprovalTimeoutS : (uint32_t)rem;
    out.req.exactTimeout = true;
    out.hubId = id;
    out.kind = HubKind::Approval;
  } else if (!strcmp(type, "usage")) {
    out.usage = Usage{};
    for (JsonObjectConst w : o["windows"].as<JsonArrayConst>()) {
      if (out.usage.n >= kMaxUsageWindows) break;
      const char* name = w["name"] | "";
      int64_t pct = w["pct"] | (int64_t)-1;
      if (!*name || pct < 0) continue;
      UsageWindow& u = out.usage.w[out.usage.n++];
      copyStr(u.name, sizeof(u.name), name);
      u.pct = pct > 100 ? 100 : (uint8_t)pct;
      int64_t r = w["resets_at"] | (int64_t)0;
      u.resetsAt = r > 0 ? (uint32_t)r : 0;
    }
    if (!out.usage.n) return false;
    int64_t age = o["age_s"] | (int64_t)0;
    out.usage.ageS = age < 0 ? 0 : (uint32_t)age;
    copyStr(out.usage.host, sizeof(out.usage.host), o["host"] | "");
    out.usage.valid = true;
    out.kind = HubKind::Usage;
  } else if (!strcmp(type, "approval_closed")) {
    const char* id = o["id"] | "";
    if (!validHubId(id)) return false;
    const char* d = o["decision"] | "";
    out.closed = !strcmp(d, "allow") ? Decision::Allow
                 : !strcmp(d, "deny") ? Decision::Deny
                 : !strcmp(d, "expired") ? Decision::Expired
                                         : Decision::Cancelled;
    out.hubId = id;
    out.kind = HubKind::ApprovalClosed;
  } else {
    return false;
  }
  return true;
}

size_t formatHubDecision(const Approval& a, char* out, size_t cap) {
  if (a.decision != Decision::Allow && a.decision != Decision::Deny) return 0;
  JsonDocument d;
  d["decision"] = decisionName(a.decision);
  if (a.decision == Decision::Deny && a.message[0]) d["message"] = a.message;
  if (const char* v = viaName((DecidedVia)a.via)) d["via"] = v;
  size_t n = serializeJson(d, out, cap);
  return n < cap ? n : 0;
}

}  // namespace core
