// Device-side approval flow (PRD FR-6): ties the approval queue to session
// state, and writes the decision log. Only decide() can allow or deny, and it
// is called only from a deliberate physical action in the UI: a Y/N keypress,
// a tap on Deny, or a 1 s hold on Allow (never a tap).
#pragma once
#include "../core/approvals.h"

namespace approvals {

enum class CreateResult : uint8_t { Ok, Full };

// From the HTTP handler. Writes the new id into outId.
CreateResult create(const core::ApprovalRequest& r, char* outId, size_t idCap);

// From the HTTP handler (DELETE): answered in the terminal instead.
bool cancel(const char* id);

// From the UI on a deliberate physical action (see above). Returns false if
// `id` is no longer the front pending approval (expired or cancelled).
bool decide(const char* id, bool allow, core::DecidedVia via);

// v1.1 hub (from the hub client task): show an approval the hub announced
// (ignored if already known), and close one the hub says is over. The
// decision goes back to the hub from hub_client; nothing here decides.
bool createFromHub(const core::ApprovalRequest& r, const char* hubId);
bool closeFromHub(const char* hubId);

// From the UI after a deny: attach a reason for Claude (v1.1), or close the
// window with nullptr/"". Returns false once the window has closed.
bool setReason(const char* id, const char* text);
// While typing a reason: keep its window open longer. Returns the new close
// time (app::nowMs clock) or 0 if it has closed.
uint32_t extendReason(const char* id);

// From the UI task: expire overdue approvals and append resolved ones to the
// SD decision log (FR-6.4). Call about once a second.
void tick();

}  // namespace approvals
