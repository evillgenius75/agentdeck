// Approval queue (PRD FR-6, FR-4.4). Pure C++: no Arduino calls.
// The device never decides on its own: only decide() (called on a physical
// Y/N keypress) produces allow/deny; everything else ends in expired or
// cancelled, which the hook treats as "no decision".
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "session.h"

namespace core {

constexpr size_t kMaxApprovals = 16;      // pending + recently resolved
constexpr size_t kMaxPending = 8;
constexpr size_t kApprovalIdLen = 12;
constexpr size_t kSummaryLen = 161;
constexpr size_t kDetailLen = 1025;       // NFR-8: 1 KB truncated detail
constexpr uint32_t kDefaultApprovalTimeoutS = 60;  // FR-6.2
constexpr uint32_t kMinApprovalTimeoutS = 5;
constexpr uint32_t kMaxApprovalTimeoutS = 600;
constexpr uint32_t kKeepResolvedMs = 120000;  // late long-polls still see the result
constexpr uint32_t kKeyGuardMs = 500;         // FR-6.1

enum class Decision : uint8_t { Pending, Allow, Deny, Expired, Cancelled };
const char* decisionName(Decision d);

struct ApprovalRequest {
  const char* sessionId;  // required
  const char* project;
  const char* host;
  const char* tool;       // required
  const char* summary;
  const char* detail;
  uint32_t timeoutS;
};

struct Approval {
  bool used;
  char id[kApprovalIdLen];
  char sessionId[kIdLen];
  char project[kProjectLen];
  char host[kHostLen];
  char tool[kToolLen];
  char summary[kSummaryLen];
  char detail[kDetailLen];
  uint32_t seq;          // creation order (oldest pending is shown first)
  uint32_t createdMs;
  uint32_t timeoutMs;
  Decision decision;
  uint32_t decidedMs;
  bool logged;           // decision written to the SD log

  uint32_t remainingMs(uint32_t nowMs) const {
    uint32_t age = nowMs - createdMs;
    return age >= timeoutMs ? 0 : timeoutMs - age;
  }
};

class ApprovalQueue {
 public:
  // Returns nullptr when kMaxPending approvals are already pending.
  // `id` must be unique (the firmware passes random hex).
  Approval* create(const ApprovalRequest& r, const char* id, uint32_t nowMs);

  const Approval* find(const char* id) const;

  // Oldest pending approval, or nullptr.
  const Approval* front() const;
  size_t pendingCount() const;
  // True if the session still has another pending approval.
  bool sessionHasPending(const char* sessionId) const;

  // Physical keypress on the front approval. Returns the decided approval,
  // or nullptr if there is none or the id doesn't match the front.
  Approval* decide(const char* id, bool allow, uint32_t nowMs);

  // DELETE from the host (answered in the terminal). Pending only.
  Approval* cancel(const char* id, uint32_t nowMs);

  // Expire overdue approvals and forget old resolved ones. Calls onExpire for
  // each newly expired approval. Returns true if anything changed.
  template <typename Fn>
  bool tick(uint32_t nowMs, Fn onExpire) {
    bool changed = false;
    for (auto& a : slots_) {
      if (!a.used) continue;
      if (a.decision == Decision::Pending && a.remainingMs(nowMs) == 0) {
        a.decision = Decision::Expired;
        a.decidedMs = nowMs;
        changed = true;
        version_++;
        onExpire(a);
      } else if (a.decision != Decision::Pending && a.logged && nowMs - a.decidedMs >= kKeepResolvedMs) {
        a.used = false;
        changed = true;
      }
    }
    return changed;
  }

  // Resolved approvals not yet written to the decision log.
  template <typename Fn>
  void forEachUnlogged(Fn fn) {
    for (auto& a : slots_)
      if (a.used && a.decision != Decision::Pending && !a.logged) fn(a);
  }

  uint32_t version() const { return version_; }

 private:
  Approval slots_[kMaxApprovals] = {};
  uint32_t nextSeq_ = 1;
  uint32_t version_ = 0;
};

uint32_t clampApprovalTimeout(int64_t timeoutS);

}  // namespace core
