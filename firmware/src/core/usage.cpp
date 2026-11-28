#include "usage.h"

#include <stdio.h>
#include <string.h>

namespace core {

const UsageWindow* findWindow(const Usage& u, const char* name) {
  for (uint8_t i = 0; i < u.n; i++)
    if (!strcmp(u.w[i].name, name)) return &u.w[i];
  return nullptr;
}

const char* windowLabel(const char* name, char* buf, size_t cap) {
  if (!strcmp(name, "five_hour")) return "Current session";
  if (!strcmp(name, "seven_day")) return "This week (all models)";
  static const char kPrefix[] = "seven_day_";
  if (!strncmp(name, kPrefix, sizeof(kPrefix) - 1) && name[sizeof(kPrefix) - 1]) {
    const char* m = name + sizeof(kPrefix) - 1;
    snprintf(buf, cap, "This week (%c%s)", (m[0] >= 'a' && m[0] <= 'z') ? m[0] - 32 : m[0], m + 1);
    for (char* p = buf; *p; p++)
      if (*p == '_') *p = ' ';
    return buf;
  }
  snprintf(buf, cap, "%s", name);
  return buf;
}

uint8_t usageLevel(uint8_t pct) { return pct >= 90 ? 2 : pct >= 70 ? 1 : 0; }

const UsageWindow* crossedHigh(const Usage& before, const Usage& after) {
  if (!after.valid) return nullptr;
  for (uint8_t i = 0; i < after.n; i++) {
    if (after.w[i].pct < 90) continue;
    const UsageWindow* old = before.valid ? findWindow(before, after.w[i].name) : nullptr;
    if (!old || old->pct < 90) return &after.w[i];
  }
  return nullptr;
}

}  // namespace core
