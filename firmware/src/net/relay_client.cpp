#include "relay_client.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include "../app/state.h"
#include "../core/chunked.h"
#include "../storage/logger.h"
#include "relay_certs.h"

namespace relay {

static constexpr uint32_t kConnectTimeoutMs = 12000;
static constexpr uint32_t kIdleTimeoutMs = 90000;    // no bytes at all for this long
static constexpr uint32_t kTotalTimeoutMs = 200000;  // relay caps a reply at 180 s
static constexpr size_t kMaxLine = 4096;

static QueueHandle_t s_requests;  // char* messages (heap)
static QueueHandle_t s_events;    // Event
static volatile bool s_busy = false;
static volatile bool s_cancel = false;
static SemaphoreHandle_t s_convMutex;
static char s_conversation[48];

static char* dupStr(const char* s, size_t n) {
  char* p = (char*)heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = (char*)malloc(n + 1);
  if (!p) return nullptr;
  memcpy(p, s, n);
  p[n] = 0;
  return p;
}

static void push(EventKind k, const char* text) {
  Event e{k, text ? dupStr(text, strlen(text)) : nullptr};
  if (xQueueSend(s_events, &e, pdMS_TO_TICKS(2000)) != pdTRUE) {
    if (e.text) free(e.text);
    return;
  }
  app::notify(app::Change::Chat);
}

struct Url {
  bool tls;
  String host;
  uint16_t port;
  String prefix;  // path without trailing slash
};

static bool parseUrl(const char* s, Url& u) {
  String url(s);
  if (url.startsWith("https://")) {
    u.tls = true;
    url = url.substring(8);
  } else if (url.startsWith("http://")) {
    u.tls = false;
    url = url.substring(7);
  } else {
    return false;
  }
  int slash = url.indexOf('/');
  String hostport = slash < 0 ? url : url.substring(0, slash);
  u.prefix = slash < 0 ? String() : url.substring(slash);
  while (u.prefix.endsWith("/")) u.prefix.remove(u.prefix.length() - 1);
  int colon = hostport.indexOf(':');
  u.host = colon < 0 ? hostport : hostport.substring(0, colon);
  u.port = colon < 0 ? (u.tls ? 443 : 80) : (uint16_t)hostport.substring(colon + 1).toInt();
  return u.host.length() > 0 && u.port > 0;
}

static const char* httpError(int code) {
  switch (code) {
    case 401: return "The chat server rejected the token (Settings > Chat server).";
    case 404: return "That conversation is gone on the server; starting a new one.";
    case 409: return "The chat server is busy with another message. Try again shortly.";
    case 413: return "Message too long.";
    case 429: return "Too many failed attempts; wait a minute.";
    default: return nullptr;
  }
}

// Read one line (without the newline). Returns false on timeout/cancel/close.
static bool readLine(Client& c, String& line, uint32_t start, uint32_t& lastByte) {
  line = "";
  while (true) {
    if (s_cancel) return false;
    uint32_t now = millis();
    if (now - start > kTotalTimeoutMs || now - lastByte > kIdleTimeoutMs) return false;
    int avail = c.available();
    if (avail <= 0) {
      if (!c.connected()) return line.length() > 0;  // last line without newline
      delay(5);
      continue;
    }
    while (avail-- > 0) {
      int ch = c.read();
      if (ch < 0) break;
      lastByte = millis();
      if (ch == '\n') return true;
      if (ch != '\r' && line.length() < kMaxLine) line += (char)ch;
    }
  }
}

// Read one byte. Returns -1 on timeout/cancel/close.
static int readByte(Client& c, uint32_t start, uint32_t& lastByte) {
  while (true) {
    if (s_cancel) return -1;
    uint32_t now = millis();
    if (now - start > kTotalTimeoutMs || now - lastByte > kIdleTimeoutMs) return -1;
    if (c.available() > 0) {
      int ch = c.read();
      if (ch >= 0) {
        lastByte = millis();
        return ch;
      }
    } else if (!c.connected()) {
      return -1;
    } else {
      delay(5);
    }
  }
}

static void handleLine(const String& line, bool& sawDone) {
  if (line.isEmpty()) return;
  JsonDocument d;
  if (deserializeJson(d, line) != DeserializationError::Ok) return;
  const char* type = d["type"] | "";
  if (!strcmp(type, "start")) {
    const char* conv = d["conversation"] | "";
    xSemaphoreTake(s_convMutex, portMAX_DELAY);
    snprintf(s_conversation, sizeof(s_conversation), "%s", conv);
    xSemaphoreGive(s_convMutex);
    push(EventKind::Start, conv);
  } else if (!strcmp(type, "text")) {
    push(EventKind::Text, d["text"] | "");
  } else if (!strcmp(type, "tool")) {
    char buf[200];
    snprintf(buf, sizeof(buf), "%s %s", (const char*)(d["name"] | "tool"), (const char*)(d["detail"] | ""));
    push(EventKind::Tool, buf);
  } else if (!strcmp(type, "done")) {
    sawDone = true;
    push(EventKind::Done, nullptr);
  } else if (!strcmp(type, "error")) {
    sawDone = true;
    push(EventKind::Error, d["message"] | "error");
  }
}

static void runRequest(const char* message) {
  auto& cfg = app::config();
  Url u;
  if (!parseUrl(cfg.relayUrl, u)) {
    push(EventKind::Error, "Chat server URL is not valid (Settings > Chat server).");
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    push(EventKind::Error, "No Wi-Fi connection.");
    return;
  }

  JsonDocument body;
  xSemaphoreTake(s_convMutex, portMAX_DELAY);
  if (s_conversation[0]) body["conversation"] = s_conversation;
  else body["conversation"] = nullptr;
  xSemaphoreGive(s_convMutex);
  body["message"] = message;
  String json;
  serializeJson(body, json);

  WiFiClientSecure tls;
  WiFiClient plain;
  Client* c = &plain;
  if (u.tls) {
    tls.setCACert(kRelayRootCAs);
    tls.setHandshakeTimeout(kConnectTimeoutMs / 1000);
    c = &tls;
  }
  uint32_t t0 = millis();
  bool ok = u.tls ? tls.connect(u.host.c_str(), u.port, kConnectTimeoutMs) : plain.connect(u.host.c_str(), u.port, kConnectTimeoutMs);
  if (!ok) {
    char err[128] = "";
    if (u.tls) tls.lastError(err, sizeof(err));
    logger::printf("[chat] connect to %s:%u failed %s", u.host.c_str(), u.port, err);
    push(EventKind::Error, "Couldn't reach the chat server.");
    return;
  }
  logger::printf("[chat] connected to %s in %lu ms", u.host.c_str(), (unsigned long)(millis() - t0));

  String req;
  req.reserve(json.length() + 256);
  req += "POST " + u.prefix + "/v1/chat HTTP/1.1\r\nHost: " + u.host + "\r\nAuthorization: Bearer ";
  req += cfg.relayToken;
  req += "\r\nContent-Type: application/json\r\nAccept: application/x-ndjson\r\nConnection: close\r\nContent-Length: ";
  req += String(json.length()) + "\r\n\r\n" + json;
  c->write((const uint8_t*)req.c_str(), req.length());

  uint32_t lastByte = millis();
  String line;
  if (!readLine(*c, line, t0, lastByte)) {
    push(EventKind::Error, s_cancel ? "Stopped." : "No answer from the chat server.");
    c->stop();
    return;
  }
  int code = 0;
  sscanf(line.c_str(), "HTTP/%*s %d", &code);
  bool chunked = false;
  while (readLine(*c, line, t0, lastByte) && line.length()) {
    line.toLowerCase();
    if (line.startsWith("transfer-encoding:") && line.indexOf("chunked") >= 0) chunked = true;
  }
  if (code != 200) {
    const char* msg = httpError(code);
    char buf[64];
    if (!msg) {
      snprintf(buf, sizeof(buf), "Chat server error (HTTP %d).", code);
      msg = buf;
    }
    if (code == 404) newConversation();
    logger::printf("[chat] HTTP %d", code);
    push(EventKind::Error, msg);
    c->stop();
    return;
  }
  // The relay replies with HTTP/1.0 framing (body ends at close), but Tailscale
  // Funnel re-chunks it for HTTP/1.1 clients, so decode chunks when present.
  bool sawDone = false;
  core::ChunkedDecoder dechunk;
  line = "";
  while (!sawDone) {
    int ch = readByte(*c, t0, lastByte);
    if (ch < 0) break;
    if (chunked) {
      ch = dechunk.feed((uint8_t)ch);
      if (dechunk.error()) {
        logger::printf("[chat] bad chunked framing");
        break;
      }
      if (dechunk.done()) break;
      if (ch < 0) continue;
    }
    if (ch == '\n') {
      handleLine(line, sawDone);
      line = "";
    } else if (ch != '\r' && line.length() < kMaxLine) {
      line += (char)ch;
    }
  }
  if (!sawDone && line.length()) handleLine(line, sawDone);  // last line without newline
  c->stop();
  if (!sawDone) {
    if (s_cancel) push(EventKind::Error, "Stopped.");
    else push(EventKind::Error, "The connection dropped before the reply finished.");
  }
  logger::printf("[chat] reply finished in %lu ms%s", (unsigned long)(millis() - t0), sawDone ? "" : " (incomplete)");
}

static void task(void*) {
  for (;;) {
    char* msg = nullptr;
    if (xQueueReceive(s_requests, &msg, portMAX_DELAY) != pdTRUE || !msg) continue;
    s_cancel = false;
    runRequest(msg);
    free(msg);
    s_busy = false;
    app::notify(app::Change::Chat);
  }
}

void begin() {
  s_requests = xQueueCreate(1, sizeof(char*));
  s_events = xQueueCreate(48, sizeof(Event));
  s_convMutex = xSemaphoreCreateMutex();
  // TLS handshakes need a deep stack.
  xTaskCreatePinnedToCore(task, "relay", 12288, nullptr, 2, nullptr, 0);
}

bool configured() { return app::config().relayUrl[0] != 0; }
bool busy() { return s_busy; }

bool send(const char* message) {
  if (s_busy || !configured() || !message || !*message) return false;
  char* m = dupStr(message, strlen(message));
  if (!m) return false;
  s_busy = true;
  if (xQueueSend(s_requests, &m, 0) != pdTRUE) {
    s_busy = false;
    free(m);
    return false;
  }
  return true;
}

void cancel() {
  if (s_busy) s_cancel = true;
}

void newConversation() {
  xSemaphoreTake(s_convMutex, portMAX_DELAY);
  s_conversation[0] = 0;
  xSemaphoreGive(s_convMutex);
}

bool hasConversation() {
  xSemaphoreTake(s_convMutex, portMAX_DELAY);
  bool has = s_conversation[0] != 0;
  xSemaphoreGive(s_convMutex);
  return has;
}

bool poll(Event* out) { return xQueueReceive(s_events, out, 0) == pdTRUE; }

void freeEvent(Event& e) {
  if (e.text) free(e.text);
  e.text = nullptr;
}

}  // namespace relay
