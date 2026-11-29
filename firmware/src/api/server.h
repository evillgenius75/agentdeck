// Async HTTP API on port 8080 (PRD FR-2).
#pragma once
#include <ArduinoJson.h>
#include <stdint.h>

namespace api {

constexpr uint16_t kPort = 8080;

void begin();
// The server is listening (the OTA self-check, P-8).
bool started();

// Answer finished long-polls. Call often from the UI task.
void loop();

// The /api/v1/health document (also sent to the relay hub, v1.1).
void writeHealth(JsonDocument& d);

// Counters for the status screen / health.
uint32_t requestCount();
uint32_t authFailures();

}  // namespace api
