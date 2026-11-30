#include "server.h"

#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <esp_heap_caps.h>
#include <WiFi.h>

#include "../app/approvals.h"
#include "../app/ota.h"
#include "../app/state.h"
#include "../board/board.h"
#include "../board/watchdog.h"
#include "../core/api.h"
#include "../core/lanauth.h"
#include "../net/hub_client.h"
#include "../net/portal.h"
#include "../storage/sdcard.h"

namespace api {

static AsyncWebServer s_server(kPort);
static core::AuthRateLimiter s_limiter;  // only touched from the async_tcp task
static core::NonceRing s_nonces;         // v1.4.4: replayed signed requests (async_tcp task only)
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

static void collectBodyImpl(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total,
                            bool needAuth) {
  if (index == 0) {
    // M-8: no token, no buffer (the handler then answers 401 and counts the
    // failure once, in authorize()).
    if (needAuth) {  // v1.4.4: a well-formed signed header (the MAC needs the body, checked later)
      const AsyncWebHeader* h = req->getHeader("Authorization");
      core::SignedAuth tmp;
      if (!core::parseSignedAuth(h ? h->value().c_str() : nullptr, tmp)) return;
    }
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
  if (index + len > total || total > core::kMaxBodyBytes) {  // M-8: never trust the library's bounds
    b->tooBig = true;
    return;
  }
  memcpy(b->data + index, data, len);
  b->len = index + len;
  b->data[b->len] = 0;
}

static void collectBody(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
  collectBodyImpl(req, data, len, index, total, true);
}
// Legacy /status (off by default) has no token by design (PRD FR-2.4).
static void collectLegacyBody(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
  collectBodyImpl(req, data, len, index, total, false);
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

// v1.4.4 (SEC-6): the API isn't for phones on the sign-in pass-through.
static bool fromSoftAp(AsyncWebServerRequest* req) {
  if (!portal::sessionActive()) return false;
  return req->client()->localIP() == WiFi.softAPIP();
}

// Checks the signed request (v1.4.4, audit S-3) with the per-IP rate limit
// (NFR-7) without responding: 0 = ok, else the status to send (403, 429 or
// 401). `body` is what the signature's body hash covers (empty for GET,
// DELETE and the OTA image, which carries its own signature). On success
// `nonceOut` (17 bytes, may be null) gets the request's nonce.
// v1.5.0 (re-audit N-9/N-15): the signed path is the URL-decoded path, plus
// "?" and the decoded query parameters joined by "&" in received order.
static String signedPath(AsyncWebServerRequest* req) {
  String p = req->url();
  bool first = true;
  for (size_t i = 0; i < req->params(); i++) {
    const AsyncWebParameter* q = req->getParam(i);
    if (!q || q->isPost() || q->isFile()) continue;
    p += first ? '?' : '&';
    p += q->name();
    p += '=';
    p += q->value();
    first = false;
  }
  return p;
}

static int checkAuth(AsyncWebServerRequest* req, const char* body, size_t len, char* nonceOut = nullptr) {
  if (fromSoftAp(req)) return 403;
  // v1.5.0 (N-2): after a reboot the nonce ring is empty, so nothing signed
  // before the first NTP time this boot is accepted.
  static bool s_floored = false;
  if (!s_floored && app::epochNow()) {
    s_nonces.raiseFloor(app::epochNow() - 2);
    s_floored = true;
  }
  uint32_t ip = remoteIp(req);
  uint32_t now = millis();
  if (s_limiter.blocked(ip, now)) return 429;
  const AsyncWebHeader* h = req->getHeader("Authorization");
  char bodySha[65];
  core::sha256Hex(body ? body : "", body ? len : 0, bodySha);
  core::SignedAuth a;
  core::AuthResult r = core::verifyRequest(app::config().token, h ? h->value().c_str() : nullptr,
                                           req->methodToString(), signedPath(req).c_str(), bodySha, app::epochNow(), &a);
  if (r == core::AuthResult::Ok && s_nonces.replayed(a.nonce, a.ts)) r = core::AuthResult::Replay;
  if (r != core::AuthResult::Ok) {
    s_limiter.recordFailure(ip, now);
    s_authFailures++;
    return 401;
  }
  s_nonces.add(a.nonce, a.ts);
  if (nonceOut) memcpy(nonceOut, a.nonce, core::kNonceLen + 1);
  return 0;
}

// Like checkAuth over the collected body (if any), but sends the error (401
// has an empty body, FR-2.1) and returns false if the request must stop here.
static bool authorize(AsyncWebServerRequest* req, char* nonceOut = nullptr) {
  Body* b = (Body*)req->_tempObject;
  if (b && b->tooBig) {
    sendEmpty(req, 413);
    return false;
  }
  int code = checkAuth(req, b ? b->data : nullptr, b ? b->len : 0, nonceOut);
  if (code) sendEmpty(req, code);
  return code == 0;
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
  if (!app::config().legacyStatusEnabled || fromSoftAp(req)) {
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
  if (!app::config().legacyStatusEnabled || fromSoftAp(req)) {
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

// ---- approvals (FR-2, FR-6) -------------------------------------------------
// Long-polls are paused requests answered later from the UI task by loop(),
// so no handler ever blocks the async_tcp task.
static constexpr uint32_t kMaxWaitS = 25;
static constexpr size_t kMaxWaiters = 8;
struct Waiter {
  bool used;
  char id[core::kApprovalIdLen];
  char nonce[core::kNonceLen + 1];  // the poll's own nonce: the decision is signed over it
  uint32_t deadlineMs;
  AsyncWebServerRequestPtr req;
};
static Waiter s_waiters[kMaxWaiters];
static SemaphoreHandle_t s_waitMutex;

static String idFromUrl(AsyncWebServerRequest* req, const char* prefix) {
  String url = req->url();
  size_t n = strlen(prefix);
  if (!url.startsWith(prefix) || url.length() <= n) return String();
  return req->urlDecode(url.substring(n));
}

// `nonce` (the poll request's): an allow/deny answer carries the device's
// HMAC over (id, decision, poll nonce, create nonce), which the hook
// requires (S-3; v1.5.0 N-1 binds it to the create request).
static void sendApproval(AsyncWebServerRequest* req, const core::Approval& a, const char* nonce = nullptr) {
  JsonDocument d;
  core::writeApproval(a, app::nowMs(), d.to<JsonObject>());
  String out;
  serializeJson(d, out);
  AsyncWebServerResponse* resp = req->beginResponse(200, "application/json", out);
  const char* decision = d["decision"] | "";
  if (nonce && nonce[0] && (!strcmp(decision, "allow") || !strcmp(decision, "deny"))) {
    char sig[65];
    core::decisionSig(app::config().token, a.id, decision, nonce, a.createNonce, sig);
    resp->addHeader("X-AgentDeck-Sig", sig);
  }
  req->send(resp);
}

// Copy of an approval's state for answering outside the store lock.
static bool lookupApproval(const char* id, core::Approval* out) {
  return app::withAll([&](core::SessionStore&, core::ApprovalQueue& q) {
    const core::Approval* a = q.find(id);
    if (a) {
      out->used = true;
      memcpy(out->id, a->id, sizeof(out->id));
      out->decision = a->decision;
      out->createdMs = a->createdMs;
      out->timeoutMs = a->timeoutMs;
      out->reasonOpen = a->reasonOpen;
      out->reasonUntilMs = a->reasonUntilMs;
      memcpy(out->message, a->message, sizeof(out->message));
      memcpy(out->createNonce, a->createNonce, sizeof(out->createNonce));
    }
    return a != nullptr;
  });
}

static void handleApprovalCreate(AsyncWebServerRequest* req) {
  s_requests++;
  char nonce[core::kNonceLen + 1] = {0};
  if (!authorize(req, nonce)) return;
  if (!app::epochNow()) {  // v1.5.0 (N-2): no replay floor until the clock is set
    sendError(req, 503, "clock not set");
    return;
  }
  Body* b = requireBody(req);
  if (!b) return;
  std::unique_ptr<core::ApprovalBody> ab(new core::ApprovalBody());
  core::ParseStatus ps = core::parseApproval(b->data, b->len, *ab);
  if (ps != core::ParseStatus::Ok) {
    sendError(req, 400, parseError(ps));
    return;
  }
  ab->req.createNonce = nonce;
  char id[core::kApprovalIdLen];
  if (approvals::create(ab->req, id, sizeof(id)) != approvals::CreateResult::Ok) {
    sendError(req, 503, "too many pending approvals");
    return;
  }
  app::notify(app::Change::Sessions);
  JsonDocument d;
  d["id"] = id;
  String out;
  serializeJson(d, out);
  AsyncWebServerResponse* resp = req->beginResponse(201, "application/json", out);
  char sig[65];
  core::createdSig(app::config().token, id, nonce, sig);  // N-1: the hook checks the id is for its request
  resp->addHeader("X-AgentDeck-Sig", sig);
  req->send(resp);
}

static void handleApprovalGet(AsyncWebServerRequest* req) {
  s_requests++;
  char nonce[core::kNonceLen + 1] = {0};
  if (!authorize(req, nonce)) return;
  String id = idFromUrl(req, "/api/v1/approvals/");
  core::Approval a{};
  if (id.isEmpty() || !lookupApproval(id.c_str(), &a)) {
    sendError(req, 404, "no such approval");
    return;
  }
  uint32_t wait = 0;
  if (const AsyncWebParameter* p = req->getParam("wait")) wait = (uint32_t)p->value().toInt();
  if (wait > kMaxWaitS) wait = kMaxWaitS;
  uint32_t now = app::nowMs();
  if (a.answered(now) || wait == 0) {
    sendApproval(req, a, nonce);
    return;
  }
  uint32_t deadline = now + wait * 1000u;
  // Answer at expiry (or when the deny-reason window closes) at the latest;
  // the queue resolves it on the next tick.
  uint32_t expiry = a.reasonOpen ? a.reasonUntilMs + 500 : now + a.remainingMs(now) + 1500;
  if ((int32_t)(expiry - deadline) < 0) deadline = expiry;
  xSemaphoreTake(s_waitMutex, portMAX_DELAY);
  Waiter* w = nullptr;
  for (auto& x : s_waiters)
    if (!x.used) { w = &x; break; }
  if (w) {
    w->used = true;
    core::copyStr(w->id, sizeof(w->id), id.c_str());
    memcpy(w->nonce, nonce, sizeof(w->nonce));
    w->deadlineMs = deadline;
    w->req = req->pause();
  }
  xSemaphoreGive(s_waitMutex);
  if (!w) sendApproval(req, a, nonce);  // no free slot: answer now, the hook re-polls
}

static void handleApprovalDelete(AsyncWebServerRequest* req) {
  s_requests++;
  if (!authorize(req)) return;
  String id = idFromUrl(req, "/api/v1/approvals/");
  core::Approval a{};
  if (id.isEmpty() || !lookupApproval(id.c_str(), &a)) {
    sendError(req, 404, "no such approval");
    return;
  }
  if (approvals::cancel(id.c_str())) {
    app::notify(app::Change::Sessions);
    lookupApproval(id.c_str(), &a);
  }
  sendApproval(req, a);  // idempotent: reports the final state
}

void loop() {
  uint32_t now = app::nowMs();
  struct Ready {
    char id[core::kApprovalIdLen];
    char nonce[core::kNonceLen + 1];
    AsyncWebServerRequestPtr req;
  };
  Ready ready[kMaxWaiters];
  size_t n = 0;
  xSemaphoreTake(s_waitMutex, portMAX_DELAY);
  for (auto& w : s_waiters) {
    if (!w.used) continue;
    if (w.req.expired()) {  // client went away
      w = Waiter{};
      continue;
    }
    core::Approval a{};
    bool found = lookupApproval(w.id, &a);
    if (!found || a.answered(now) || (int32_t)(now - w.deadlineMs) >= 0) {
      memcpy(ready[n].id, w.id, sizeof(w.id));
      memcpy(ready[n].nonce, w.nonce, sizeof(w.nonce));
      ready[n].req = std::move(w.req);
      n++;
      w = Waiter{};
    }
  }
  xSemaphoreGive(s_waitMutex);
  for (size_t i = 0; i < n; i++) {
    auto req = ready[i].req.lock();
    if (!req) continue;
    core::Approval a{};
    if (lookupApproval(ready[i].id, &a)) sendApproval(req.get(), a, ready[i].nonce);
    else sendError(req.get(), 404, "no such approval");
  }
}

// ---- firmware update (M6, FR-9.1) --------------------------------------------
// POST /api/v1/ota, body = firmware.bin, headers X-Firmware-Version and
// X-Firmware-MD5. Streams into the spare partition; installing needs a
// confirmation on the device. Per-request state lives in _tempObject.
struct OtaReq {
  int code;  // 202 while accepted, else the error status
  char err[80];
};

static void otaBody(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
  OtaReq* r = (OtaReq*)req->_tempObject;
  if (index == 0) {
    r = (OtaReq*)calloc(1, sizeof(OtaReq));
    req->_tempObject = r;
    if (!r) return;
    const AsyncWebHeader* v = req->getHeader("X-Firmware-Version");
    const AsyncWebHeader* m = req->getHeader("X-Firmware-MD5");
    const AsyncWebHeader* g = req->getHeader("X-Firmware-Signature");
    // The image is ECDSA-signed (SEC-2); v1.5.0 (N-9): the request signature
    // covers that signature header, so a captured request can't carry another image.
    const char* gs = g ? g->value().c_str() : "";
    if (int a = checkAuth(req, gs, strlen(gs))) {
      r->code = a;
      return;
    }
    if (!app::epochNow()) {  // N-2: no replay floor until the clock is set
      r->code = 503;
      snprintf(r->err, sizeof(r->err), "clock not set");
      return;
    }
    if (!ota::uploadStart(total, v ? v->value().c_str() : "", m ? m->value().c_str() : nullptr,
                          g ? g->value().c_str() : nullptr, r->err, sizeof(r->err))) {
      r->code = ota::state() == core::OtaState::Receiving || ota::state() == core::OtaState::Awaiting ? 409 : 400;
      return;
    }
    r->code = 202;
    req->onDisconnect([] { ota::uploadAbort("connection lost"); });  // no-op once finished
  }
  if (!r || r->code != 202) return;
  if (!ota::uploadChunk(data, len)) {
    r->code = 500;
    snprintf(r->err, sizeof(r->err), "flash write failed");
    ota::uploadAbort("flash write failed");
    return;
  }
  if (index + len == total) ota::uploadFinish();
}

static void sendOtaState(AsyncWebServerRequest* req, int code) {
  JsonDocument d;
  char version[core::kOtaVersionLen], reason[core::kOtaReasonLen];
  size_t bytes = 0;
  ota::info(version, sizeof(version), &bytes, reason, sizeof(reason));
  d["state"] = core::otaStateName(ota::state());
  d["version"] = version;
  d["bytes"] = bytes;
  if (reason[0]) d["reason"] = reason;
  d["running"] = AGENTDECK_VERSION;
  if (ota::verifying()) d["verifying"] = true;  // v1.4.4: signature check still running
  sendJson(req, code, d);
}

static void handleOtaPost(AsyncWebServerRequest* req) {
  s_requests++;
  OtaReq* r = (OtaReq*)req->_tempObject;
  if (!r) {  // no body reached us (e.g. sent as a form): still check the token first
    if (!authorize(req)) return;
    return sendError(req, 400, "empty body (send the image as application/octet-stream)");
  }
  if (r->code == 401 || r->code == 403 || r->code == 429) return sendEmpty(req, r->code);
  if (r->code != 202) return sendError(req, r->code, r->err);
  if (ota::state() == core::OtaState::Awaiting || ota::verifying()) return sendOtaState(req, 202);
  sendOtaState(req, 400);  // received but rejected (MD5, invalid image, incomplete)
}

static void handleOtaGet(AsyncWebServerRequest* req) {
  s_requests++;
  if (!authorize(req)) return;
  sendOtaState(req, 200);
}

static bool s_started = false;
bool started() { return s_started; }

// M-6: free stack (bytes never used) of each task, by name.
static void writeStacks(JsonObject o) {
  static const char* kTasks[] = {"loopTask", "hub", "relay", "portal", "mic", "audio", "async_tcp", "storage"};
  for (const char* n : kTasks) {
    TaskHandle_t h = xTaskGetHandle(n);
    if (h) o[n] = (uint32_t)uxTaskGetStackHighWaterMark(h);
  }
}

void writeHealth(JsonDocument& d) {
  d["version"] = AGENTDECK_VERSION;
  d["api"] = "v1";
  d["uptime_s"] = millis() / 1000;
  d["free_heap"] = ESP.getFreeHeap();
  d["min_free_heap"] = ESP.getMinFreeHeap();
  d["largest_free_block"] = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  d["free_psram"] = ESP.getFreePsram();
  d["reset_reason"] = watchdog::resetReason();
  d["boot_partition"] = ota::runningPartition();
  d["ota_pending_verify"] = ota::pendingVerify();
  if (ota::rolledBackFrom()[0]) d["ota_rolled_back_from"] = ota::rolledBackFrom();
  hub::Status hs = hub::status();  // v1.1: relay hub stream
  d["hub"] = hs == hub::Status::Connected ? "connected" : hs == hub::Status::Connecting ? "connecting" : "off";
  d["net"] = core::netStatusName(portal::status());  // v1.2: online / portal / no_internet
  d["mac"] = WiFi.macAddress();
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
  d["pending_approvals"] = app::withAll([](core::SessionStore&, core::ApprovalQueue& q) { return (uint32_t)q.pendingCount(); });
  d["loop_max_ms"] = app::loopMaxMs();
  writeStacks(d["stack_free"].to<JsonObject>());
}

// v1.4.4 (SEC-8): without a signed request, only {ok, version, api}.
static void handleHealth(AsyncWebServerRequest* req) {
  s_requests++;
  if (fromSoftAp(req)) return sendEmpty(req, 403);
  JsonDocument d;
  if (req->hasHeader("Authorization") && checkAuth(req, nullptr, 0) == 0) {
    writeHealth(d);
  } else {
    d["ok"] = true;
    d["version"] = AGENTDECK_VERSION;
    d["api"] = "v1";
  }
  sendJson(req, 200, d);
}

void begin() {
  s_waitMutex = xSemaphoreCreateMutex();
  s_server.on("/api/v1/approvals", HTTP_POST, handleApprovalCreate, nullptr, collectBody);
  s_server.on("/api/v1/approvals", HTTP_GET, handleApprovalGet);
  s_server.on("/api/v1/approvals", HTTP_DELETE, handleApprovalDelete);
  s_server.on("/api/v1/health", HTTP_GET, handleHealth);
  s_server.on("/api/v1/ota", HTTP_POST, handleOtaPost, nullptr, otaBody);
  s_server.on("/api/v1/ota", HTTP_GET, handleOtaGet);
  s_server.on("/api/v1/events", HTTP_POST, handleEvents, nullptr, collectBody);
  // Registered on the collection path: the library also routes
  // /api/v1/sessions/<id> here, filtered by method.
  s_server.on("/api/v1/sessions", HTTP_GET, handleSessionsGet);
  s_server.on("/api/v1/sessions", HTTP_DELETE, handleSessionsDelete);
  s_server.on("/status", HTTP_POST, handleLegacyPost, nullptr, collectLegacyBody);
  s_server.on("/status", HTTP_GET, handleLegacyGet);
  s_server.onNotFound([](AsyncWebServerRequest* req) {
    s_requests++;
    sendEmpty(req, 404);
  });
  s_server.begin();
  s_started = true;
}

}  // namespace api
