// v1.4.4 (audit S-1): when the approval and firmware prompts accept Y/N.
// Pure C++: no Arduino calls.
//
// Typing must never approve. A modal's keys arm only after kKeyQuietMs with
// no keypress (counted from the modal appearing and from every key since, so
// continuous typing never arms it). If the user was typing in the
// kTypingLockMs before the modal appeared, its keys also start locked: a
// deliberate trackball click unlocks them. Touch (tap to deny, 1 s hold to
// allow) is unaffected.
#pragma once
#include <stdint.h>

namespace core {

constexpr uint32_t kKeyQuietMs = 800;
constexpr uint32_t kTypingLockMs = 2000;

class KeyGuard {
 public:
  // Every keyboard key, anywhere, whether or not a modal is showing. Call it
  // after armed() for the same key, so the key itself is judged first.
  void noteKey(uint32_t now) {
    lastKey_ = now;
    anyKey_ = true;
  }
  // A (new) modal became visible. `textOpen`: a text field (chat, task,
  // reason, wizard) had the keyboard, so the user may be mid-sentence even
  // after a pause; v1.5.0 (re-audit N-13) starts locked then too.
  void onShow(uint32_t now, bool textOpen = false) {
    shown_ = now;
    locked_ = textOpen || (anyKey_ && (int32_t)(now - lastKey_) < (int32_t)kTypingLockMs);
  }
  // The screen woke: the modal only became visible now (keeps any lock).
  void restart(uint32_t now) { shown_ = now; }
  void unlock() { locked_ = false; }
  bool locked() const { return locked_; }
  bool armed(uint32_t now) const {
    if (locked_) return false;
    uint32_t ref = shown_;
    if (anyKey_ && (int32_t)(lastKey_ - ref) > 0) ref = lastKey_;
    return (int32_t)(now - ref) >= (int32_t)kKeyQuietMs;
  }

 private:
  uint32_t shown_ = 0;
  uint32_t lastKey_ = 0;
  bool anyKey_ = false;
  bool locked_ = false;
};

}  // namespace core
