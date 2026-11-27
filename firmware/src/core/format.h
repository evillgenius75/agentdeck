// Text formatting for the UI. Pure C++ so it is unit-tested natively.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "session.h"

namespace core {

// Compact duration: "45s", "12m 05s", "1h 05m", "2d 03h".
void formatDuration(uint32_t ms, char* out, size_t cap);

// First 8 characters of a session id (UUIDs are long).
void shortId(const char* id, char* out, size_t cap);

// Card second line (FR-4.2): message for waiting/error, otherwise the last
// tool, falling back to the message. Returns "" if neither is set.
const char* cardDetail(const Session& s);

// Second line of a session card: "<host> | <detail>", or just one of them.
// The host tells sessions from different machines apart (both may be "~").
void cardLine(const Session& s, char* out, size_t outLen);

// Elapsed value shown on a card: run time for done sessions, otherwise time
// in the current state.
uint32_t cardElapsedMs(const Session& s, uint32_t nowMs);

}  // namespace core
