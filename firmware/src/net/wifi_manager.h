// Wi-Fi join/reconnect, mDNS and NTP (PRD FR-1).
#pragma once
#include <Arduino.h>

namespace wifi_manager {

enum class State : uint8_t { NoNetworks, Connecting, Connected, Backoff };

void begin();
// Call often from the main loop; drives the connect/backoff state machine.
void loop();

State state();
const char* stateName(State s);
String ssid();
String ip();
int rssi();
// 0-4 bars from RSSI.
int bars();
bool timeSynced();

// Saved networks changed (e.g. from the serial console): restart the cycle.
void reload();

// ---- setup wizard support (FR-4.7) ----
struct ScanResult {
  char ssid[33];
  int rssi;
  bool open;
};
// Pause the connect cycle and start an async scan.
void startScan();
// True while a scan is running.
bool scanning();
// Results of the last scan: de-duplicated, hidden networks dropped,
// strongest first. Returns the count.
size_t scanResults(ScanResult* out, size_t cap);
// Try this saved network right away (alone); afterwards the normal cycle
// resumes. Also ends scan mode.
void connectNow(const char* ssid);
// Leave scan mode without connecting (normal cycle resumes).
void resume();
// Why the last attempt failed: "wrong password", "network not found",
// "timed out", or "" if it didn't fail.
const char* lastFailure();

}  // namespace wifi_manager
