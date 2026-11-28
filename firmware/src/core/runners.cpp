#include "runners.h"

#include <ArduinoJson.h>
#include <string.h>

#include "session_store.h"  // copyStr

namespace core {

size_t parseRunners(const char* json, size_t len, Runner* out, size_t cap) {
  if (!json || !out || !cap) return 0;
  JsonDocument d;
  if (deserializeJson(d, json, len) != DeserializationError::Ok) return 0;
  JsonArrayConst arr = d["runners"].as<JsonArrayConst>();
  if (arr.isNull()) return 0;
  size_t n = 0;
  for (JsonVariantConst v : arr) {
    if (n >= cap) break;
    if (!v.is<JsonObjectConst>()) continue;
    if (v["online"].is<bool>() && !v["online"].as<bool>()) continue;
    const char* name = v["name"] | "";
    if (!*name) continue;
    Runner& r = out[n];
    memset(&r, 0, sizeof(r));
    copyStr(r.name, sizeof(r.name), name);
    r.legacy = v["legacy"] | false;
    for (JsonVariantConst p : v["projects"].as<JsonArrayConst>()) {
      if (r.projectCount >= kMaxRunnerProjects) break;
      const char* pn = p.is<const char*>() ? p.as<const char*>() : "";
      if (!pn || !*pn) continue;
      copyStr(r.projects[r.projectCount++], sizeof(r.projects[0]), pn);
    }
    n++;
  }
  return n;
}

}  // namespace core
