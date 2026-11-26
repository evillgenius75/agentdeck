#include "wifi_manager.h"

#include <ESPmDNS.h>
#include <WiFi.h>
#include <esp_sntp.h>

#include <utility>

#include "../api/server.h"
#include "../app/state.h"
#include "../storage/config_store.h"
#include "../storage/logger.h"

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
static bool s_scanMode = false;
static volatile uint8_t s_discReason = 0;
static const char* s_lastFailure = "";
static ScanResult s_results[24];
static size_t s_resultCount = 0;

static void setState(State s) {
  if (s_state != s) {
    s_state = s;
    app::notify(app::Change::Network);
  }
  s_stateSince = millis();
}

static void onEvent(WiFiEvent_t ev, WiFiEventInfo_t info) {
  if (ev == ARDUINO_EVENT_WIFI_STA_GOT_IP) s_gotIp = true;
  if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) s_discReason = info.wifi_sta_disconnected.reason;
  if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED || ev == ARDUINO_EVENT_WIFI_STA_LOST_IP) s_lostIp = true;
}

// Disconnect reasons that mean "this attempt won't succeed", so we can fail
// fast instead of waiting for the 12 s timeout.
static const char* failureFor(uint8_t reason) {
  switch (reason) {
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
      return "wrong password";
    case WIFI_REASON_NO_AP_FOUND:
      return "network not found";
    default:
      return nullptr;
  }
}

static void startAttempt() {
  const auto& cfg = app::config();
  s_current = s_order[s_orderPos];
  const auto& net = cfg.wifi[s_current];
  logger::printf("[wifi] connecting to \"%s\"\n", net.ssid);
  WiFi.disconnect(false, false);
  s_discReason = 0;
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
  logger::printf("[wifi] connected: %s  ip %s  rssi %d  http://%s.local:%u\n", WiFi.SSID().c_str(),
                WiFi.localIP().toString().c_str(), WiFi.RSSI(), cfg.hostname, api::kPort);
  s_lastFailure = "";
  setState(State::Connected);
}

static void attemptFailed(const char* why) {
  s_lastFailure = why;
  logger::printf("[wifi] \"%s\" failed: %s", app::config().wifi[s_current].ssid, why);
  if (++s_orderPos < s_orderCount) {
    startAttempt();
  } else {
    s_orderPos = 0;
    setState(State::Backoff);
    logger::printf("[wifi] all networks failed; retry in %lu ms", (unsigned long)kBackoffMs[s_backoffStep]);
  }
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
  if (s_scanMode) {
    // Scan in progress: no connect attempts, but still notice a lost link.
    if (s_lostIp && s_state == State::Connected) {
      s_lostIp = false;
      setState(State::Backoff);
    }
    return;
  }
  if (s_gotIp) {
    s_gotIp = false;
    if (s_state != State::Connected) onConnected();
  }
  if (s_lostIp) {
    s_lostIp = false;
    if (s_state == State::Connected) {
      logger::printf("[wifi] connection lost");
      uint32_t wait = kBackoffMs[s_backoffStep];
      logger::printf("[wifi] retry in %lu ms\n", (unsigned long)wait);
      setState(State::Backoff);
    }
  }

  switch (s_state) {
    case State::NoNetworks:
      break;
    case State::Connecting: {
      const char* why = failureFor(s_discReason);
      if (why) attemptFailed(why);
      else if (now - s_stateSince > kAttemptMs) attemptFailed("timed out");
      break;
    }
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

void startScan() {
  s_scanMode = true;
  if (s_state == State::Connecting) {
    WiFi.disconnect(false, false);
    setState(State::Backoff);
  }
  WiFi.scanDelete();
  s_resultCount = 0;
  WiFi.scanNetworks(true /*async*/, false /*show hidden*/);
  logger::printf("[wifi] scanning");
}

bool scanning() {
  int16_t r = WiFi.scanComplete();
  if (r == WIFI_SCAN_RUNNING) return true;
  if (r >= 0) {
    s_resultCount = 0;
    for (int16_t i = 0; i < r; i++) {
      String name = WiFi.SSID(i);
      if (name.isEmpty() || name.length() > 32) continue;
      int rssi = WiFi.RSSI(i);
      size_t j = 0;
      for (; j < s_resultCount; j++)
        if (name == s_results[j].ssid) break;
      if (j < s_resultCount) {  // same SSID on another AP: keep the strongest
        if (rssi > s_results[j].rssi) s_results[j].rssi = rssi;
        continue;
      }
      if (s_resultCount >= sizeof(s_results) / sizeof(s_results[0])) continue;
      ScanResult& out = s_results[s_resultCount++];
      snprintf(out.ssid, sizeof(out.ssid), "%s", name.c_str());
      out.rssi = rssi;
      out.open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    }
    // Strongest first.
    for (size_t a = 1; a < s_resultCount; a++)
      for (size_t b = a; b > 0 && s_results[b].rssi > s_results[b - 1].rssi; b--) std::swap(s_results[b], s_results[b - 1]);
    WiFi.scanDelete();
    logger::printf("[wifi] scan found %u network(s)", (unsigned)s_resultCount);
  }
  return false;
}

size_t scanResults(ScanResult* out, size_t cap) {
  size_t n = s_resultCount < cap ? s_resultCount : cap;
  memcpy(out, s_results, n * sizeof(ScanResult));
  return n;
}

void connectNow(const char* ssid) {
  s_scanMode = false;
  const auto& cfg = app::config();
  for (uint8_t i = 0; i < cfg.wifiCount; i++) {
    if (strcmp(cfg.wifi[i].ssid, ssid) == 0) {
      s_order[0] = i;
      s_orderCount = 1;  // just this one; the full cycle resumes after
      s_orderPos = 0;
      s_backoffStep = 0;
      s_lastFailure = "";
      startAttempt();
      return;
    }
  }
  reload();
}

void resume() {
  if (!s_scanMode) return;
  s_scanMode = false;
  if (s_state != State::Connected) reload();
}

const char* lastFailure() { return s_lastFailure; }

bool timeSynced() { return app::epochNow() != 0; }

}  // namespace wifi_manager
