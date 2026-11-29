// Firmware update flow (M6, PRD FR-9.1). Pure C++ (native tests); app/ota
// does the flash writes. An upload never installs by itself: it waits for a
// deliberate action on the device (Y key or a 1 s hold), else it's discarded.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

enum class OtaState : uint8_t { Idle, Receiving, Awaiting, Installing, Declined, Failed };
const char* otaStateName(OtaState s);

constexpr uint32_t kOtaConfirmMs = 120000;  // prompt stays up 2 minutes
constexpr size_t kOtaVersionLen = 32;
constexpr size_t kOtaReasonLen = 64;

class OtaFlow {
 public:
  // An upload starts. False if another is in progress or waiting for you.
  bool begin(size_t bytes, const char* version);
  // The upload finished (ok = image written and verified).
  void uploaded(bool ok, const char* reason, uint32_t now);
  bool confirm(uint32_t now);  // Awaiting -> Installing (caller sets boot partition)
  void decline();              // Awaiting -> Declined
  void tick(uint32_t now);     // Awaiting too long -> Declined

  OtaState state() const { return state_; }
  bool waiting() const { return state_ == OtaState::Awaiting; }
  size_t bytes() const { return bytes_; }
  const char* version() const { return version_; }
  const char* reason() const { return reason_; }
  uint32_t shownMs() const { return since_; }

 private:
  OtaState state_ = OtaState::Idle;
  size_t bytes_ = 0;
  uint32_t since_ = 0;
  char version_[kOtaVersionLen] = "";
  char reason_[kOtaReasonLen] = "";
};

// A freshly installed image is kept (rollback cancelled) once it has run the
// UI for 30 s with Wi-Fi up, or for 90 s regardless (no Wi-Fi isn't the
// firmware's fault). Anything that crashes or hangs earlier rolls back.
// P-8: it must also have actually served: the API server started, the UI
// loop ran at least kOtaMinLoops times, and no loop pass took kOtaMaxLoopMs.
constexpr uint32_t kOtaHealthyWifiMs = 30000;
constexpr uint32_t kOtaHealthyAnyMs = 90000;
constexpr uint32_t kOtaMinLoops = 200;
constexpr uint32_t kOtaMaxLoopMs = 5000;
struct OtaSelfCheck {
  uint32_t loops;      // loop() passes since boot
  uint32_t loopMaxMs;  // longest loop() pass
  bool apiUp;          // the device API server is listening
};
bool otaHealthy(uint32_t uptimeMs, bool wifiConnected, const OtaSelfCheck& check);

// v1.4.4 (audit SEC-2): network updates are signed. tools/ota.py signs, with
// ECDSA P-256 / SHA-256, this message, so the version label shown on the
// device is the signer's, not the uploader's:
//   "agentdeck-ota\n" + version + "\n" + sha256hex(image)
bool otaSignedMessage(const char* version, const char* imageSha256Hex, char* out, size_t cap);
// Numeric compare of dotted versions ("1.4.10" > "1.4.9"); anything after the
// numbers ("-bad") is ignored. -1, 0 or 1.
int compareVersions(const char* a, const char* b);

}  // namespace core
