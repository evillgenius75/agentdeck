#include "config.h"

#include <ArduinoJson.h>
#include <stdio.h>
#include <string.h>

#include "session_store.h"  // copyStr

namespace core {

bool validModel(const char* m) {
  if (!m) return false;
  size_t n = strlen(m);
  if (n >= kModelLen) return false;
  for (size_t i = 0; i < n; i++) {
    char ch = m[i];
    bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ((ch == '.' || ch == '-') && i > 0);
    if (!ok) return false;
  }
  return true;
}

void setDefaults(Config& c) {
  memset(&c, 0, sizeof(c));
  copyStr(c.hostname, sizeof(c.hostname), "agentdeck");
  copyStr(c.timezone, sizeof(c.timezone), "UTC0");
  c.volume = Volume::Medium;
  c.quietStartMin = -1;
  c.quietEndMin = -1;
  c.brightness = 12;
  c.screenTimeoutS = 300;
  c.legacyStatusEnabled = false;  // v1.5.0 (re-audit N-5): opt-in
  c.hubEnabled = true;
}

int16_t parseClock(const char* s) {
  if (!s) return -1;
  int h, m;
  char extra;
  if (sscanf(s, "%d:%d%c", &h, &m, &extra) != 2) return -1;
  if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
  return (int16_t)(h * 60 + m);
}

static bool validHostname(const char* h) {
  size_t n = strlen(h);
  if (n == 0 || n >= kHostnameLen) return false;
  for (size_t i = 0; i < n; i++) {
    char ch = h[i];
    bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-';
    if (!ok) return false;
  }
  return h[0] != '-' && h[n - 1] != '-';
}

bool validRelayUrl(const char* u) {
  if (!u) return false;
  size_t n = strlen(u);
  if (n == 0) return true;
  if (n >= kRelayUrlLen) return false;
  bool https = strncmp(u, "https://", 8) == 0, http = strncmp(u, "http://", 7) == 0;
  if (!https && !http) return false;
  const char* host = u + (https ? 8 : 7);
  if (!*host || *host == '/') return false;
  for (const char* p = u; *p; p++)
    if (*p <= ' ' || *p >= 0x7f) return false;
  return true;
}

bool validRelayToken(const char* t) {
  if (!t) return false;
  size_t n = strlen(t);
  if (n >= kRelayTokenLen) return false;
  for (size_t i = 0; i < n; i++)
    if (t[i] <= ' ' || t[i] >= 0x7f) return false;
  return true;
}

static const char* const kVolumeNames[] = {"off", "low", "medium", "high"};

int pickConfigCopy(bool sdOk, uint32_t sdGen, bool nvsOk, uint32_t nvsGen) {
  if (sdOk && (!nvsOk || sdGen >= nvsGen)) return 1;
  return nvsOk ? 2 : 0;
}

bool parseConfig(const char* json, size_t len, Config& c) {
  setDefaults(c);
  JsonDocument doc;
  if (deserializeJson(doc, json, len) != DeserializationError::Ok || !doc.is<JsonObject>()) return false;
  JsonObjectConst o = doc.as<JsonObjectConst>();

  for (JsonObjectConst n : o["wifi"].as<JsonArrayConst>()) {
    if (c.wifiCount >= kMaxNetworks) break;
    const char* ssid = n["ssid"] | "";
    const char* psk = n["psk"] | "";
    if (!*ssid || strlen(ssid) >= kSsidLen || strlen(psk) >= kPskLen) continue;
    WifiNetwork& w = c.wifi[c.wifiCount++];
    copyStr(w.ssid, sizeof(w.ssid), ssid);
    copyStr(w.psk, sizeof(w.psk), psk);
    w.lastSuccess = n["last_success"] | 0u;
  }

  const char* token = o["token"] | "";
  if (strlen(token) == kTokenLen - 1) copyStr(c.token, sizeof(c.token), token);

  const char* host = o["hostname"] | "";
  if (validHostname(host)) copyStr(c.hostname, sizeof(c.hostname), host);

  const char* tz = o["timezone"] | "";
  if (*tz && strlen(tz) < kTimezoneLen) copyStr(c.timezone, sizeof(c.timezone), tz);

  const char* vol = o["volume"] | "";
  for (uint8_t i = 0; i < 4; i++)
    if (strcmp(vol, kVolumeNames[i]) == 0) c.volume = (Volume)i;

  int16_t qs = parseClock(o["quiet_hours"]["start"] | "");
  int16_t qe = parseClock(o["quiet_hours"]["end"] | "");
  if (qs >= 0 && qe >= 0 && qs != qe) {
    c.quietStartMin = qs;
    c.quietEndMin = qe;
  }

  int b = o["brightness"] | -1;
  if (b >= 1 && b <= 16) c.brightness = (uint8_t)b;

  int st = o["screen_timeout_s"] | -1;
  if (st >= 0 && st <= 3600) c.screenTimeoutS = (uint16_t)st;

  // v1.5.0 (N-5): a new key, so devices that saved the old default (true)
  // fall back to off.
  if (o["legacy_status"].is<bool>()) c.legacyStatusEnabled = o["legacy_status"];
  if (o["hub_enabled"].is<bool>()) c.hubEnabled = o["hub_enabled"];
  if (validModel(o["chat_model"] | "")) copyStr(c.chatModel, sizeof(c.chatModel), o["chat_model"] | "");
  if (validModel(o["task_model"] | "")) copyStr(c.taskModel, sizeof(c.taskModel), o["task_model"] | "");
  c.gen = o["gen"].is<uint32_t>() ? o["gen"].as<uint32_t>() : 0;

  const char* ru = o["relay"]["url"] | "";
  const char* rt = o["relay"]["token"] | "";
  if (validRelayUrl(ru) && validRelayToken(rt)) {
    copyStr(c.relayUrl, sizeof(c.relayUrl), ru);
    copyStr(c.relayToken, sizeof(c.relayToken), rt);
  }
  return true;
}

void applyPreferences(Config& dst, const Config& src) {
  copyStr(dst.hostname, sizeof(dst.hostname), src.hostname);
  copyStr(dst.timezone, sizeof(dst.timezone), src.timezone);
  dst.volume = src.volume;
  dst.quietStartMin = src.quietStartMin;
  dst.quietEndMin = src.quietEndMin;
  dst.brightness = src.brightness;
  dst.screenTimeoutS = src.screenTimeoutS;
  dst.legacyStatusEnabled = src.legacyStatusEnabled;
  dst.hubEnabled = src.hubEnabled;
  copyStr(dst.chatModel, sizeof(dst.chatModel), src.chatModel);
  copyStr(dst.taskModel, sizeof(dst.taskModel), src.taskModel);
}

bool hasSecrets(const Config& c) {
  if (c.token[0] || c.relayUrl[0] || c.relayToken[0]) return true;
  for (uint8_t i = 0; i < c.wifiCount; i++)
    if (c.wifi[i].psk[0]) return true;
  return false;
}

size_t serializeConfig(const Config& c, char* buf, size_t cap, bool pretty, bool withSecrets) {
  JsonDocument doc;
  if (withSecrets) {
    JsonArray nets = doc["wifi"].to<JsonArray>();
    for (uint8_t i = 0; i < c.wifiCount; i++) {
      JsonObject n = nets.add<JsonObject>();
      n["ssid"] = c.wifi[i].ssid;
      n["psk"] = c.wifi[i].psk;
      n["last_success"] = c.wifi[i].lastSuccess;
    }
    doc["token"] = c.token;
  } else {
    doc["secrets"] = "kept on the device (Wi-Fi, pairing and relay are set there or over USB)";
  }
  doc["hostname"] = c.hostname;
  doc["timezone"] = c.timezone;
  doc["volume"] = kVolumeNames[(uint8_t)c.volume];
  if (c.quietStartMin >= 0) {
    char s[16], e[16];  // sized for any int16 so -Wformat-truncation stays quiet
    snprintf(s, sizeof(s), "%02d:%02d", c.quietStartMin / 60, c.quietStartMin % 60);
    snprintf(e, sizeof(e), "%02d:%02d", c.quietEndMin / 60, c.quietEndMin % 60);
    doc["quiet_hours"]["start"] = s;
    doc["quiet_hours"]["end"] = e;
  } else {
    doc["quiet_hours"] = nullptr;
  }
  doc["brightness"] = c.brightness;
  doc["screen_timeout_s"] = c.screenTimeoutS;
  doc["legacy_status"] = c.legacyStatusEnabled;
  doc["hub_enabled"] = c.hubEnabled;
  doc["chat_model"] = c.chatModel;
  doc["task_model"] = c.taskModel;
  doc["gen"] = c.gen;
  if (withSecrets && c.relayUrl[0]) {
    doc["relay"]["url"] = c.relayUrl;
    doc["relay"]["token"] = c.relayToken;
  }

  size_t need = pretty ? measureJsonPretty(doc) : measureJson(doc);
  if (need + 1 > cap) return 0;
  return pretty ? serializeJsonPretty(doc, buf, cap) : serializeJson(doc, buf, cap);
}

bool upsertNetwork(Config& c, const char* ssid, const char* psk) {
  if (!ssid || !*ssid || strlen(ssid) >= kSsidLen || !psk || strlen(psk) >= kPskLen) return false;
  for (uint8_t i = 0; i < c.wifiCount; i++) {
    if (strcmp(c.wifi[i].ssid, ssid) == 0) {
      copyStr(c.wifi[i].psk, sizeof(c.wifi[i].psk), psk);
      return true;
    }
  }
  if (c.wifiCount < kMaxNetworks) {
    WifiNetwork& w = c.wifi[c.wifiCount++];
    copyStr(w.ssid, sizeof(w.ssid), ssid);
    copyStr(w.psk, sizeof(w.psk), psk);
    w.lastSuccess = 0;
    return true;
  }
  // Full: replace the least recently successful network.
  uint8_t victim = 0;
  for (uint8_t i = 1; i < c.wifiCount; i++)
    if (c.wifi[i].lastSuccess < c.wifi[victim].lastSuccess) victim = i;
  copyStr(c.wifi[victim].ssid, sizeof(c.wifi[victim].ssid), ssid);
  copyStr(c.wifi[victim].psk, sizeof(c.wifi[victim].psk), psk);
  c.wifi[victim].lastSuccess = 0;
  return true;
}

void markNetworkSuccess(Config& c, uint8_t index) {
  if (index >= c.wifiCount) return;
  uint32_t maxSeen = 0;
  for (uint8_t i = 0; i < c.wifiCount; i++)
    if (c.wifi[i].lastSuccess > maxSeen) maxSeen = c.wifi[i].lastSuccess;
  if (c.wifi[index].lastSuccess != maxSeen || maxSeen == 0) c.wifi[index].lastSuccess = maxSeen + 1;
}

size_t networkOrder(const Config& c, uint8_t* out) {
  size_t n = c.wifiCount;
  for (uint8_t i = 0; i < n; i++) out[i] = i;
  // Most recent success first; never-connected networks keep config order.
  for (size_t i = 1; i < n; i++) {
    uint8_t x = out[i];
    size_t j = i;
    while (j > 0 && c.wifi[out[j - 1]].lastSuccess < c.wifi[x].lastSuccess) {
      out[j] = out[j - 1];
      j--;
    }
    out[j] = x;
  }
  return n;
}

void generateToken(char* token, uint32_t (*rand32)()) {
  static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
  const uint32_t n = sizeof(kAlphabet) - 1;  // 62
  for (size_t i = 0; i < kTokenLen - 1; i++) {
    uint32_t r;
    // Rejection sampling avoids modulo bias.
    do { r = rand32(); } while (r >= (0xFFFFFFFFu / n) * n);
    token[i] = kAlphabet[r % n];
  }
  token[kTokenLen - 1] = 0;
}

}  // namespace core
