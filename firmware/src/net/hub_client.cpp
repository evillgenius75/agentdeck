#include "hub_client.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include <atomic>

#include "../api/server.h"
#include "../app/approvals.h"
#include "../app/state.h"
#include "../core/chunked.h"
#include "../core/hub.h"
#include "../storage/logger.h"
#include "portal.h"
#include "relay_certs.h"

namespace hub {

static constexpr uint32_t kConnectTimeoutMs = 12000;
static constexpr uint32_t kIdleTimeoutMs = 45000;   // the hub pings every 15 s
static constexpr uint32_t kMaxBackoffMs = 30000;
static constexpr size_t kMaxLine = 4096;
static constexpr uint32_t kHealthEveryMs = 5 * 60 * 1000;  // soak test reads it from the hub (v1.1)
static constexpr uint32_t kFirstHealthMs = 20 * 1000;

static std::atomic<Status> s_status{Status::Off};
static std::atomic<uint32_t> s_failures{0};

Status status() { return s_status; }

uint32_t takeSendFailures() { return s_failures.exchange(0); }

static portMUX_TYPE s_usageMux = portMUX_INITIALIZER_UNLOCKED;
static core::Usage s_usage{};
static uint32_t s_usageAt = 0;

bool usage(core::Usage& out, uint32_t& receivedMs) {
  portENTER_CRITICAL(&s_usageMux);
  out = s_usage;
  receivedMs = s_usageAt;
  portEXIT_CRITICAL(&s_usageMux);
  return out.valid;
}

struct Target {
  bool tls;
  String host;
  uint16_t port;
  String prefix;
  String token;
};

// Snapshot of the settings this connection was made with.
static bool target(Target& t) {
  const auto& c = app::config();
  if (!c.hubEnabled || !c.relayUrl[0] || !c.relayToken[0]) return false;
  String url(c.relayUrl);
  if (url.startsWith("https://")) {
    t.tls = true;
    url = url.substring(8);
  } else if (url.startsWith("http://")) {
    t.tls = false;
    url = url.substring(7);
  } else {
    return false;
  }
  int slash = url.indexOf('/');
  String hostport = slash < 0 ? url : url.substring(0, slash);
  t.prefix = slash < 0 ? String() : url.substring(slash);
  while (t.prefix.endsWith("/")) t.prefix.remove(t.prefix.length() - 1);
  int colon = hostport.indexOf(':');
  t.host = colon < 0 ? hostport : hostport.substring(0, colon);
  t.port = colon < 0 ? (t.tls ? 443 : 80) : (uint16_t)hostport.substring(colon + 1).toInt();
  t.token = c.relayToken;
  return t.host.length() && t.port;
}

static bool same(const Target& a, const Target& b) {
  return a.tls == b.tls && a.host == b.host && a.port == b.port && a.prefix == b.prefix && a.token == b.token;
}

struct Conn {
  WiFiClientSecure tls;
  WiFiClient plain;
  Client* c = nullptr;
};

static bool connect(Conn& k, const Target& t) {
  k.c = &k.plain;
  if (t.tls) {
    k.tls.setCACert(kRelayRootCAs);
    k.tls.setHandshakeTimeout(kConnectTimeoutMs / 1000);
    k.c = &k.tls;
  }
  return t.tls ? k.tls.connect(t.host.c_str(), t.port, kConnectTimeoutMs)
               : k.plain.connect(t.host.c_str(), t.port, kConnectTimeoutMs);
}

static void sendHead(Client& c, const Target& t, const char* method, const String& path, const char* body) {
  String req;
  req.reserve(300);
  req += String(method) + " " + t.prefix + path + " HTTP/1.1\r\nHost: " + t.host + "\r\nAuthorization: Bearer " +
         t.token + "\r\nConnection: close\r\n";
  if (body) {
    req += "Content-Type: application/json\r\nContent-Length: " + String((unsigned)strlen(body)) + "\r\n\r\n";
    req += body;
  } else {
    req += "Accept: application/x-ndjson\r\n\r\n";
  }
  c.write((const uint8_t*)req.c_str(), req.length());
}

// Status line + headers. Returns the HTTP status (0 on timeout).
static int readHead(Client& c, bool& chunked, uint32_t timeoutMs) {
  chunked = false;
  uint32_t start = millis();
  String line;
  int code = 0;
  bool first = true;
  while (millis() - start < timeoutMs) {
    if (!c.available()) {
      if (!c.connected()) return 0;
      delay(5);
      continue;
    }
    int ch = c.read();
    if (ch < 0) continue;
    if (ch == '\r') continue;
    if (ch != '\n') {
      if (line.length() < 512) line += (char)ch;
      continue;
    }
    if (first) {
      sscanf(line.c_str(), "HTTP/%*s %d", &code);
      first = false;
    } else if (line.isEmpty()) {
      return code;
    } else {
      line.toLowerCase();
      if (line.startsWith("transfer-encoding:") && line.indexOf("chunked") >= 0) chunked = true;
    }
    line = "";
  }
  return 0;
}

// Send one finished hub decision (if any). Runs between stream reads.
static void sendDecisions(const Target& t) {
  while (true) {
    char hubId[core::kHubIdLen];
    char body[300];
    size_t n = 0;
    bool found = app::withAll([&](core::SessionStore&, core::ApprovalQueue& q) {
      core::Approval* a = q.nextUnreported(app::nowMs());
      if (!a) return false;
      a->reported = true;  // at most one attempt: a failed send falls back to the terminal
      memcpy(hubId, a->hubId, sizeof(hubId));
      n = core::formatHubDecision(*a, body, sizeof(body));
      return true;
    });
    if (!found) return;
    if (n == 0) continue;
    Conn k;
    int code = 0;
    if (connect(k, t)) {
      sendHead(*k.c, t, "POST", String("/api/v1/approvals/") + hubId + "/decision", body);
      bool chunked;
      code = readHead(*k.c, chunked, 15000);
      k.c->stop();
    }
    logger::printf("[hub] decision for %.8s... sent: HTTP %d", hubId, code);
    if (code != 200) s_failures++;
  }
}

// v1.1: the same document as GET /api/v1/health, so the relay (and the
// soak test) can see the device wherever it is.
static void sendHealth(const Target& t) {
  JsonDocument d;
  api::writeHealth(d);
  String body;
  serializeJson(d, body);
  Conn k;
  int code = 0;
  if (connect(k, t)) {
    sendHead(*k.c, t, "POST", "/api/v1/device-health", body.c_str());
    bool chunked;
    code = readHead(*k.c, chunked, 15000);
    k.c->stop();
  }
  if (code != 200) logger::printf("[hub] health report: HTTP %d", code);
}

static void handleLine(const char* line, size_t len) {
  if (!len) return;
  static core::HubMsg m;  // only this task touches it
  if (!core::parseHubLine(line, len, m)) return;
  switch (m.kind) {
    case core::HubKind::Reset: {
      size_t n = app::withStore([](core::SessionStore& s) { return s.removeHub(); });
      if (n) app::notify(app::Change::Sessions);
      break;
    }
    case core::HubKind::Event: {
      uint32_t at = core::hubEventTime(app::nowMs(), m.ageMs);
      app::withStore([&](core::SessionStore& s) { return s.apply(m.ev, at); });
      app::notify(app::Change::Sessions);
      break;
    }
    case core::HubKind::Approval:
      if (approvals::createFromHub(m.req, m.hubId)) logger::printf("[hub] approval %s %s", m.req.tool, m.req.summary);
      break;
    case core::HubKind::ApprovalClosed:
      approvals::closeFromHub(m.hubId);
      break;
    case core::HubKind::Usage:
      portENTER_CRITICAL(&s_usageMux);
      s_usage = m.usage;
      s_usageAt = millis();
      portEXIT_CRITICAL(&s_usageMux);
      app::notify(app::Change::Network);
      break;
    default:
      break;
  }
}

// One stream connection; returns when it ends. True if it got going (HTTP 200).
static bool runStream(const Target& t, int& httpCode) {
  Conn k;
  s_status = Status::Connecting;
  uint32_t t0 = millis();
  if (!connect(k, t)) {
    httpCode = 0;
    return false;
  }
  sendHead(*k.c, t, "GET", "/api/v1/stream", nullptr);
  bool chunked = false;
  httpCode = readHead(*k.c, chunked, kConnectTimeoutMs);
  if (httpCode != 200) {
    k.c->stop();
    return false;
  }
  s_status = Status::Connected;
  portal::hubConnected();
  logger::printf("[hub] connected to %s in %lu ms", t.host.c_str(), (unsigned long)(millis() - t0));
  core::ChunkedDecoder dechunk;
  static char* line = nullptr;  // PSRAM, kept for the life of the task
  if (!line) line = (char*)heap_caps_malloc(kMaxLine + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!line) line = (char*)malloc(kMaxLine + 1);
  if (!line) {
    k.c->stop();
    return false;
  }
  size_t len = 0;
  bool overlong = false;
  uint32_t lastByte = millis();
  uint32_t nextHealth = millis() + kFirstHealthMs;
  while (true) {
    Target now;
    if (!target(now) || !same(now, t) || WiFi.status() != WL_CONNECTED) break;  // settings changed
    sendDecisions(t);
    if ((int32_t)(millis() - nextHealth) >= 0) {
      nextHealth = millis() + kHealthEveryMs;
      sendHealth(t);
      lastByte = millis();  // the stream waited while we posted
    }
    int avail = k.c->available();
    if (avail <= 0) {
      if (!k.c->connected() || millis() - lastByte > kIdleTimeoutMs) break;
      delay(20);
      continue;
    }
    while (avail-- > 0) {
      int ch = k.c->read();
      if (ch < 0) break;
      lastByte = millis();
      if (chunked) {
        ch = dechunk.feed((uint8_t)ch);
        if (dechunk.error() || dechunk.done()) goto done;
        if (ch < 0) continue;
      }
      if (ch == '\n') {
        if (!overlong) handleLine(line, len);
        len = 0;
        overlong = false;
      } else if (ch != '\r') {
        if (len < kMaxLine) line[len++] = (char)ch;
        else overlong = true;
        line[len] = 0;
      }
    }
  }
done:
  k.c->stop();
  return true;
}

static void task(void*) {
  uint32_t backoff = 1000;
  while (true) {
    Target t;
    if (!target(t)) {
      s_status = Status::Off;
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (WiFi.status() != WL_CONNECTED) {
      s_status = Status::Connecting;
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    int code = 0;
    bool ran = runStream(t, code);
    s_status = Status::Connecting;
    if (ran) {
      backoff = 1000;
      logger::printf("[hub] stream ended; reconnecting");
    } else {
      logger::printf("[hub] connect failed (HTTP %d); retry in %lu s", code, (unsigned long)(backoff / 1000));
      if (code == 0 || code >= 300) portal::hubFailed();  // maybe a sign-in page in the way (v1.2)
      if (code == 401) backoff = kMaxBackoffMs;  // wrong token: don't hammer the rate limiter
    }
    vTaskDelay(pdMS_TO_TICKS(backoff));
    if (!ran) backoff = backoff * 2 > kMaxBackoffMs ? kMaxBackoffMs : backoff * 2;
  }
}

void begin() { xTaskCreatePinnedToCore(task, "hub", 8192, nullptr, 1, nullptr, 0); }

}  // namespace hub
