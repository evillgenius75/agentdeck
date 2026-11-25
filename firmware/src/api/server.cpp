#include "server.h"

#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <WiFi.h>

#include "../app/state.h"
#include "../board/board.h"
#include "../core/api.h"
#include "../storage/sdcard.h"

namespace api {

static AsyncWebServer s_server(kPort);
static core::AuthRateLimiter s_limiter;  // only touched from the async_tcp task
static uint32_t s_requests = 0;
static uint32_t s_authFailures = 0;

uint32_t requestCount() { return s_requests; }
uint32_t authFailures() { return s_authFailures; }

// Request body buffer, stored in request->_tempObject (freed by the library).
struct Body {
  size_t len;
  bool tooBig;
  char data[1];
};

static void collectBody(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
  if (index == 0) {
    if (total > core::kMaxBodyBytes) {
      Body* b = (Body*)malloc(sizeof(Body));
      if (b) *b = Body{0, true, {0}};
      req->_tempObject = b;
      return;
    }
    Body* b = (Body*)malloc(sizeof(Body) + total);
    if (!b) return;
    b->len = 0;
    b->tooBig = false;
    req->_tempObject = b;
  }
  Body* b = (Body*)req->_tempObject;
  if (!b || b->tooBig) return;
  memcpy(b->data + index, data, len);
  b->len = index + len;
  b->data[b->len] = 0;
}

static uint32_t remoteIp(AsyncWebServerRequest* req) {
  IPAddress ip = req->client()->remoteIP();
  return (uint32_t)ip;
}

static void sendEmpty(AsyncWebServerRequest* req, int code) { req->send(code); }

static void sendJson(AsyncWebServerRequest* req, int code, const JsonDocument& doc) {
  String out;
  serializeJson(doc, out);
  req->send(code, "application/json", out);
}

static void sendError(AsyncWebServerRequest* req, int code, const char* msg) {
  JsonDocument d;
  d["error"] = msg;
  sendJson(req, code, d);
}

// Checks the bearer token, applying the per-IP rate limit (NFR-7). Sends the
// error response and returns false if the request must stop here.
static bool authorize(AsyncWebServerRequest* req) {
  uint32_t ip = remoteIp(req);
  uint32_t now = millis();
  if (s_limiter.blocked(ip, now)) {
    sendEmpty(req, 429);
    return false;
  }
  const AsyncWebHeader* h = req->getHeader("Authorization");
  if (!core::bearerMatches(h ? h->value().c_str() : nullptr, app::config().token)) {
    s_limiter.recordFailure(ip, now);
    s_authFailures++;
    sendEmpty(req, 401);  // FR-2.1: empty body
    return false;
  }
  return true;
}

// Returns the collected body, or sends 413/400 and returns null.
static Body* requireBody(AsyncWebServerRequest* req) {
  if (req->contentLength() > core::kMaxBodyBytes) {
    sendEmpty(req, 413);
    return nullptr;
  }
  Body* b = (Body*)req->_tempObject;
  if (b && b->tooBig) {
    sendEmpty(req, 413);
    return nullptr;
  }
  if (!b || b->len == 0) {
    sendError(req, 400, "empty body");
    return nullptr;
  }
  return b;
}

static const char* parseError(core::ParseStatus s) {
  switch (s) {
    case core::ParseStatus::BadJson: return "malformed JSON";
    case core::ParseStatus::MissingField: return "missing required field";
    case core::ParseStatus::BadValue: return "invalid value";
    default: return "bad request";
  }
}

static void applyAndRespond(AsyncWebServerRequest* req, core::EventRequest& er) {
  core::ApplyResult r = app::withStore([&](core::SessionStore& s) { return s.apply(er.ev, app::nowMs()); });
  if (r == core::ApplyResult::Full) {
    sendError(req, 507, "session store full");  // FR-3.1
    return;
  }
  if (r == core::ApplyResult::Invalid) {
    sendError(req, 400, "invalid event");
    return;
  }
  app::notify(app::Change::Sessions);
  JsonDocument d;
  d["ok"] = true;
  sendJson(req, 200, d);
}

static void handleEvents(AsyncWebServerRequest* req) {
  s_requests++;
  if (!authorize(req)) return;
  Body* b = requireBody(req);
  if (!b) return;
  // Heap-allocated: the parsed document can be several KB.
  std::unique_ptr<core::EventRequest> er(new core::EventRequest());
  core::ParseStatus ps = core::parseEvent(b->data, b->len, *er);
  if (ps != core::ParseStatus::Ok) {
    sendError(req, 400, parseError(ps));
    return;
  }
  applyAndRespond(req, *er);
}

static void handleLegacyPost(AsyncWebServerRequest* req) {
  s_requests++;
  if (!app::config().legacyStatusEnabled) {
    sendEmpty(req, 404);
    return;
  }
  Body* b = requireBody(req);
  if (!b) return;
  std::unique_ptr<core::EventRequest> er(new core::EventRequest());
  core::ParseStatus ps = core::parseLegacyStatus(b->data, b->len, *er);
  if (ps != core::ParseStatus::Ok) {
    sendError(req, 400, parseError(ps));
    return;
  }
  applyAndRespond(req, *er);
}

static void handleLegacyGet(AsyncWebServerRequest* req) {
  s_requests++;
  if (!app::config().legacyStatusEnabled) {
    sendEmpty(req, 404);
    return;
  }
  JsonDocument d;
  JsonArray arr = d["sessions"].to<JsonArray>();
  app::withStore([&](core::SessionStore& s) {
    core::writeLegacySessions(s, app::nowMs(), arr);
    return 0;
  });
  sendJson(req, 200, d);
}

static void handleSessionsGet(AsyncWebServerRequest* req) {
  s_requests++;
  if (!authorize(req)) return;
  JsonDocument d;
  JsonArray arr = d["sessions"].to<JsonArray>();
  app::withStore([&](core::SessionStore& s) {
    core::writeSessions(s, app::nowMs(), app::epochNow(), arr);
    return 0;
  });
  sendJson(req, 200, d);
}

static void handleSessionsDelete(AsyncWebServerRequest* req) {
  s_requests++;
  if (!authorize(req)) return;
  // URL is /api/v1/sessions/{id}; ids may be URL-encoded.
  String url = req->url();
  const String prefix = "/api/v1/sessions/";
  if (!url.startsWith(prefix) || url.length() == prefix.length()) {
    sendError(req, 400, "missing session id");
    return;
  }
  String id = req->urlDecode(url.substring(prefix.length()));
  bool removed = app::withStore([&](core::SessionStore& s) { return s.remove(id.c_str()); });
  if (!removed) {
    sendError(req, 404, "no such session");
    return;
  }
  app::notify(app::Change::Sessions);
  JsonDocument d;
  d["ok"] = true;
  sendJson(req, 200, d);
}

static void handleHealth(AsyncWebServerRequest* req) {
  s_requests++;
  JsonDocument d;
  d["version"] = AGENTDECK_VERSION;
  d["api"] = "v1";
  d["uptime_s"] = millis() / 1000;
  d["free_heap"] = ESP.getFreeHeap();
  d["min_free_heap"] = ESP.getMinFreeHeap();
  d["free_psram"] = ESP.getFreePsram();
  d["rssi"] = WiFi.RSSI();
  d["ip"] = WiFi.localIP().toString();
  d["hostname"] = app::config().hostname;
  d["battery_pct"] = board::batteryPercent();
  d["battery_mv"] = board::batteryMillivolts();
  d["sd"] = sdcard::statusText(sdcard::status());
  uint32_t epoch = app::epochNow();
  if (epoch) d["time"] = epoch;
  else d["time"] = nullptr;
  d["sessions"] = app::withStore([](core::SessionStore& s) { return (uint32_t)s.count(); });
  sendJson(req, 200, d);
}

void begin() {
  s_server.on("/api/v1/health", HTTP_GET, handleHealth);
  s_server.on("/api/v1/events", HTTP_POST, handleEvents, nullptr, collectBody);
  // Registered on the collection path: the library also routes
  // /api/v1/sessions/<id> here, filtered by method.
  s_server.on("/api/v1/sessions", HTTP_GET, handleSessionsGet);
  s_server.on("/api/v1/sessions", HTTP_DELETE, handleSessionsDelete);
  s_server.on("/status", HTTP_POST, handleLegacyPost, nullptr, collectBody);
  s_server.on("/status", HTTP_GET, handleLegacyGet);
  s_server.onNotFound([](AsyncWebServerRequest* req) {
    s_requests++;
    sendEmpty(req, 404);
  });
  s_server.begin();
}

}  // namespace api
