// Rolling logs on the SD card (PRD FR-8.4): /agentdeck/logs/agentdeck.log,
// rolled at 1 MB, keeping 10 files. Lines go to Serial immediately and are
// buffered in PSRAM; flush() (UI task only) writes them to the card, so SD
// access stays on one task.
#pragma once
#include <stddef.h>

namespace logger {

constexpr size_t kMaxFileBytes = 1024 * 1024;
constexpr int kKeepFiles = 10;  // the live file + 9 rolled ones

void begin();

// printf-style log line (a trailing newline is added if missing). Safe from
// any task.
void printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Write buffered lines to the SD card. Call from the UI task every few seconds.
void flush();

// Append to `path`, rolling it to path.1 ... path.9 (before the extension)
// when it would exceed kMaxFileBytes. UI task only. Returns false on error.
bool appendRolling(const char* path, const char* data, size_t len);

// Print the last `bytes` of the live log file to Serial (flushes first).
// UI task only. Returns false if the card or file isn't available.
bool tailToSerial(size_t bytes);

}  // namespace logger
