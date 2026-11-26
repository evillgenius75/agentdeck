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
  slot->timeoutMs = clampApprovalTimeout(r.timeoutS) * 1000u;
  slot->decision = Decision::Pending;
  version_++;
  return slot;
}

const Approval* ApprovalQueue::find(const char* id) const {
  for (auto& a : slots_)
    if (a.used && strcmp(a.id, id) == 0) return &a;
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
  Approval* a = const_cast<Approval*>(f);
  a->decision = allow ? Decision::Allow : Decision::Deny;
  a->decidedMs = nowMs;
  version_++;
  return a;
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

}  // namespace core
