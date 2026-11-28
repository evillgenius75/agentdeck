#include "approvals.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_random.h>

#include "../board/board.h"
#include "../storage/logger.h"
#include "../storage/sdcard.h"
#include "state.h"

namespace approvals {

static constexpr const char* kLogPath = "/agentdeck/logs/decisions.jsonl";

static void sessionEvent(core::SessionStore& s, const core::Approval& a, core::EventType t, uint32_t now) {
  core::Event ev{};
  ev.sessionId = a.sessionId;
  ev.project = a.project[0] ? a.project : nullptr;
  ev.host = a.host[0] ? a.host : nullptr;
  ev.type = t;
  ev.tool = t == core::EventType::ApprovalCreated ? a.tool : nullptr;
  s.apply(ev, now);
}

// The session leaves the approval state once none of its approvals is pending.
static void resolveSession(core::SessionStore& s, core::ApprovalQueue& q, const core::Approval& a, uint32_t now) {
  if (!q.sessionHasPending(a.sessionId)) sessionEvent(s, a, core::EventType::ApprovalResolved, now);
}

CreateResult create(const core::ApprovalRequest& r, char* outId, size_t idCap) {
  char id[core::kApprovalIdLen];
  snprintf(id, sizeof(id), "%08lx", (unsigned long)esp_random());
  bool ok = app::withAll([&](core::SessionStore& s, core::ApprovalQueue& q) {
    uint32_t now = app::nowMs();
    core::Approval* a = q.create(r, id, now);
    if (!a) return false;
    sessionEvent(s, *a, core::EventType::ApprovalCreated, now);
    return true;
  });
  if (!ok) return CreateResult::Full;
  snprintf(outId, idCap, "%s", id);
  app::notify(app::Change::Approvals);
  return CreateResult::Ok;
}

bool createFromHub(const core::ApprovalRequest& r, const char* hubId) {
  char id[core::kApprovalIdLen];
  snprintf(id, sizeof(id), "%08lx", (unsigned long)esp_random());
  bool ok = app::withAll([&](core::SessionStore& s, core::ApprovalQueue& q) {
    if (q.findHub(hubId)) return false;  // re-announced after a reconnect
    uint32_t now = app::nowMs();
    core::Approval* a = q.create(r, id, now);
    if (!a) return false;
    a->hub = true;
    snprintf(a->hubId, sizeof(a->hubId), "%s", hubId);
    sessionEvent(s, *a, core::EventType::ApprovalCreated, now);
    return true;
  });
  if (ok) app::notify(app::Change::Approvals);
  return ok;
}

bool closeFromHub(const char* hubId) {
  bool ok = app::withAll([&](core::SessionStore& s, core::ApprovalQueue& q) {
    core::Approval* a = q.findHub(hubId);
    if (!a || a->decision != core::Decision::Pending) return false;
    uint32_t now = app::nowMs();
    q.cancel(a->id, now);
    a->reported = true;  // nothing to send back
    resolveSession(s, q, *a, now);
    return true;
  });
  if (ok) app::notify(app::Change::Approvals);
  return ok;
}

bool cancel(const char* id) {
  bool ok = app::withAll([&](core::SessionStore& s, core::ApprovalQueue& q) {
    uint32_t now = app::nowMs();
    core::Approval* a = q.cancel(id, now);
    if (a) resolveSession(s, q, *a, now);
    return a != nullptr;
  });
  if (ok) app::notify(app::Change::Approvals);
  return ok;
}

bool decide(const char* id, bool allow, core::DecidedVia via) {
  bool ok = app::withAll([&](core::SessionStore& s, core::ApprovalQueue& q) {
    uint32_t now = app::nowMs();
    core::Approval* a = q.decide(id, allow, now);
    if (a) {
      a->via = (uint8_t)via;
      resolveSession(s, q, *a, now);
    }
    return a != nullptr;
  });
  if (ok) app::notify(app::Change::Approvals);
  return ok;
}

bool setReason(const char* id, const char* text) {
  bool ok = app::withAll([&](core::SessionStore&, core::ApprovalQueue& q) { return q.setReason(id, text, app::nowMs()); });
  if (ok) app::notify(app::Change::Approvals);
  return ok;
}

uint32_t extendReason(const char* id) {
  return app::withAll([&](core::SessionStore&, core::ApprovalQueue& q) { return q.extendReason(id, app::nowMs()); });
}

struct LogEntry {
  char line[768];  // summary (160) + reason (200) + the rest
};

static void appendLog(const LogEntry* entries, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char line[sizeof(entries[i].line) + 1];
    int len = snprintf(line, sizeof(line), "%s\n", entries[i].line);
    logger::appendRolling(kLogPath, line, len);
  }
}

void tick() {
  static LogEntry pending[4];
  size_t n = 0;
  bool changed = app::withAll([&](core::SessionStore& s, core::ApprovalQueue& q) {
    uint32_t now = app::nowMs();
    bool c = q.tick(now, [&](core::Approval& a) { resolveSession(s, q, a, now); });
    uint32_t epoch = app::epochNow();
    q.forEachUnlogged([&](core::Approval& a) {
      if (n >= 4) return;  // the rest go next tick
      JsonDocument d;
      if (epoch) d["time"] = epoch - (now - a.decidedMs) / 1000;
      else d["time"] = nullptr;
      d["project"] = a.project;
      d["host"] = a.host;
      d["session"] = a.sessionId;
      d["tool"] = a.tool;
      d["summary"] = a.summary;
      d["decision"] = core::decisionName(a.decision);
      d["waited_s"] = (a.decidedMs - a.createdMs) / 1000;
      if (const char* v = core::viaName((core::DecidedVia)a.via)) d["via"] = v;
      if (a.message[0]) d["message"] = a.message;
      serializeJson(d, pending[n].line, sizeof(pending[n].line));
      a.logged = true;
      n++;
    });
    return c;
  });
  if (changed) app::notify(app::Change::Approvals);
  appendLog(pending, n);
  for (size_t i = 0; i < n; i++) logger::printf("[approval] %s\n", pending[i].line);
}

}  // namespace approvals
