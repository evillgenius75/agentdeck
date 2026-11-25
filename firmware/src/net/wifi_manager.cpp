#include "wifi_manager.h"

#include <ESPmDNS.h>
#include <WiFi.h>
#include <esp_sntp.h>

#include "../api/server.h"
#include "../app/state.h"
#include "../storage/config_store.h"

namespace wifi_manager {

static constexpr uint32_t kAttemptMs = 12000;
static const uint32_t kBackoffMs[] = {1000, 2000, 4000, 8000};  // FR-1.2

static State s_state = State::NoNetworks;
static uint8_t s_order[core::kMaxNetworks];
static size_t s_orderCount = 0;
static size_t s_orderPos = 0;
static uint8_t s_current = 0;
static uint32_t s_stateSince = 0;
static uint8_t s_backoffStep = 0;
static volatile bool s_gotIp = false;
static volatile bool s_lostIp = false;
static bool s_mdnsUp = false;

static void setState(State s) {
  if (s_state != s) {
    s_state = s;
    app::notify(app::Change::Network);
  }
  s_stateSince = millis();
}

static void onEvent(WiFiEvent_t ev, WiFiEventInfo_t) {
  if (ev == ARDUINO_EVENT_WIFI_STA_GOT_IP) s_gotIp = true;
  if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED || ev == ARDUINO_EVENT_WIFI_STA_LOST_IP) s_lostIp = true;
}

static void startAttempt() {
  const auto& cfg = app::config();
  s_current = s_order[s_orderPos];
  const auto& net = cfg.wifi[s_current];
  Serial.printf("[wifi] connecting to \"%s\"\n", net.ssid);
  WiFi.disconnect(false, false);
  WiFi.begin(net.ssid, net.psk);
  setState(State::Connecting);
}

static void restartCycle() {
  s_orderCount = core::networkOrder(app::config(), s_order);
  s_orderPos = 0;
  if (s_orderCount == 0) {
    setState(State::NoNetworks);
    return;
  }
  startAttempt();
}

static void onConnected() {
  auto& cfg = app::config();
  uint32_t before = cfg.wifi[s_current].lastSuccess;
  core::markNetworkSuccess(cfg, s_current);
  if (cfg.wifi[s_current].lastSuccess != before) config_store::save(cfg);
  s_backoffStep = 0;

  if (!s_mdnsUp) {
    s_mdnsUp = MDNS.begin(cfg.hostname);
    if (s_mdnsUp) {
      MDNS.addService("agentdeck", "tcp", api::kPort);  // FR-1.3
      MDNS.addService("http", "tcp", api::kPort);
      MDNS.addServiceTxt("agentdeck", "tcp", "api", "v1");
      MDNS.addServiceTxt("agentdeck", "tcp", "version", AGENTDECK_VERSION);
    }
  }
  configTzTime(cfg.timezone, "pool.ntp.org", "time.google.com");  // FR-1.4
  Serial.printf("[wifi] connected: %s  ip %s  rssi %d  http://%s.local:%u\n", WiFi.SSID().c_str(),
                WiFi.localIP().toString().c_str(), WiFi.RSSI(), cfg.hostname, api::kPort);
  setState(State::Connected);
}

void begin() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(app::config().hostname);
  WiFi.setAutoReconnect(false);  // we run our own backoff
  WiFi.persistent(false);
  WiFi.onEvent(onEvent);
  restartCycle();
}

void reload() {
  s_backoffStep = 0;
  restartCycle();
}

void loop() {
  uint32_t now = millis();
  if (s_gotIp) {
    s_gotIp = false;
    if (s_state != State::Connected) onConnected();
  }
  if (s_lostIp) {
    s_lostIp = false;
    if (s_state == State::Connected) {
      Serial.println("[wifi] connection lost");
      uint32_t wait = kBackoffMs[s_backoffStep];
      Serial.printf("[wifi] retry in %lu ms\n", (unsigned long)wait);
      setState(State::Backoff);
    }
  }

  switch (s_state) {
    case State::NoNetworks:
      break;
    case State::Connecting:
      if (now - s_stateSince > kAttemptMs) {
        Serial.printf("[wifi] \"%s\" timed out\n", app::config().wifi[s_current].ssid);
        if (++s_orderPos < s_orderCount) {
          startAttempt();
        } else {
          s_orderPos = 0;
          setState(State::Backoff);
          Serial.printf("[wifi] all networks failed; retry in %lu ms\n", (unsigned long)kBackoffMs[s_backoffStep]);
        }
      }
      break;
    case State::Backoff:
      if (now - s_stateSince >= kBackoffMs[s_backoffStep]) {
        if (s_backoffStep < 3) s_backoffStep++;
        restartCycle();
      }
      break;
    case State::Connected:
      break;
  }
}

State state() { return s_state; }

const char* stateName(State s) {
  switch (s) {
    case State::NoNetworks: return "no networks";
    case State::Connecting: return "connecting";
    case State::Connected: return "connected";
    case State::Backoff: return "retrying";
  }
  return "?";
}

String ssid() { return s_state == State::Connected ? WiFi.SSID() : String(); }
String ip() { return s_state == State::Connected ? WiFi.localIP().toString() : String(); }
int rssi() { return s_state == State::Connected ? WiFi.RSSI() : 0; }

int bars() {
  if (s_state != State::Connected) return 0;
  int r = WiFi.RSSI();
  if (r >= -55) return 4;
  if (r >= -65) return 3;
  if (r >= -75) return 2;
  return 1;
}

bool timeSynced() { return app::epochNow() != 0; }

}  // namespace wifi_manager
