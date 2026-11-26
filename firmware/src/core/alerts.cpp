#include "alerts.h"

#include <string.h>

#include <initializer_list>

#include "session_store.h"

namespace core {

const char* alertName(Alert a) {
  switch (a) {
    case Alert::Done: return "done";
    case Alert::Error: return "error";
    case Alert::Waiting: return "waiting";
    case Alert::Approval: return "approval";
    default: return "none";
  }
}

Alert parseAlert(const char* s) {
  for (Alert a : {Alert::Done, Alert::Error, Alert::Waiting, Alert::Approval})
    if (s && strcmp(s, alertName(a)) == 0) return a;
  return Alert::None;
}

static Alert alertFor(State s) {
  switch (s) {
    case State::Waiting: return Alert::Waiting;
    case State::Approval: return Alert::Approval;
    case State::Done: return Alert::Done;
    case State::Error: return Alert::Error;
    default: return Alert::None;
  }
}

Alert AlertTracker::update(const Session* const* sessions, size_t n, uint32_t nowMs) {
  Alert out = Alert::None;
  bool anyApproval = false;
  for (size_t i = 0; i < n; i++) {
    const Session& s = *sessions[i];
    if (s.state == State::Approval) anyApproval = true;
    const Seen* prev = nullptr;
    for (size_t j = 0; j < seenCount_; j++)
      if (strcmp(seen_[j].id, s.id) == 0) prev = &seen_[j];
    bool entered = !prev || prev->state != s.state || prev->stateSinceMs != s.stateSinceMs;
    Alert a = entered ? alertFor(s.state) : Alert::None;
    if (a > out) out = a;
  }
  // Remember this snapshot.
  seenCount_ = n < kMaxSessions ? n : kMaxSessions;
  for (size_t i = 0; i < seenCount_; i++) {
    copyStr(seen_[i].id, sizeof(seen_[i].id), sessions[i]->id);
    seen_[i].state = sessions[i]->state;
    seen_[i].stateSinceMs = sessions[i]->stateSinceMs;
  }
  // Approval repeats every 15 s until no session is waiting on one.
  if (!anyApproval) {
    approvalActive_ = false;
  } else if (out == Alert::Approval || !approvalActive_) {
    approvalActive_ = true;
    lastApprovalMs_ = nowMs;
    out = Alert::Approval;
  } else if (nowMs - lastApprovalMs_ >= kApprovalRepeatMs) {
    lastApprovalMs_ = nowMs;
    if (out < Alert::Approval) out = Alert::Approval;
  }
  return out;
}

bool inQuietHours(int16_t startMin, int16_t endMin, int minuteOfDay) {
  if (startMin < 0 || endMin < 0 || startMin == endMin) return false;
  if (startMin < endMin) return minuteOfDay >= startMin && minuteOfDay < endMin;
  return minuteOfDay >= startMin || minuteOfDay < endMin;  // wraps midnight
}

Screen screenFor(uint32_t idleMs, uint16_t timeoutS) {
  if (timeoutS && idleMs >= (uint32_t)timeoutS * 1000u) return Screen::Off;
  if (idleMs >= kDimAfterMs && (!timeoutS || (uint32_t)timeoutS * 1000u > kDimAfterMs)) return Screen::Dim;
  return Screen::Bright;
}

uint8_t dimLevel(uint8_t brightness) {
  unsigned v = (brightness * 30u + 50u) / 100u;
  return v < 1 ? 1 : (uint8_t)v;
}

}  // namespace core
