#include "ota.h"

#include "session_store.h"  // copyStr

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

}  // namespace core
