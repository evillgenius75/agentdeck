// Fixed-capacity session store. Not thread-safe by itself; the firmware wraps
// it with a mutex (see app/state.h). Times are monotonic milliseconds.
#pragma once
#include "session.h"

namespace core {

class SessionStore {
 public:
  SessionStore();

  // Apply a hook event. Creates the session if needed (evicting the oldest
  // done/idle session when full, FR-3.1).
  ApplyResult apply(const Event& ev, uint32_t nowMs);

  // DELETE /sessions/{id}. Immediate removal.
  bool remove(const char* id);

  // v1.1: the hub stream (re)connected and will replay its sessions; drop
  // the ones it delivered before. LAN sessions are kept. Returns the count.
  size_t removeHub();

  // Remove done sessions (D / C shortcuts).
  bool dismissIfDone(const char* id);
  size_t clearDone();

  // Housekeeping: drop sessions idle for 24 h and finish SessionEnd fades.
  // Returns true if anything changed.
  bool tick(uint32_t nowMs);

  const Session* find(const char* id) const;
  size_t count() const;

  // Fill `out` with pointers to used sessions sorted by urgency, then most
  // recent event first. Returns the count.
  size_t sorted(const Session** out, size_t cap) const;

  // Number of sessions in waiting/approval/error (status bar "needs you").
  size_t attentionCount() const;

  // Bumped on every change, so the UI can detect updates cheaply.
  uint32_t version() const { return version_; }

 private:
  Session* findMut(const char* id);
  Session* allocate(uint32_t nowMs);
  void setState(Session& s, State st, uint32_t nowMs);
  void pushTool(Session& s, const char* tool, uint32_t nowMs);

  Session slots_[kMaxSessions];
  uint32_t version_ = 0;
};

// Bounded copy that always NUL-terminates and never splits a UTF-8 sequence.
void copyStr(char* dst, size_t cap, const char* src);

}  // namespace core
