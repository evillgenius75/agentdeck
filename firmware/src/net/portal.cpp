#include "portal.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_random.h>
#include <esp_wifi.h>

#include <atomic>

#include "../app/ota.h"
#include "../app/state.h"
#include "../storage/logger.h"

namespace portal {

static constexpr const char* kProbeHost = "connectivitycheck.gstatic.com";
static constexpr const char* kProbePath = "/generate_204";
static constexpr uint32_t kProbeTimeoutMs = 6000;
static constexpr uint32_t kRecheckMs = 60000;        // while not online
static constexpr uint32_t kSessionCheckMs = 5000;    // while the pass-through is on
static constexpr uint32_t kMaxSessionMs = 10 * 60 * 1000;  // v1.4.4 (SEC-6): hard cap, whatever the screen shows
static constexpr size_t kPskLen = 12;                      // SEC-6: ~68 bits, was 8 digits (~27)
static constexpr uint32_t kMinHeapForAp = 60000;

static std::atomic<core::NetStatus> s_status{core::NetStatus::Unknown};
static std::atomic<uint32_t> s_portalEvents{0};
static std::atomic<bool> s_checkRequested{false};
static std::atomic<bool> s_forced{false};
static std::atomic<bool> s_hubUp{false};
static std::atomic<uint32_t> s_lastProbeMs{0};

static std::atomic<bool> s_session{false};
// Start/stop requests from the UI, carried out on the portal task: Wi-Fi mode
// changes can block for seconds, which must never stall the watched UI loop.
enum class Req : uint8_t { None, Start, Stop };
static std::atomic<Req> s_req{Req::None};
static std::atomic<bool> s_starting{false};
static char s_startError[120];
static std::atomic<bool> s_startFailed{false};
// Serial experiment knobs (ap_test): which parts of the pass-through to use.
static TestOpts s_opts;
static std::atomic<bool> s_autoClose{false};
static std::atomic<bool> s_signedIn{false};
static uint32_t s_sessionStart = 0;
static bool s_sleepBefore = true;
static char s_ssid[20];
static char s_pw[16];

core::NetStatus status() { return s_status; }
uint32_t portalEvents() { return s_portalEvents; }

static void setStatus(core::NetStatus st) {
  core::NetStatus old = s_status.exchange(st);
  if (old == st) return;
  logger::printf("[portal] network: %s", core::netStatusName(st));
  if (st == core::NetStatus::Portal) s_portalEvents++;
  app::notify(app::Change::Network);
}

void hubFailed() {
  s_hubUp = false;
  uint32_t last = s_lastProbeMs;
  // The hub retries every few seconds; probe at most once a minute for it.
  if (s_status != core::NetStatus::Portal && (!last || millis() - last >= kRecheckMs)) s_checkRequested = true;
}

void hubConnected() {
  s_hubUp = true;
  if (!s_forced) setStatus(core::NetStatus::Online);
}

void checkNow() { s_checkRequested = true; }

void apTest(const TestOpts& o) {
  s_opts = o;
  s_forced = true;
  setStatus(core::NetStatus::Portal);
  if (s_session) s_req = Req::Stop;
  startSession();
}

void forceTestPortal() {
  s_forced = true;
  setStatus(core::NetStatus::Portal);
}

// One probe. Returns the HTTP status (0 = no connection) and body bytes seen.
static int probe(size_t& bodyBytes) {
  bodyBytes = 0;
  WiFiClient c;
  if (!c.connect(kProbeHost, 80, kProbeTimeoutMs)) return 0;
  String req = String("GET ") + kProbePath + " HTTP/1.1\r\nHost: " + kProbeHost +
               "\r\nUser-Agent: AgentDeck\r\nConnection: close\r\n\r\n";
  c.write((const uint8_t*)req.c_str(), req.length());
  uint32_t start = millis();
  String line;
  int code = 0;
  bool head = true, first = true;
  while (millis() - start < kProbeTimeoutMs && bodyBytes < 64) {
    if (!c.available()) {
      if (!c.connected()) break;
      delay(10);
      continue;
    }
    int ch = c.read();
    if (ch < 0) continue;
    if (!head) {
      bodyBytes++;
      continue;
    }
    if (ch == '\r') continue;
    if (ch != '\n') {
      if (line.length() < 256) line += (char)ch;
      continue;
    }
    if (first) {
      sscanf(line.c_str(), "HTTP/%*s %d", &code);
      first = false;
    } else if (line.isEmpty()) {
      head = false;
      if (code == 204 || (code >= 300 && code < 400)) break;  // no body to wait for
    }
    line = "";
  }
  c.stop();
  return code;
}

static bool doStart(char* err, size_t errLen);
static void doStop();

static void handleRequest() {
  Req r = s_req.exchange(Req::None);
  if (r == Req::Start) {
    char err[sizeof(s_startError)] = "";
    if (!doStart(err, sizeof(err))) {
      snprintf(s_startError, sizeof(s_startError), "%s", err);
      s_startFailed = true;
    }
    s_starting = false;
    app::notify(app::Change::Network);
  } else if (r == Req::Stop) {
    doStop();
    app::notify(app::Change::Network);
  }
}

static void task(void*) {
  uint32_t lastCheck = 0;
  bool everChecked = false;
  uint8_t tick = 0;
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(100));
    handleRequest();
    if (s_session && millis() - s_sessionStart >= kMaxSessionMs) {  // SEC-6
      logger::printf("[portal] pass-through closed after 10 minutes");
      doStop();
      app::notify(app::Change::Network);
    }
    if (++tick < 10) continue;  // probes: about once a second at most
    tick = 0;
    if (WiFi.status() != WL_CONNECTED) {
      if (!s_forced && s_status != core::NetStatus::Unknown) setStatus(core::NetStatus::Unknown);
      everChecked = false;
      continue;
    }
    uint32_t now = millis();
    bool due = s_checkRequested.exchange(false);
    if (s_session) due = due || now - lastCheck >= kSessionCheckMs;
    else if (everChecked && s_status != core::NetStatus::Online && !s_hubUp) due = due || now - lastCheck >= kRecheckMs;
    if (!due) continue;
    lastCheck = now;
    s_lastProbeMs = now ? now : 1;
    everChecked = true;
    size_t body = 0;
    int code = probe(body);
    core::NetStatus st = core::classifyProbe(code, body);
    logger::printf("[portal] probe: HTTP %d, %u body bytes -> %s", code, (unsigned)body, core::netStatusName(st));
    if (s_forced) continue;  // test mode: keep pretending
    setStatus(st);
    if (s_session && s_autoClose && st == core::NetStatus::Online && !s_signedIn) {
      s_signedIn = true;
      logger::printf("[portal] signed in through the pass-through");
      app::notify(app::Change::Network);
    }
  }
}

// Log phones joining/leaving the pass-through network (diagnostics).
static void onApEvent(arduino_event_id_t ev, arduino_event_info_t info) {
  switch (ev) {
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      logger::printf("[portal] phone joined (aid %u)", (unsigned)info.wifi_ap_staconnected.aid);
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      logger::printf("[portal] phone left (aid %u, reason %u)", (unsigned)info.wifi_ap_stadisconnected.aid,
                     (unsigned)info.wifi_ap_stadisconnected.reason);
      break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
      logger::printf("[portal] phone got %s", IPAddress(info.wifi_ap_staipassigned.ip.addr).toString().c_str());
      break;
    default:
      break;
  }
}

void begin() {
  WiFi.onEvent(onApEvent);
  xTaskCreatePinnedToCore(task, "portal", 6144, nullptr, 1, nullptr, 0);
}

// ---- pass-through session ---------------------------------------------------

static bool doStart(char* err, size_t errLen) {
  if (s_session) return true;
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(err, errLen, "Join the hotel's Wi-Fi first (Settings > Wi-Fi networks).");
    return false;
  }
  if (ota::state() != core::OtaState::Idle && ota::state() != core::OtaState::Declined &&
      ota::state() != core::OtaState::Failed) {
    snprintf(err, errLen, "A firmware update is in progress; try again after it.");
    return false;
  }
  if (ESP.getFreeHeap() < kMinHeapForAp) {
    snprintf(err, errLen, "Not enough memory right now; close chat and try again.");
    return false;
  }
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(s_ssid, sizeof(s_ssid), "AgentDeck-%02x%02x", mac[4], mac[5]);
  // SEC-6: 12 characters with no look-alikes (0/O, 1/l/I), shown as a QR code.
  static const char kAlphabet[] = "23456789abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ";
  for (size_t i = 0; i < kPskLen; i++) s_pw[i] = kAlphabet[esp_random() % (sizeof(kAlphabet) - 1)];
  s_pw[kPskLen] = 0;
  IPAddress dns = WiFi.dnsIP();  // the hotel's DNS, so its sign-in redirects work for the phone
  // Modem sleep makes a soft-AP miss its beacons while the station sleeps, and
  // phones drop off; keep the radio awake while the pass-through is on.
  s_sleepBefore = WiFi.getSleep();
  WiFi.setSleep(false);
  // Same order as the framework's WiFiExtender example: configure addresses
  // and DHCP (with the hotel's DNS) before the AP exists, then create it,
  // then turn on NAT. (Configuring after create restarts the DHCP server
  // under a running AP, and phones never get their address.)
  // 172.31.254.0/24: unlikely to clash with a hotel's own addresses.
  IPAddress ip = s_opts.classicIp ? IPAddress(192, 168, 4, 1) : IPAddress(172, 31, 254, 1);
  IPAddress mask(255, 255, 255, 0);
  IPAddress lease = s_opts.classicIp ? IPAddress(192, 168, 4, 10) : IPAddress(172, 31, 254, 10);
  bool ok = WiFi.AP.begin() && WiFi.AP.config(ip, ip, mask, lease, s_opts.dns ? dns : IPAddress((uint32_t)0)) &&
            WiFi.AP.create(s_ssid, s_opts.open ? nullptr : s_pw, WiFi.channel(), 0, 2) &&
            WiFi.AP.waitStatusBits(ESP_NETIF_STARTED_BIT, 2000) && (!s_opts.napt || WiFi.AP.enableNAPT(true));
  if (ok) {
    // iPhones can't exchange data with an ESP32 soft-AP running 40 MHz (it
    // copies the station's HT40 setting); Android copes. Use 20 MHz.
    if (s_opts.ht20 && !WiFi.AP.bandwidth(WIFI_BW_HT20)) logger::printf("[portal] couldn't set 20 MHz");
    if (s_opts.legacy) esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G);
    wifi_bandwidth_t bw;
    esp_wifi_get_bandwidth(WIFI_IF_AP, &bw);
    logger::printf("[portal] ap bandwidth %s%s", bw == WIFI_BW_HT20 ? "20 MHz" : "40 MHz", s_opts.legacy ? ", b/g only" : "");
  }
  logger::printf("[portal] ap: ip %s, %s, dns %s, napt %s", ip.toString().c_str(), s_opts.open ? "open" : "wpa2",
                 s_opts.dns ? dns.toString().c_str() : "none", s_opts.napt ? "on" : "off");
  if (!ok) {
    WiFi.AP.end();
    WiFi.setSleep(s_sleepBefore);
    snprintf(err, errLen, "Couldn't start the T-Deck's Wi-Fi.");
    return false;
  }
  s_sessionStart = millis();
  s_signedIn = false;
  // Close by itself only when this began behind a real sign-in page; in the
  // home test (forced, or already online) you close it with Backspace.
  s_autoClose = s_status == core::NetStatus::Portal && !s_forced;
  s_session = true;
  s_checkRequested = true;
  logger::printf("[portal] pass-through on: %s (channel %d, dns %s, heap %u)", s_ssid, (int)WiFi.channel(),
                 dns.toString().c_str(), (unsigned)ESP.getFreeHeap());
  return true;
}

static void doStop() {
  if (!s_session) return;
  s_session = false;
  if (s_opts.napt) WiFi.AP.enableNAPT(false);
  WiFi.AP.end();
  s_opts = TestOpts{};
  WiFi.setSleep(s_sleepBefore);
  s_forced = false;
  s_checkRequested = true;
  memset(s_pw, 0, sizeof(s_pw));
  logger::printf("[portal] pass-through off after %lu s", (unsigned long)((millis() - s_sessionStart) / 1000));
}

bool startSession() {
  if (s_session || s_starting) return true;
  s_startFailed = false;
  s_starting = true;
  s_req = Req::Start;
  return true;
}

void stopSession() {
  if (s_session || s_starting) s_req = Req::Stop;
}

bool starting() { return s_starting; }

bool takeStartError(char* out, size_t cap) {
  if (!s_startFailed.exchange(false)) return false;
  snprintf(out, cap, "%s", s_startError);
  return true;
}

bool sessionActive() { return s_session; }
const char* apSsid() { return s_ssid; }
const char* apPassword() { return s_pw; }
uint32_t sessionAgeMs() { return s_session ? millis() - s_sessionStart : 0; }
uint8_t stations() { return s_session ? WiFi.softAPgetStationNum() : 0; }
bool signedIn() { return s_signedIn; }

}  // namespace portal
