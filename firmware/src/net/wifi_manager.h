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

}  // namespace wifi_manager
