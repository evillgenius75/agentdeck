#include "approvals.h"

#include <string.h>

#include "session_store.h"

namespace core {

const char* decisionName(Decision d) {
  switch (d) {
    case Decision::Allow: return "allow";
    case Decision::Deny: return "deny";
    case Decision::Expired: return "expired";
    case Decision::Cancelled: return "cancelled";
    default: return "pending";
  }
}

uint32_t clampApprovalTimeout(int64_t s) {
  if (s <= 0) return kDefaultApprovalTimeoutS;
  if (s < kMinApprovalTimeoutS) return kMinApprovalTimeoutS;
  if (s > kMaxApprovalTimeoutS) return kMaxApprovalTimeoutS;
  return (uint32_t)s;
}

Approval* ApprovalQueue::create(const ApprovalRequest& r, const char* id, uint32_t nowMs) {
  if (pendingCount() >= kMaxPending) return nullptr;
  Approval* slot = nullptr;
  for (auto& a : slots_)
    if (!a.used) { slot = &a; break; }
  if (!slot) {
    // Reuse the oldest resolved slot, even if a late poll might miss it.
    for (auto& a : slots_)
      if (a.decision != Decision::Pending && (!slot || nowMs - a.decidedMs > nowMs - slot->decidedMs)) slot = &a;
    if (!slot) return nullptr;
  }
  memset(slot, 0, sizeof(*slot));
  slot->used = true;
  copyStr(slot->id, sizeof(slot->id), id);
  copyStr(slot->sessionId, sizeof(slot->sessionId), r.sessionId);
  copyStr(slot->project, sizeof(slot->project), r.project ? r.project : "");
  copyStr(slot->host, sizeof(slot->host), r.host ? r.host : "");
  copyStr(slot->tool, sizeof(slot->tool), r.tool);
  copyStr(slot->summary, sizeof(slot->summary), r.summary ? r.summary : "");
  copyStr(slot->detail, sizeof(slot->detail), r.detail ? r.detail : "");
  slot->seq = nextSeq_++;
  slot->createdMs = nowMs;
  slot->hiddenBytes = r.hiddenBytes;
  copyStr(slot->createNonce, sizeof(slot->createNonce), r.createNonce ? r.createNonce : "");
  if (r.exactTimeout && r.timeoutS >= 1 && r.timeoutS <= kMaxApprovalTimeoutS) slot->timeoutMs = r.timeoutS * 1000u;
  else slot->timeoutMs = clampApprovalTimeout(r.timeoutS) * 1000u;
  slot->decision = Decision::Pending;
  version_++;
  return slot;
}

const Approval* ApprovalQueue::find(const char* id) const {
  for (auto& a : slots_)
    if (a.used && strcmp(a.id, id) == 0) return &a;
  return nullptr;
}

Approval* ApprovalQueue::findHub(const char* hubId) {
  for (auto& a : slots_)
    if (a.used && a.hub && strcmp(a.hubId, hubId) == 0) return &a;
  return nullptr;
}

Approval* ApprovalQueue::nextUnreported(uint32_t nowMs) {
  for (auto& a : slots_)
    if (a.used && a.hub && !a.reported && (a.decision == Decision::Allow || a.decision == Decision::Deny) &&
        a.answered(nowMs))
      return &a;
  return nullptr;
}

const Approval* ApprovalQueue::front() const {
  const Approval* best = nullptr;
  for (auto& a : slots_)
    if (a.used && a.decision == Decision::Pending && (!best || a.seq < best->seq)) best = &a;
  return best;
}

size_t ApprovalQueue::pendingCount() const {
  size_t n = 0;
  for (auto& a : slots_)
    if (a.used && a.decision == Decision::Pending) n++;
  return n;
}

bool ApprovalQueue::sessionHasPending(const char* sessionId) const {
  for (auto& a : slots_)
    if (a.used && a.decision == Decision::Pending && strcmp(a.sessionId, sessionId) == 0) return true;
  return false;
}

Approval* ApprovalQueue::decide(const char* id, bool allow, uint32_t nowMs) {
  const Approval* f = front();
  if (!f || strcmp(f->id, id) != 0) return nullptr;
  if (allow && f->hiddenBytes) return nullptr;  // S-4: never allow what wasn't shown
  Approval* a = const_cast<Approval*>(f);
  a->decision = allow ? Decision::Allow : Decision::Deny;
  a->decidedMs = nowMs;
  if (!allow) {
    // How long the hook (or hub) can still take the answer, from now.
    uint32_t left = a->remainingMs(nowMs);
    if (a->hub) left = left > kHubDecisionMarginMs ? left - kHubDecisionMarginMs : 0;
    else left += kReasonSlackMs;
    if (left >= 1000) {  // otherwise too late for a reason: plain deny now
      a->reasonOpen = true;
      a->reasonLimitMs = nowMs + left;
      a->reasonUntilMs = nowMs + (left < kReasonWindowMs ? left : kReasonWindowMs);
    }
  }
  version_++;
  return a;
}

uint32_t ApprovalQueue::extendReason(const char* id, uint32_t nowMs) {
  for (auto& a : slots_) {
    if (!a.used || strcmp(a.id, id) != 0) continue;
    if (!a.reasonOpen || (int32_t)(nowMs - a.reasonUntilMs) >= 0) return 0;
    uint32_t want = nowMs + kReasonTypingMs;
    if ((int32_t)(want - a.reasonLimitMs) > 0) want = a.reasonLimitMs;
    if ((int32_t)(want - a.reasonUntilMs) > 0) a.reasonUntilMs = want;
    return a.reasonUntilMs;
  }
  return 0;
}

bool ApprovalQueue::setReason(const char* id, const char* text, uint32_t nowMs) {
  for (auto& a : slots_) {
    if (!a.used || strcmp(a.id, id) != 0) continue;
    if (!a.reasonOpen || (int32_t)(nowMs - a.reasonUntilMs) >= 0) return false;
    copyStr(a.message, sizeof(a.message), text ? text : "");
    a.reasonOpen = false;
    version_++;
    return true;
  }
  return false;
}

Approval* ApprovalQueue::cancel(const char* id, uint32_t nowMs) {
  for (auto& a : slots_) {
    if (a.used && a.decision == Decision::Pending && strcmp(a.id, id) == 0) {
      a.decision = Decision::Cancelled;
      a.decidedMs = nowMs;
      version_++;
      return &a;
    }
  }
  return nullptr;
}

void HoldToApprove::reset(uint32_t modalShownMs) {
  shown_ = modalShownMs;
  holding_ = false;
}

void HoldToApprove::press(uint32_t now) {
  // Signed difference: `now` may come from a clock read before shown_.
  if ((int32_t)(now - shown_) < (int32_t)kKeyGuardMs) return;  // too soon: ignored until a new press
  start_ = now;
  holding_ = true;
}

void HoldToApprove::release() { holding_ = false; }

bool HoldToApprove::tick(uint32_t now) {
  if (!holding_ || (int32_t)(now - start_) < (int32_t)kHoldToApproveMs) return false;
  holding_ = false;
  return true;
}

uint8_t HoldToApprove::progressPercent(uint32_t now) const {
  if (!holding_) return 0;
  int32_t held = (int32_t)(now - start_);
  if (held <= 0) return 0;
  if (held >= (int32_t)kHoldToApproveMs) return 100;
  return (uint8_t)(held * 100 / (int32_t)kHoldToApproveMs);
}

}  // namespace core
