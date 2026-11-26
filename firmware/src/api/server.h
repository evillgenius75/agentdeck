// Async HTTP API on port 8080 (PRD FR-2).
#pragma once
#include <stdint.h>

namespace api {

constexpr uint16_t kPort = 8080;

void begin();

// Answer finished long-polls. Call often from the UI task.
void loop();

// Counters for the status screen / health.
uint32_t requestCount();
uint32_t authFailures();

}  // namespace api
