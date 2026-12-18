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
// v1.5.1: presence. Funnel keeps the stream's socket open after the device is
// switched off, so the hub only trusts a recent beat (it holds approvals for
// 90 s after the last one, then sends them straight to the terminal).
static constexpr uint32_t kAliveEveryMs = 10 * 1000;
static constexpr uint32_t kAliveLogEveryMs = 60 * 1000;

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
static bool parseTarget(Target& t) {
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

// M-5: the parsed target, rebuilt only when the config is saved (the stream
// loop checks it every 20 ms).
static bool target(Target& t) {
  static uint32_t gen = 0;
  static bool ok = false;
  static Target cached;
  uint32_t g = app::configGen();
  if (g != gen) {
    gen = g;
    cached = Target{};
    ok = parseTarget(cached);
  }
  if (ok) t = cached;
  return ok;
}

static bool same(const Target& a, const Target& b) {
  return a.tls == b.tls && a.host == b.host && a.port == b.port && a.prefix == b.prefix && a.token == b.token;
}

struct Conn {
  WiFiClientSecure tls;
  WiFiClient plain;
  Client* c = nullptr;
};

// M-5: block reads into a small buffer instead of one read() per byte.
struct Reader {
  Client* c = nullptr;
  uint8_t buf[512];
  uint16_t pos = 0, len = 0;
  // Next byte: -2 if none has arrived yet, -1 if the connection closed.
  int next() {
    if (pos < len) return buf[pos++];
    int a = c->available();
    if (a <= 0) return c->connected() ? -2 : -1;
    int n = c->read(buf, a < (int)sizeof(buf) ? a : (int)sizeof(buf));
    if (n <= 0) return -2;
    len = (uint16_t)n;
    pos = 1;
    return buf[0];
  }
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

static void sendHead(Client& c, const Target& t, const char* method, const String& path, const char* body,
                     bool keepAlive = false) {
  String req;
  req.reserve(300);
  req += String(method) + " " + t.prefix + path + " HTTP/1.1\r\nHost: " + t.host + "\r\nAuthorization: Bearer " +
         t.token + (keepAlive ? "\r\nConnection: keep-alive\r\n" : "\r\nConnection: close\r\n");
  if (body) {
    req += "Content-Type: application/json\r\nContent-Length: " + String((unsigned)strlen(body)) + "\r\n\r\n";
    req += body;
  } else {
    req += "Accept: application/x-ndjson\r\n\r\n";
  }
  c.write((const uint8_t*)req.c_str(), req.length());
}

struct Head {
  int code = 0;
  bool chunked = false;
  bool close = false;
  long length = -1;  // Content-Length, -1 if none
};

// Status line + headers. Returns the HTTP status (0 on timeout).
static int readHead(Reader& r, Head& h, uint32_t timeoutMs) {
  h = Head{};
  uint32_t start = millis();
  String line;
  bool first = true;
  while (millis() - start < timeoutMs) {
    int ch = r.next();
    if (ch == -1) return 0;
    if (ch == -2) {
      delay(5);
      continue;
    }
    if (ch == '\r') continue;
    if (ch != '\n') {
      if (line.length() < 512) line += (char)ch;
      continue;
    }
    if (first) {
      sscanf(line.c_str(), "HTTP/%*s %d", &h.code);
      first = false;
      if (line.startsWith("HTTP/1.0")) h.close = true;
    } else if (line.isEmpty()) {
      return h.code;
    } else {
      line.toLowerCase();
      if (line.startsWith("transfer-encoding:") && line.indexOf("chunked") >= 0) h.chunked = true;
      if (line.startsWith("connection:") && line.indexOf("close") >= 0) h.close = true;
      if (line.startsWith("content-length:")) h.length = line.substring(15).toInt();
    }
    line = "";
  }
  return 0;
}

// Skip the body so the connection can carry the next request. False if it
// can't be reused (unknown length, error, or timeout).
static bool drainBody(Reader& r, const Head& h, uint32_t timeoutMs) {
  uint32_t start = millis();
  core::ChunkedDecoder dechunk;
  long left = h.length;
  if (!h.chunked && left < 0) return false;
  while (h.chunked ? !dechunk.done() : left > 0) {
    if (millis() - start > timeoutMs) return false;
    int ch = r.next();
    if (ch == -1) return false;
    if (ch == -2) {
      delay(5);
      continue;
    }
    if (h.chunked) {
      dechunk.feed((uint8_t)ch);
      if (dechunk.error()) return false;
    } else {
      left--;
    }
  }
  return true;
}

// P-2: one kept-alive connection for decisions and health reports, so a Y
// press doesn't pay a TLS handshake each time (Funnel keeps HTTP/1.1 client
// connections open). Hub task only.
static constexpr uint32_t kPostIdleMs = 150000;  // covers a 120 s task approval; older: reconnect
static Conn s_post;
static Reader s_postReader;
static bool s_postOpen = false;
static uint32_t s_postUsed = 0;
static Target s_postTarget;

static void closePost() {
  if (s_postOpen && s_post.c) s_post.c->stop();
  s_postOpen = false;
}

static bool postUsable(const Target& t) {
  return s_postOpen && same(t, s_postTarget) && s_post.c->connected() && millis() - s_postUsed < kPostIdleMs;
}

static bool openPost(const Target& t) {
  closePost();
  uint32_t t0 = millis();
  if (!connect(s_post, t)) return false;
  s_postOpen = true;
  s_postTarget = t;
  s_postUsed = millis();
  s_postReader = Reader{};
  s_postReader.c = s_post.c;
  logger::printf("[hub] post connection opened in %lu ms", (unsigned long)(millis() - t0));
  return true;
}

// An approval just arrived: have the connection ready (handshake done) by the
// time someone presses Y.
static bool s_warm = false;
static void warmPost(const Target& t) {
  if (!s_warm) return;
  s_warm = false;
  if (!postUsable(t)) openPost(t);
}

// POST `body` to `path`; returns the HTTP status (0 if it never answered).
static int post(const Target& t, const String& path, const char* body) {
  for (int attempt = 0; attempt < 2; attempt++) {
    bool reused = postUsable(t);
    if (!reused && !openPost(t)) return 0;
    sendHead(*s_post.c, t, "POST", path, body, true);
    Head h;
    int code = readHead(s_postReader, h, 15000);
    if (code == 0) {
      closePost();
      if (reused) continue;  // the server had closed it: once more on a fresh one
      return 0;
    }
    s_postUsed = millis();
    if (h.close || !drainBody(s_postReader, h, 5000)) closePost();
    return code;
  }
  return 0;
}

// Send finished hub decisions (if any). Runs between stream reads. Returns
// true if it sent anything (the stream waited meanwhile).
static bool sendDecisions(const Target& t) {
  bool sent = false;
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
    if (!found) return sent;
    if (n == 0) continue;
    uint32_t t0 = millis();
    int code = post(t, String("/api/v1/approvals/") + hubId + "/decision", body);
    logger::printf("[hub] decision for %.8s... sent in %lu ms: HTTP %d", hubId, (unsigned long)(millis() - t0), code);
    if (code != 200) s_failures++;
    sent = true;
  }
}

// v1.1: the same document as GET /api/v1/health, so the relay (and the
// soak test) can see the device wherever it is.
static void sendHealth(const Target& t) {
  JsonDocument d;
  api::writeHealth(d);
  String body;
  serializeJson(d, body);
  int code = post(t, "/api/v1/device-health", body.c_str());
  if (code != 200) logger::printf("[hub] health report: HTTP %d", code);
}

static void sendAlive(const Target& t) {
  static uint32_t lastLog = 0;
  int code = post(t, "/api/v1/device-alive", "{}");
  if (code != 200 && (lastLog == 0 || millis() - lastLog >= kAliveLogEveryMs)) {
    lastLog = millis();
    logger::printf("[hub] heartbeat: HTTP %d", code);
  }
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
      if (approvals::createFromHub(m.req, m.hubId)) {
        logger::printf("[hub] approval %s %s", m.req.tool, m.req.summary);
        s_warm = true;  // P-2: open the decision connection now
      }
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
  static Reader r;  // 512 B: off this task's stack
  r = Reader{};
  r.c = k.c;
  Head head;
  httpCode = readHead(r, head, kConnectTimeoutMs);
  bool chunked = head.chunked;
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
  uint32_t nextAlive = millis();  // the first beat right away
  while (true) {
    Target now;
    if (!target(now) || !same(now, t) || WiFi.status() != WL_CONNECTED) break;  // settings changed
    if (sendDecisions(t)) lastByte = millis();  // P-4: the stream waited while we posted
    if (s_warm) {
      warmPost(t);
      lastByte = millis();
    }
    if ((int32_t)(millis() - nextAlive) >= 0) {
      nextAlive = millis() + kAliveEveryMs;
      sendAlive(t);
      lastByte = millis();  // the stream waited while we posted
    }
    if ((int32_t)(millis() - nextHealth) >= 0) {
      nextHealth = millis() + kHealthEveryMs;
      sendHealth(t);
      lastByte = millis();  // the stream waited while we posted
    }
    int ch0 = r.next();
    if (ch0 < 0) {
      if (ch0 == -1 || millis() - lastByte > kIdleTimeoutMs) break;
      delay(20);
      continue;
    }
    // Everything already buffered, then back to the checks above.
    for (int ch = ch0; ch >= 0; ch = r.pos < r.len ? r.buf[r.pos++] : -1) {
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
  closePost();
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

// M-2: 16 KB, since a decision's TLS handshake runs while the stream's TLS
// session is open.
void begin() { xTaskCreatePinnedToCore(task, "hub", 16384, nullptr, 1, nullptr, 0); }

}  // namespace hub
