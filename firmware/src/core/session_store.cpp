#include "session_store.h"

#include <string.h>

namespace core {

const char* stateName(State s) {
  switch (s) {
    case State::Idle: return "idle";
    case State::Working: return "working";
    case State::Waiting: return "waiting";
    case State::Approval: return "approval";
    case State::Done: return "done";
    case State::Error: return "error";
  }
  return "idle";
}

bool parseState(const char* s, State* out) {
  if (!s) return false;
  static const State all[] = {State::Idle, State::Working, State::Waiting, State::Approval, State::Done, State::Error};
  for (State st : all) {
    if (strcmp(s, stateName(st)) == 0) {
      *out = st;
      return true;
    }
  }
  return false;
}

static const char* const kEventNames[] = {
    "SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse", "Notification",
    "Stop", "SessionEnd", "ApprovalCreated", "ApprovalResolved",
};

const char* eventName(EventType e) {
  size_t i = (size_t)e;
  return i < sizeof(kEventNames) / sizeof(kEventNames[0]) ? kEventNames[i] : "Unknown";
}

EventType parseEventType(const char* s) {
  if (!s) return EventType::Unknown;
  for (size_t i = 0; i < sizeof(kEventNames) / sizeof(kEventNames[0]); i++) {
    if (strcmp(s, kEventNames[i]) == 0) return (EventType)i;
  }
  return EventType::Unknown;
}

int urgency(State s) {
  switch (s) {
    case State::Approval: return 0;
    case State::Waiting: return 1;
    case State::Error: return 2;
    case State::Working: return 3;
    case State::Done: return 4;
    case State::Idle: return 5;
  }
  return 6;
}

void copyStr(char* dst, size_t cap, const char* src) {
  if (cap == 0) return;
  if (!src) {
    dst[0] = 0;
    return;
  }
  size_t n = strlen(src);
  if (n >= cap) {
    n = cap - 1;
    // Back up over UTF-8 continuation bytes so we don't cut a character.
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src, n);
  dst[n] = 0;
}

SessionStore::SessionStore() { memset(slots_, 0, sizeof(slots_)); }

Session* SessionStore::findMut(const char* id) {
  if (!id) return nullptr;
  for (auto& s : slots_)
    if (s.used && strcmp(s.id, id) == 0) return &s;
  return nullptr;
}

const Session* SessionStore::find(const char* id) const {
  return const_cast<SessionStore*>(this)->findMut(id);
}

size_t SessionStore::removeHub() {
  size_t n = 0;
  for (auto& s : slots_) {
    if (s.used && s.hub) {
      s.used = false;
      n++;
    }
  }
  if (n) version_++;
  return n;
}

size_t SessionStore::count() const {
  size_t n = 0;
  for (auto& s : slots_) n += s.used;
  return n;
}

Session* SessionStore::allocate(uint32_t nowMs) {
  for (auto& s : slots_)
    if (!s.used) return &s;
  // Full: evict the done/idle session with the oldest last event.
  Session* victim = nullptr;
  for (auto& s : slots_) {
    if (s.state != State::Done && s.state != State::Idle) continue;
    if (!victim || (nowMs - s.lastEventMs) > (nowMs - victim->lastEventMs)) victim = &s;
  }
  return victim;
}

void SessionStore::setState(Session& s, State st, uint32_t nowMs) {
  if (s.state != st) {
    s.state = st;
    s.stateSinceMs = nowMs;
  }
}

void SessionStore::pushTool(Session& s, const char* tool, uint32_t nowMs) {
  if (!tool || !*tool) return;
  copyStr(s.lastTool, sizeof(s.lastTool), tool);
  ToolUse& t = s.tools[s.toolsHead];
  copyStr(t.tool, sizeof(t.tool), tool);
  t.atMs = nowMs;
  s.toolsHead = (s.toolsHead + 1) % kToolHistory;
  if (s.toolsCount < kToolHistory) s.toolsCount++;
}

ApplyResult SessionStore::apply(const Event& ev, uint32_t nowMs) {
  if (!ev.sessionId || !*ev.sessionId) return ApplyResult::Invalid;
  if (!ev.hasExplicitState && ev.type == EventType::Unknown) return ApplyResult::Invalid;

  Session* s = findMut(ev.sessionId);
  if (!s) {
    if (!ev.hasExplicitState && ev.type == EventType::SessionEnd) return ApplyResult::Removed;
    s = allocate(nowMs);
    if (!s) return ApplyResult::Full;
    memset(s, 0, sizeof(*s));
    s->used = true;
    copyStr(s->id, sizeof(s->id), ev.sessionId);
    copyStr(s->project, sizeof(s->project), ev.project && *ev.project ? ev.project : ev.sessionId);
    s->state = State::Idle;
    s->startedMs = s->stateSinceMs = s->runStartMs = nowMs;
    s->hub = ev.fromHub;
  }

  if (ev.project && *ev.project) copyStr(s->project, sizeof(s->project), ev.project);
  if (ev.host && *ev.host) copyStr(s->host, sizeof(s->host), ev.host);
  if (ev.message && *ev.message) copyStr(s->lastMessage, sizeof(s->lastMessage), ev.message);
  s->lastEventMs = nowMs;
  s->removeAtMs = 0;  // any event cancels a pending fade

  if (ev.hasExplicitState) {
    if (ev.explicitState == State::Working && s->state != State::Working) s->runStartMs = nowMs;
    setState(*s, ev.explicitState, nowMs);
    pushTool(*s, ev.tool, nowMs);
    version_++;
    return ApplyResult::Ok;
  }

  if (ev.error) {
    pushTool(*s, ev.tool, nowMs);
    setState(*s, State::Error, nowMs);
    version_++;
    return ApplyResult::Ok;
  }

  switch (ev.type) {
    case EventType::SessionStart:
      setState(*s, State::Idle, nowMs);
      break;
    case EventType::UserPromptSubmit:
      s->state = State::Working;
      s->stateSinceMs = s->runStartMs = nowMs;  // reset elapsed timer
      break;
    case EventType::PreToolUse:
    case EventType::PostToolUse:
      pushTool(*s, ev.tool, nowMs);
      // A pending approval stays on top until it is resolved.
      if (s->state != State::Approval) setState(*s, State::Working, nowMs);
      break;
    case EventType::Notification:
      if (s->state != State::Approval) setState(*s, State::Waiting, nowMs);
      break;
    case EventType::ApprovalCreated:
      pushTool(*s, ev.tool, nowMs);
      setState(*s, State::Approval, nowMs);
      break;
    case EventType::ApprovalResolved:
      setState(*s, State::Working, nowMs);
      break;
    case EventType::Stop:
      setState(*s, State::Done, nowMs);
      break;
    case EventType::SessionEnd:
      s->removeAtMs = nowMs + kRemoveFadeMs;
      if (s->removeAtMs == 0) s->removeAtMs = 1;
      break;
    case EventType::Unknown:
      return ApplyResult::Invalid;
  }
  version_++;
  return ApplyResult::Ok;
}

bool SessionStore::remove(const char* id) {
  Session* s = findMut(id);
  if (!s) return false;
  s->used = false;
  version_++;
  return true;
}

bool SessionStore::dismissIfDone(const char* id) {
  Session* s = findMut(id);
  if (!s || s->state != State::Done) return false;
  s->used = false;
  version_++;
  return true;
}

size_t SessionStore::clearDone() {
  size_t n = 0;
  for (auto& s : slots_) {
    if (s.used && s.state == State::Done) {
      s.used = false;
      n++;
    }
  }
  if (n) version_++;
  return n;
}

bool SessionStore::tick(uint32_t nowMs) {
  bool changed = false;
  for (auto& s : slots_) {
    if (!s.used) continue;
    bool fadeDone = s.removeAtMs && (int32_t)(nowMs - s.removeAtMs) >= 0;
    if (fadeDone || nowMs - s.lastEventMs >= kDropMs) {
      s.used = false;
      changed = true;
    }
  }
  if (changed) version_++;
  return changed;
}

size_t SessionStore::sorted(const Session** out, size_t cap) const {
  size_t n = 0;
  for (auto& s : slots_)
    if (s.used && n < cap) out[n++] = &s;
  // Insertion sort; n <= 8.
  for (size_t i = 1; i < n; i++) {
    const Session* x = out[i];
    size_t j = i;
    while (j > 0) {
      const Session* y = out[j - 1];
      int ux = urgency(x->state), uy = urgency(y->state);
      bool before = ux < uy || (ux == uy && (int32_t)(x->lastEventMs - y->lastEventMs) > 0);
      if (!before) break;
      out[j] = y;
      j--;
    }
    out[j] = x;
  }
  return n;
}

size_t SessionStore::attentionCount() const {
  size_t n = 0;
  for (auto& s : slots_)
    if (s.used && (s.state == State::Waiting || s.state == State::Approval || s.state == State::Error)) n++;
  return n;
}

}  // namespace core
