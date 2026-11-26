#include "approvals.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <SD.h>
#include <esp_random.h>

#include "../board/board.h"
#include "../storage/sdcard.h"
#include "state.h"

namespace approvals {

static constexpr const char* kLogDir = "/agentdeck/logs";
static constexpr const char* kLogPath = "/agentdeck/logs/decisions.jsonl";
static constexpr const char* kLogOld = "/agentdeck/logs/decisions.1.jsonl";
static constexpr size_t kLogMaxBytes = 1024 * 1024;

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

bool decide(const char* id, bool allow) {
  bool ok = app::withAll([&](core::SessionStore& s, core::ApprovalQueue& q) {
    uint32_t now = app::nowMs();
    core::Approval* a = q.decide(id, allow, now);
    if (a) resolveSession(s, q, *a, now);
    return a != nullptr;
  });
  if (ok) app::notify(app::Change::Approvals);
  return ok;
}

struct LogEntry {
  char line[512];
};

static void appendLog(const LogEntry* entries, size_t n) {
  if (!n || sdcard::status() != sdcard::Status::Ok) return;
  xSemaphoreTake(board::spiMutex(), portMAX_DELAY);
  if (!SD.exists(kLogDir)) SD.mkdir(kLogDir);
  File f = SD.open(kLogPath, FILE_APPEND);
  if (f && f.size() > kLogMaxBytes) {
    f.close();
    SD.remove(kLogOld);
    SD.rename(kLogPath, kLogOld);
    f = SD.open(kLogPath, FILE_APPEND);
  }
  if (f) {
    for (size_t i = 0; i < n; i++) f.println(entries[i].line);
    f.close();
  }
  xSemaphoreGive(board::spiMutex());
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
      serializeJson(d, pending[n].line, sizeof(pending[n].line));
      a.logged = true;
      n++;
    });
    return c;
  });
  if (changed) app::notify(app::Change::Approvals);
  appendLog(pending, n);
  for (size_t i = 0; i < n; i++) Serial.printf("[approval] %s\n", pending[i].line);
}

}  // namespace approvals
