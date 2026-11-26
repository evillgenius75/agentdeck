// Device-side approval flow (PRD FR-6): ties the approval queue to session
// state, and writes the decision log. Only decide() can allow or deny, and it
// is called only from a physical Y/N keypress in the UI.
#pragma once
#include "../core/approvals.h"

namespace approvals {

enum class CreateResult : uint8_t { Ok, Full };

// From the HTTP handler. Writes the new id into outId.
CreateResult create(const core::ApprovalRequest& r, char* outId, size_t idCap);

// From the HTTP handler (DELETE): answered in the terminal instead.
bool cancel(const char* id);

// From the UI on a physical keypress. Returns false if `id` is no longer the
// front pending approval (expired or cancelled in the meantime).
bool decide(const char* id, bool allow);

// From the UI task: expire overdue approvals and append resolved ones to the
// SD decision log (FR-6.4). Call about once a second.
void tick();

}  // namespace approvals
