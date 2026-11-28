// Plan usage limits (v1.4, PRD FR-15): what the hub streams to the device as
// {"type":"usage","age_s","host","windows":[{"name","pct","resets_at"}]},
// from Claude Code's status line on any of your computers. Pure C++.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

constexpr size_t kMaxUsageWindows = 8;

struct UsageWindow {
  char name[24];      // "five_hour", "seven_day", "seven_day_opus", ...
  uint8_t pct;        // 0..100 used
  uint32_t resetsAt;  // epoch seconds (0 = unknown)
};

struct Usage {
  bool valid;
  UsageWindow w[kMaxUsageWindows];
  uint8_t n;
  uint32_t ageS;      // how old the numbers were when the hub sent them
  char host[32];      // the computer whose Claude Code reported them
};

const UsageWindow* findWindow(const Usage& u, const char* name);
// "Current session", "This week (all models)", "This week (Opus)", or the raw name.
const char* windowLabel(const char* name, char* buf, size_t cap);
// 0: under 70%, 1: under 90%, 2: 90% or more (ring colour, warnings).
uint8_t usageLevel(uint8_t pct);
// A window that reached 90% in `after` but was below it in `before`, or nullptr.
const UsageWindow* crossedHigh(const Usage& before, const Usage& after);

}  // namespace core
