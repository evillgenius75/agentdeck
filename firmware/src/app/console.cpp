#include "console.h"

#include <Arduino.h>
#include <ArduinoJson.h>

#include "../api/server.h"
#include "../net/wifi_manager.h"
#include "../storage/config_store.h"
#include "state.h"

namespace console {

static String s_line;

static void reply(const JsonDocument& d) {
  Serial.print("@@ ");
  serializeJson(d, Serial);
  Serial.println();
}

static void handle(const String& raw) {
  // Ignore anything before the first '{': when a host opens the port, the tty
  // can briefly echo our own log output back to us, leaving junk in the line.
  int start = raw.indexOf('{');
  if (start < 0) return;
  String line = raw.substring(start);
  JsonDocument in, out;
  if (deserializeJson(in, line) != DeserializationError::Ok) {
    out["ok"] = false;
    out["error"] = "bad json";
    reply(out);
    return;
  }
  const char* cmd = in["cmd"] | "";
  auto& cfg = app::config();

  if (strcmp(cmd, "info") == 0) {
    out["ok"] = true;
    out["version"] = AGENTDECK_VERSION;
    out["hostname"] = cfg.hostname;
    out["port"] = api::kPort;
    out["ip"] = wifi_manager::ip();
    out["wifi"] = wifi_manager::stateName(wifi_manager::state());
    out["token"] = cfg.token;
  } else if (strcmp(cmd, "wifi_add") == 0) {
    const char* ssid = in["ssid"] | "";
    const char* psk = in["psk"] | "";
    bool ok = core::upsertNetwork(cfg, ssid, psk) && config_store::save(cfg);
    out["ok"] = ok;
    if (ok) wifi_manager::reload();
    else out["error"] = "invalid ssid/psk or save failed";
  } else if (strcmp(cmd, "wifi_list") == 0) {
    out["ok"] = true;
    JsonArray a = out["networks"].to<JsonArray>();
    for (uint8_t i = 0; i < cfg.wifiCount; i++) a.add(cfg.wifi[i].ssid);  // never echo PSKs
  } else if (strcmp(cmd, "wifi_clear") == 0) {
    cfg.wifiCount = 0;
    memset(cfg.wifi, 0, sizeof(cfg.wifi));
    out["ok"] = config_store::save(cfg);
    wifi_manager::reload();
  } else {
    out["ok"] = false;
    out["error"] = "unknown cmd";
  }
  reply(out);
}

void loop() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      if (s_line.length()) handle(s_line);
      s_line = "";
    } else if (s_line.length() < 512) {
      s_line += c;
    }
  }
}

}  // namespace console
