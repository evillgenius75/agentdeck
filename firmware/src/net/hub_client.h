// Relay hub client (v1.1 M8): keeps one HTTPS stream open to the relay
// (GET /api/v1/stream, the relay token is the device token) so cards and
// approvals reach the device on any network, and POSTs decisions made here
// back to the hub. Runs on its own task; the UI only reads status().
// It never decides anything: decisions come from the approval queue, which
// only a physical action on the device can resolve as allow/deny.
#pragma once
#include <stdint.h>

#include "../core/usage.h"

namespace hub {

enum class Status : uint8_t { Off, Connecting, Connected };

void begin();
Status status();

// Decisions that couldn't be delivered since the last call (the UI toasts
// "answer in the terminal"; the hook falls back on its own).
uint32_t takeSendFailures();

// v1.4: the latest plan usage limits the hub sent (valid=false if none yet).
// receivedMs is when they arrived (millis), for "updated N min ago".
bool usage(core::Usage& out, uint32_t& receivedMs);

}  // namespace hub
