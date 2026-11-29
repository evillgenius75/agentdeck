// Firmware update over Wi-Fi (M6, PRD FR-9.1).
//   HTTP (async_tcp task): upload*() stream the image into the inactive app
//   partition and verify it. Nothing is installed yet.
//   UI task: the device asks "Install firmware X?"; only a Y keypress or a 1 s
//   hold confirms (same rule as approvals). Then the boot partition is set and
//   the device restarts. A new image boots "pending verify"; loop() marks it
//   good once it has proven healthy (core::otaHealthy), otherwise the
//   bootloader rolls back to the previous image.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../core/approvals.h"
#include "../core/ota.h"

namespace ota {

void begin();  // boot: notice a finished update or a rollback

// HTTP side. start() returns false (and fills err) if it can't take the upload.
// v1.4.4 (SEC-2): `sigB64` is the base64 DER ECDSA signature from
// tools/ota.py over core::otaSignedMessage(version, sha256(image)); an image
// that doesn't verify against the built-in public key is never offered.
bool uploadStart(size_t total, const char* version, const char* md5hex, const char* sigB64, char* err,
                 size_t errLen);
bool uploadChunk(const uint8_t* data, size_t len);
void uploadFinish();                  // all bytes received: verify
void uploadAbort(const char* reason);  // connection dropped etc.
bool verifying();                     // v1.4.4: all bytes in, signature check running

core::OtaState state();
void info(char* version, size_t vlen, size_t* bytes, char* reason, size_t rlen);

// UI side.
bool waiting();                         // prompt should be shown
bool olderThanRunning();                // v1.4.4: a downgrade: Install needs the 1 s hold, no key
uint32_t waitingSinceMs();
bool confirm(core::DecidedVia via);     // install + restart soon
void decline(core::DecidedVia via);
void loop(uint32_t now);                // timeouts, restart, mark healthy

bool pendingVerify();                   // running image not yet confirmed good
const char* runningPartition();
const char* rolledBackFrom();           // version that failed to boot, or ""
const char* justInstalled();            // version confirmed good this boot, or ""

}  // namespace ota
