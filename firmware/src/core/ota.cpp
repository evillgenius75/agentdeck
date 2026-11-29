#include "ota.h"

#include "session_store.h"  // copyStr

#include <stdio.h>

namespace core {

const char* otaStateName(OtaState s) {
  switch (s) {
    case OtaState::Idle: return "idle";
    case OtaState::Receiving: return "receiving";
    case OtaState::Awaiting: return "awaiting_confirmation";
    case OtaState::Installing: return "installing";
    case OtaState::Declined: return "declined";
    case OtaState::Failed: return "failed";
  }
  return "?";
}

bool OtaFlow::begin(size_t bytes, const char* version) {
  if (state_ == OtaState::Receiving || state_ == OtaState::Awaiting || state_ == OtaState::Installing) return false;
  state_ = OtaState::Receiving;
  bytes_ = bytes;
  copyStr(version_, sizeof(version_), version && *version ? version : "unknown");
  reason_[0] = 0;
  return true;
}

void OtaFlow::uploaded(bool ok, const char* reason, uint32_t now) {
  if (state_ != OtaState::Receiving) return;
  state_ = ok ? OtaState::Awaiting : OtaState::Failed;
  since_ = now;
  copyStr(reason_, sizeof(reason_), ok ? "" : (reason ? reason : "upload failed"));
}

bool OtaFlow::confirm(uint32_t now) {
  if (state_ != OtaState::Awaiting || (int32_t)(now - since_) >= (int32_t)kOtaConfirmMs) return false;
  state_ = OtaState::Installing;
  return true;
}

void OtaFlow::decline() {
  if (state_ == OtaState::Awaiting) state_ = OtaState::Declined;
}

void OtaFlow::tick(uint32_t now) {
  if (state_ == OtaState::Awaiting && (int32_t)(now - since_) >= (int32_t)kOtaConfirmMs) {
    state_ = OtaState::Declined;
    copyStr(reason_, sizeof(reason_), "not confirmed on the device in time");
  }
}

bool otaHealthy(uint32_t uptimeMs, bool wifiConnected, const OtaSelfCheck& check) {
  if (!check.apiUp || check.loops < kOtaMinLoops || check.loopMaxMs >= kOtaMaxLoopMs) return false;
  return (wifiConnected && uptimeMs >= kOtaHealthyWifiMs) || uptimeMs >= kOtaHealthyAnyMs;
}

bool otaSignedMessage(const char* version, const char* imageSha256Hex, char* out, size_t cap) {
  int n = snprintf(out, cap, "agentdeck-ota\n%s\n%s", version ? version : "", imageSha256Hex ? imageSha256Hex : "");
  return n > 0 && (size_t)n < cap;
}

int compareVersions(const char* a, const char* b) {
  for (int i = 0; i < 4; i++) {
    unsigned long x = 0, y = 0;
    while (a && *a >= '0' && *a <= '9') x = x * 10 + (unsigned long)(*a++ - '0');
    while (b && *b >= '0' && *b <= '9') y = y * 10 + (unsigned long)(*b++ - '0');
    if (x != y) return x < y ? -1 : 1;
    bool moreA = a && *a == '.', moreB = b && *b == '.';
    if (!moreA && !moreB) return 0;
    if (moreA) a++;
    if (moreB) b++;
  }
  return 0;
}

}  // namespace core
