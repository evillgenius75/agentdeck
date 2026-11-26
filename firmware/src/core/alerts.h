// Alert decisions and screen power timing (PRD FR-5, NFR-10). Pure C++.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "session.h"

namespace core {

// Ordered by priority: a higher value wins when several fire at once.
enum class Alert : uint8_t { None, Done, Error, Waiting, Approval };

const char* alertName(Alert a);
Alert parseAlert(const char* s);

constexpr uint32_t kApprovalRepeatMs = 15000;  // FR-5.1

// Watches successive session snapshots and reports which alert to raise:
// a session entering waiting/approval/done/error, or the 15 s approval repeat.
class AlertTracker {
 public:
  Alert update(const Session* const* sessions, size_t n, uint32_t nowMs);

 private:
  struct Seen {
    char id[kIdLen];
    State state;
    uint32_t stateSinceMs;
  };
  Seen seen_[kMaxSessions] = {};
  size_t seenCount_ = 0;
  uint32_t lastApprovalMs_ = 0;
  bool approvalActive_ = false;
};

// FR-5.4. start/end in minutes after midnight; -1 or start == end disables.
bool inQuietHours(int16_t startMin, int16_t endMin, int minuteOfDay);

// NFR-10: full brightness, dimmed to 30% after 30 s idle, off at the timeout.
enum class Screen : uint8_t { Bright, Dim, Off };
constexpr uint32_t kDimAfterMs = 30000;
Screen screenFor(uint32_t idleMs, uint16_t timeoutS);
uint8_t dimLevel(uint8_t brightness);  // 30% of 1..16, at least 1

}  // namespace core
