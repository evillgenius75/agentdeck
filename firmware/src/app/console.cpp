#include "console.h"

#include "../net/portal.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <SD.h>

#include <vector>

#include "../api/server.h"
#include "../audio/mic.h"
#include "../board/board.h"
#include "../net/relay_client.h"
#include "../net/wifi_manager.h"
#include "../storage/config_store.h"
#include "../storage/logger.h"
#include "../storage/sdcard.h"
#include "../ui/ui.h"
#include "alerts.h"
#include "state.h"

namespace console {

static String s_line;

// Delete every file directly inside `dir` (no subfolders are expected).
// Caller holds the SPI mutex.
static int wipeDir(const char* dir) {
  std::vector<String> paths;
  if (File d = SD.open(dir)) {
    if (d.isDirectory()) {
      for (File f = d.openNextFile(); f; f = d.openNextFile()) {
        if (!f.isDirectory()) paths.push_back(f.path());
        f.close();
      }
    }
    d.close();
  }
  int n = 0;
  for (auto& p : paths) n += SD.remove(p) ? 1 : 0;
  return n;
}

static int wipeUserData() {
  xSemaphoreTake(board::spiMutex(), portMAX_DELAY);
  int n = wipeDir("/agentdeck/chats") + wipeDir("/agentdeck/replies") + wipeDir("/agentdeck/logs");
  xSemaphoreGive(board::spiMutex());
  return n;
}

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
    const char* vols[] = {"off", "low", "medium", "high"};
    out["volume"] = vols[(int)cfg.volume];
    out["quiet_start_min"] = cfg.quietStartMin;
    out["quiet_end_min"] = cfg.quietEndMin;
    out["brightness"] = cfg.brightness;
    out["screen_timeout_s"] = cfg.screenTimeoutS;
    out["muted"] = app::muted();
    out["quiet_now"] = alerts::inQuietHours();
    out["relay_url"] = cfg.relayUrl;
    out["relay_token_set"] = cfg.relayToken[0] != 0;  // never echo the token
    if (app::epochNow()) {
      time_t t = time(nullptr);
      struct tm lt;
      localtime_r(&t, &lt);
      out["minute_of_day"] = lt.tm_hour * 60 + lt.tm_min;
    }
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
  } else if (strcmp(cmd, "alert") == 0) {
    // Test hook (M3): {"cmd":"alert","kind":"waiting|approval|done|error"}
    core::Alert a = core::parseAlert(in["kind"] | "");
    out["ok"] = a != core::Alert::None;
    if (a != core::Alert::None) {
      out["source"] = alerts::source(a);
      out["sound"] = alerts::soundAllowed();
      ui::previewAlert(a);
    } else {
      out["error"] = "kind must be waiting, approval, done or error";
    }
  } else if (strcmp(cmd, "ap_test") == 0) {
    // v1.2 diagnostics: {"cmd":"ap_test","napt":true,"open":false,"dns":true,"classic_ip":false}
    portal::TestOpts o;
    o.napt = in["napt"] | true;
    o.open = in["open"] | false;
    o.dns = in["dns"] | true;
    o.classicIp = in["classic_ip"] | false;
    o.ht20 = in["ht20"] | true;
    o.legacy = in["legacy"] | false;
    portal::apTest(o);
    out["ok"] = true;
  } else if (strcmp(cmd, "portal_test") == 0) {
    // v1.2 test hook: pretend this Wi-Fi has a sign-in page (until the
    // pass-through is closed or the device restarts).
    portal::forceTestPortal();
    out["ok"] = true;
  } else if (strcmp(cmd, "hang") == 0) {
    // Test hook (M6, NFR-6): stop the loop so the watchdog resets the device.
    // Serial only (physical access); not on the HTTP API.
    out["ok"] = true;
    reply(out);
    Serial.flush();
    for (;;) {
    }
  } else if (strcmp(cmd, "chat") == 0) {
    // Test hook (M5e): {"cmd":"chat","message":"..."} sends through the normal
    // chat path; the reply shows on the chat screen. Used for memory checks.
    const char* m = in["message"] | "";
    out["ok"] = relay::send(m);
  } else if (strcmp(cmd, "mic_test") == 0) {
    // {"cmd":"mic_test","ms":3000}: RMS of each mic channel while you talk.
    uint32_t ms = in["ms"] | 3000;
    if (ms > 10000) ms = 10000;
    uint16_t l = 0, r = 0;
    out["ok"] = audio::mic::testLevels(ms, l, r);
    out["left"] = l;
    out["right"] = r;
  } else if (strcmp(cmd, "log") == 0) {
    // {"cmd":"log","bytes":N}: print the end of the live SD log, then reply.
    size_t bytes = in["bytes"] | 8192;
    if (bytes > 65536) bytes = 65536;
    Serial.println("----- log tail -----");
    out["ok"] = logger::tailToSerial(bytes);
    Serial.println("----- end -----");
  } else if (strcmp(cmd, "clean") == 0) {
    // v1.4.5: {"cmd":"clean"} deletes chat history, saved task replies and
    // logs from the SD card, then restarts so nothing in RAM refers to them.
    // Config (Wi-Fi, pairing token, relay), tones and NVS are kept.
    out["ok"] = sdcard::status() == sdcard::Status::Ok;
    out["removed"] = out["ok"] ? wipeUserData() : 0;
    reply(out);
    Serial.flush();
    delay(200);
    ESP.restart();
    return;
  } else if (strcmp(cmd, "set") == 0) {
    // Test hook (M3) until the M5 settings screen: volume / quiet hours /
    // brightness / screen timeout. Saved to SD + NVS.
    bool ok = true;
    if (in["volume"].is<const char*>()) {
      const char* v = in["volume"];
      const char* names[] = {"off", "low", "medium", "high"};
      bool found = false;
      for (int i = 0; i < 4; i++)
        if (strcmp(v, names[i]) == 0) cfg.volume = (core::Volume)i, found = true;
      ok &= found;
    }
    if (in["quiet_start"].is<const char*>()) cfg.quietStartMin = core::parseClock(in["quiet_start"]);
    if (in["quiet_end"].is<const char*>()) cfg.quietEndMin = core::parseClock(in["quiet_end"]);
    if (in["quiet_off"] | false) cfg.quietStartMin = cfg.quietEndMin = -1;
    if (in["brightness"].is<int>()) cfg.brightness = constrain((int)in["brightness"], 1, 16);
    if (in["screen_timeout_s"].is<int>()) cfg.screenTimeoutS = constrain((int)in["screen_timeout_s"], 0, 3600);
    // Chat relay (M5b): long tokens are easier to send over USB than to type.
    if (in["relay_url"].is<const char*>() || in["relay_token"].is<const char*>()) {
      const char* u = in["relay_url"] | cfg.relayUrl;
      const char* t = in["relay_token"] | cfg.relayToken;
      if (core::validRelayUrl(u) && core::validRelayToken(t)) {
        char ub[core::kRelayUrlLen], tb[core::kRelayTokenLen];
        snprintf(ub, sizeof(ub), "%s", u);
        snprintf(tb, sizeof(tb), "%s", t);
        memcpy(cfg.relayUrl, ub, sizeof(ub));
        memcpy(cfg.relayToken, tb, sizeof(tb));
      } else {
        ok = false;
      }
    }
    ok = ok && config_store::save(cfg);
    out["ok"] = ok;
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
