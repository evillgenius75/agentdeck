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
// v1.1 deny with a reason: after a deny the device offers a short window to
// attach a message for Claude. The hook keeps seeing "pending" until the
// window closes (reason sent, skipped or timed out), but never past the
// approval's own timeout + kReasonSlackMs, so the hook's deadline is never hit.
constexpr size_t kReasonLen = 201;            // 200 bytes + NUL (UTF-8 safe truncation)
constexpr uint32_t kReasonWindowMs = 20000;   // to start typing
constexpr uint32_t kReasonTypingMs = 15000;   // each keypress keeps it open this much longer
constexpr uint32_t kReasonSlackMs = 2000;     // LAN: the hook polls until timeout + 5 s
constexpr uint32_t kHubDecisionMarginMs = 8000;  // hub: close early so the decision (TLS POST) lands before the hub's expiry
constexpr size_t kHubIdLen = 33;              // v1.1: hub approval ids are 32 hex chars
constexpr size_t kCreateNonceLen = 17;        // v1.5.0 (N-1): the create request's nonce (16 hex + NUL)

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
  uint32_t hiddenBytes;   // v1.4.4 (S-4): input bytes not shown in detail; >0 means allow is disabled
  bool exactTimeout;      // v1.4.4 (S-6): hub remaining_s, not raised to the 5 s minimum
  const char* createNonce;  // v1.5.0 (N-1): LAN create request's nonce; decisions are signed over it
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
  uint32_t hiddenBytes;  // v1.4.4: >0: part of the request isn't shown, so it can't be allowed here
  char createNonce[kCreateNonceLen];  // v1.5.0 (N-1): binds the signed decision to this request
  uint32_t seq;          // creation order (oldest pending is shown first)
  uint32_t createdMs;
  uint32_t timeoutMs;
  Decision decision;
  uint32_t decidedMs;
  uint8_t via;           // DecidedVia, set by the device UI when allowed/denied there
  bool logged;           // decision written to the SD log
  bool reasonOpen;       // deny decided, reason window still open
  uint32_t reasonUntilMs;
  uint32_t reasonLimitMs;  // the window can never be extended past this
  char message[kReasonLen];  // optional deny reason
  bool hub;              // v1.1: from the relay hub; the decision is POSTed back there
  char hubId[kHubIdLen];
  bool reported;         // hub: decision sent (or given up)

  // The hook may be told the decision (reason window closed).
  bool answered(uint32_t nowMs) const {
    return decision != Decision::Pending && !(reasonOpen && (int32_t)(reasonUntilMs - nowMs) > 0);
  }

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
  Approval* findHub(const char* hubId);  // any state

  // v1.1 hub: the next answered (allow/deny) hub approval whose decision
  // hasn't been sent yet, or nullptr. Mark it reported before sending.
  Approval* nextUnreported(uint32_t nowMs);

  // Oldest pending approval, or nullptr.
  const Approval* front() const;
  size_t pendingCount() const;
  // True if the session still has another pending approval.
  bool sessionHasPending(const char* sessionId) const;

  // Physical keypress on the front approval. Returns the decided approval,
  // or nullptr if there is none or the id doesn't match the front, or if it
  // is an allow for a request not shown in full (hiddenBytes > 0).
  Approval* decide(const char* id, bool allow, uint32_t nowMs);

  // Attach a deny reason while the window is open, or close it without one
  // (text == nullptr or ""). Returns false if the window isn't open.
  bool setReason(const char* id, const char* text, uint32_t nowMs);
  // Typing: keep the window open kReasonTypingMs longer (never past its limit).
  // Returns the new close time, or 0 if the window isn't open.
  uint32_t extendReason(const char* id, uint32_t nowMs);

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
      } else if (a.reasonOpen && (int32_t)(nowMs - a.reasonUntilMs) >= 0) {
        a.reasonOpen = false;
        changed = true;
        version_++;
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
      if (a.used && a.decision != Decision::Pending && !a.reasonOpen && !a.logged) fn(a);
  }

  uint32_t version() const { return version_; }

 private:
  Approval slots_[kMaxApprovals] = {};
  uint32_t nextSeq_ = 1;
  uint32_t version_ = 0;
};

uint32_t clampApprovalTimeout(int64_t timeoutS);

// FR-6.1 (touch): Allow needs the on-screen button held for kHoldToApproveMs,
// never a tap. The hold must start at least kKeyGuardMs after the modal became
// visible, so a finger already on the screen when it appears never counts.
constexpr uint32_t kHoldToApproveMs = 1000;

enum class DecidedVia : uint8_t { None, Key, Touch };
inline const char* viaName(DecidedVia v) { return v == DecidedVia::Key ? "key" : v == DecidedVia::Touch ? "touch" : nullptr; }

class HoldToApprove {
 public:
  void reset(uint32_t modalShownMs);  // a new approval became visible
  void press(uint32_t now);           // finger went down on Allow
  void release();                     // finger lifted or slid off
  bool tick(uint32_t now);            // true exactly once, when the hold completes
  bool holding() const { return holding_; }
  uint8_t progressPercent(uint32_t now) const;  // 0..100, 0 when not holding

 private:
  uint32_t shown_ = 0;
  uint32_t start_ = 0;
  bool holding_ = false;
};

}  // namespace core
