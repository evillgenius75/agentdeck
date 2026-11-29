#include "relay_client.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include "../app/state.h"
#include "../core/chunked.h"
#include "../core/config.h"
#include "../storage/logger.h"
#include "relay_certs.h"

namespace relay {

static constexpr uint32_t kConnectTimeoutMs = 12000;
static constexpr uint32_t kIdleTimeoutMs = 90000;    // no bytes at all for this long
static constexpr uint32_t kTotalTimeoutMs = 200000;  // relay caps a reply at 180 s
static constexpr size_t kMaxLine = 4096;

enum class Op : uint8_t { Chat, Transcribe, Projects, Runners, StartTask, StopTask, Models, TaskReply };

struct Request {
  Op op;
  char* text;          // chat message / task JSON body / task id (heap), or null
  const uint8_t* audio;  // transcribe: ADPCM bytes, owned by the caller
  size_t bytes;
};
static QueueHandle_t s_requests;  // Request* (heap)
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
struct Conn {
  WiFiClientSecure tls;
  WiFiClient plain;
  Client* c = nullptr;
  Url u;
  uint32_t t0 = 0;
  uint32_t lastByte = 0;
  // M-5: reads come out of this buffer, refilled in blocks (not byte by byte).
  uint8_t rb[512];
  uint16_t rpos = 0, rlen = 0;
};

// Next buffered byte: -2 if none has arrived yet, -1 if the connection closed.
static int nextByte(Conn& k) {
  if (k.rpos < k.rlen) return k.rb[k.rpos++];
  int a = k.c->available();
  if (a <= 0) return k.c->connected() ? -2 : -1;
  int n = k.c->read(k.rb, a < (int)sizeof(k.rb) ? a : (int)sizeof(k.rb));
  if (n <= 0) return -2;
  k.rlen = (uint16_t)n;
  k.rpos = 1;
  return k.rb[0];
}

static bool readLine(Conn& k, String& line) {
  line = "";
  while (true) {
    if (s_cancel) return false;
    uint32_t now = millis();
    if (now - k.t0 > kTotalTimeoutMs || now - k.lastByte > kIdleTimeoutMs) return false;
    int ch = nextByte(k);
    if (ch == -1) return line.length() > 0;  // last line without newline
    if (ch == -2) {
      delay(5);
      continue;
    }
    k.lastByte = millis();
    if (ch == '\n') return true;
    if (ch != '\r' && line.length() < kMaxLine) line += (char)ch;
  }
}

// Read one byte. Returns -1 on timeout/cancel/close.
static int readByte(Conn& k) {
  while (true) {
    if (s_cancel) return -1;
    uint32_t now = millis();
    if (now - k.t0 > kTotalTimeoutMs || now - k.lastByte > kIdleTimeoutMs) return -1;
    int ch = nextByte(k);
    if (ch == -1) return -1;
    if (ch >= 0) {
      k.lastByte = now;
      return ch;
    }
    delay(5);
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

// Connect to the relay. On failure pushes an error event and returns null.

static bool openConn(Conn& k, const char* what) {
  auto& cfg = app::config();
  if (!parseUrl(cfg.relayUrl, k.u)) {
    push(EventKind::Error, "Chat server URL is not valid (Settings > Chat server).");
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    push(EventKind::Error, "No Wi-Fi connection.");
    return false;
  }
  k.c = &k.plain;
  if (k.u.tls) {
    k.tls.setCACert(kRelayRootCAs);
    k.tls.setHandshakeTimeout(kConnectTimeoutMs / 1000);
    k.c = &k.tls;
  }
  k.t0 = millis();
  bool ok = k.u.tls ? k.tls.connect(k.u.host.c_str(), k.u.port, kConnectTimeoutMs)
                    : k.plain.connect(k.u.host.c_str(), k.u.port, kConnectTimeoutMs);
  if (!ok) {
    char err[128] = "";
    if (k.u.tls) k.tls.lastError(err, sizeof(err));
    logger::printf("[%s] connect to %s:%u failed %s", what, k.u.host.c_str(), k.u.port, err);
    push(EventKind::Error, "Couldn't reach the chat server.");
    return false;
  }
  logger::printf("[%s] connected to %s in %lu ms", what, k.u.host.c_str(), (unsigned long)(millis() - k.t0));
  k.lastByte = millis();
  return true;
}

// Request line + common headers (ends with "Content-Length: N\r\n\r\n").
static String requestHead(const Conn& k, const char* path, const char* type, const char* accept, size_t len,
                          const char* method = "POST") {
  String req;
  req.reserve(320);
  req += String(method) + " " + k.u.prefix + path + " HTTP/1.1\r\nHost: " + k.u.host + "\r\nAuthorization: Bearer ";
  req += app::config().relayToken;
  req += "\r\nContent-Type: ";
  req += type;
  req += "\r\nAccept: ";
  req += accept;
  req += "\r\nConnection: close\r\nContent-Length: ";
  req += String((unsigned long)len) + "\r\n\r\n";
  return req;
}

// Read the status line and headers. Returns false (after pushing an error) on
// a timeout or a non-200 status; `onError` maps relay-specific codes first.
// `notFound` (optional) is set on a 404; an `onError` result of "" means the
// caller handles that code itself (no error event).
static bool readHead(Conn& k, bool& chunked, const char* (*onError)(int), bool* notFound = nullptr) {
  String line;
  if (!readLine(k, line)) {
    push(EventKind::Error, s_cancel ? "Stopped." : "No answer from the chat server.");
    return false;
  }
  int code = 0;
  sscanf(line.c_str(), "HTTP/%*s %d", &code);
  chunked = false;
  while (readLine(k, line) && line.length()) {
    line.toLowerCase();
    if (line.startsWith("transfer-encoding:") && line.indexOf("chunked") >= 0) chunked = true;
  }
  if (code >= 200 && code < 300) return true;  // 201 Created for a new task (v1.1)
  if (notFound) *notFound = code == 404;
  const char* msg = onError ? onError(code) : nullptr;
  if (msg && !*msg) {
    logger::printf("[relay] HTTP %d", code);
    return false;
  }
  if (!msg) msg = httpError(code);
  char buf[64];
  if (!msg) {
    snprintf(buf, sizeof(buf), "Chat server error (HTTP %d).", code);
    msg = buf;
  }
  logger::printf("[relay] HTTP %d", code);
  push(EventKind::Error, msg);
  return false;
}

static const char* chatError(int code) {
  if (code == 404) newConversation();
  return nullptr;
}

static void runRequest(const char* message) {
  JsonDocument body;
  xSemaphoreTake(s_convMutex, portMAX_DELAY);
  if (s_conversation[0]) body["conversation"] = s_conversation;
  else body["conversation"] = nullptr;
  xSemaphoreGive(s_convMutex);
  body["message"] = message;
  if (app::config().chatModel[0]) body["model"] = app::config().chatModel;  // v1.4
  String json;
  serializeJson(body, json);

  Conn k;
  if (!openConn(k, "chat")) return;
  Client* c = k.c;
  String req = requestHead(k, "/v1/chat", "application/json", "application/x-ndjson", json.length());
  req += json;
  c->write((const uint8_t*)req.c_str(), req.length());

  bool chunked = false;
  if (!readHead(k, chunked, chatError)) {
    c->stop();
    return;
  }
  String line;
  // The relay replies with HTTP/1.0 framing (body ends at close), but Tailscale
  // Funnel re-chunks it for HTTP/1.1 clients, so decode chunks when present.
  bool sawDone = false;
  core::ChunkedDecoder dechunk;
  line = "";
  while (!sawDone) {
    int ch = readByte(k);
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
  logger::printf("[chat] reply finished in %lu ms%s", (unsigned long)(millis() - k.t0), sawDone ? "" : " (incomplete)");
}

static const char* transcribeError(int code) {
  switch (code) {
    case 413: return "That recording is too long.";
    case 503: return "Speech service unavailable on the server.";
    default: return nullptr;
  }
}

// M5d: upload a recording, get the transcript back as one Transcript event.
static void runTranscribe(const uint8_t* audio, size_t bytes) {
  Conn k;
  if (!openConn(k, "voice")) return;
  Client* c = k.c;
  String head = requestHead(k, "/v1/transcribe", "audio/x-ima-adpcm;rate=16000;block=256", "application/json", bytes);
  c->write((const uint8_t*)head.c_str(), head.length());
  const uint8_t* p = audio;
  size_t sent = 0;
  while (sent < bytes) {
    if (s_cancel || !c->connected()) break;
    size_t n = bytes - sent > 16384 ? 16384 : bytes - sent;  // bigger TLS records, less overhead
    size_t w = c->write(p + sent, n);
    if (w == 0) break;
    sent += w;
  }
  if (sent < bytes) {
    push(EventKind::Error, s_cancel ? "Stopped." : "Upload failed.");
    c->stop();
    return;
  }
  logger::printf("[voice] uploaded %u bytes in %lu ms", (unsigned)bytes, (unsigned long)(millis() - k.t0));

  bool chunked = false;
  if (!readHead(k, chunked, transcribeError)) {
    c->stop();
    return;
  }
  String body;
  core::ChunkedDecoder dechunk;
  while (body.length() < 8192) {
    int ch = readByte(k);
    if (ch < 0) break;
    if (chunked) {
      ch = dechunk.feed((uint8_t)ch);
      if (dechunk.error() || dechunk.done()) break;
      if (ch < 0) continue;
    }
    body += (char)ch;
  }
  c->stop();
  JsonDocument d;
  if (deserializeJson(d, body) != DeserializationError::Ok || !d["text"].is<const char*>()) {
    push(EventKind::Error, s_cancel ? "Stopped." : "Couldn't read the transcript.");
    return;
  }
  logger::printf("[voice] transcript in %lu ms", (unsigned long)(millis() - k.t0));
  push(EventKind::Transcript, d["text"]);
}

// ---- v1.1 tasks (M9) ----------------------------------------------------------

static const char* taskError(int code) {
  switch (code) {
    case 404: return "That project isn't on the list, or its machine went offline. Try /task again.";
    case 409: return "Two tasks are already running on the server; stop one first.";
    case 413: return "That task description is too long.";
    default: return nullptr;
  }
}

static const char* runnersError(int code) {
  return code == 404 ? "" : nullptr;  // older relay: readHead stays quiet, we fall back to /v1/projects
}

// Returns true when GET /v1/runners got a 404 (older relay): the caller then
// runs Op::Projects with arg "runners" once this connection is gone (two TLS
// clients wouldn't fit on this task's stack together).
static bool runTaskOp(Op op, const char* arg) {
  Conn k;
  if (!openConn(k, "task")) return false;
  Client* c = k.c;
  String path = op == Op::Projects  ? "/v1/projects"
                : op == Op::Runners ? "/v1/runners"
                : op == Op::Models ? "/v1/models"
                : op == Op::StartTask ? "/v1/tasks"
                                      : String("/v1/tasks/") + arg;
  const char* method = op == Op::StartTask ? "POST" : op == Op::StopTask ? "DELETE" : "GET";
  size_t len = op == Op::StartTask ? strlen(arg) : 0;
  String req = requestHead(k, path.c_str(), "application/json", "application/json", len, method);
  if (op == Op::StartTask) req += arg;
  c->write((const uint8_t*)req.c_str(), req.length());
  bool chunked = false;
  bool notFound = false;
  if (!readHead(k, chunked, (op == Op::Runners || op == Op::Models || op == Op::TaskReply) ? runnersError : taskError,
                &notFound)) {
    c->stop();
    if (op == Op::TaskReply && notFound) {  // relay restarted, task too old, or an older relay
      push(EventKind::TaskReply, "");
      return false;
    }
    if (op == Op::Models && notFound) {  // older relay: no model choice
      push(EventKind::Models, "");
      return false;
    }
    if (op == Op::Runners && notFound) {
      logger::printf("[task] relay has no /v1/runners; using /v1/projects");
      return true;
    }
    return false;
  }
  String body;
  core::ChunkedDecoder dechunk;
  // 8 runners x 16 projects fits in 8 KB; a reply piece (4 KB of text, JSON
  // escaped, plus the prompt on the first) in 32 KB.
  const size_t cap = op == Op::TaskReply ? 32768 : 8192;
  if (op == Op::TaskReply) body.reserve(8192);
  while (body.length() < cap) {
    int ch = readByte(k);
    if (ch < 0) break;
    if (chunked) {
      ch = dechunk.feed((uint8_t)ch);
      if (dechunk.error() || dechunk.done()) break;
      if (ch < 0) continue;
    }
    body += (char)ch;
  }
  c->stop();
  if (op == Op::TaskReply) {  // parsed on the UI side (core/taskreply)
    push(EventKind::TaskReply, body.c_str());
    return false;
  }
  JsonDocument d;
  if (deserializeJson(d, body) != DeserializationError::Ok) {
    push(EventKind::Error, "Couldn't read the server's answer.");
    return false;
  }
  if (op == Op::Projects && !strcmp(arg, "runners")) {  // v1.3 fallback for an older relay
    JsonDocument out;
    JsonObject r = out["runners"].add<JsonObject>();
    r["name"] = "server";
    r["online"] = true;
    r["legacy"] = true;
    JsonArray ps = r["projects"].to<JsonArray>();
    for (JsonVariantConst v : d["projects"].as<JsonArrayConst>()) {
      const char* n = v | "";
      if (*n) ps.add(n);
    }
    String json;
    serializeJson(out, json);
    push(EventKind::Runners, json.c_str());
  } else if (op == Op::Projects) {
    String names;
    for (JsonVariantConst v : d["projects"].as<JsonArrayConst>()) {
      const char* n = v | "";
      if (!*n) continue;
      if (names.length()) names += '\n';
      names += n;
    }
    push(EventKind::Projects, names.c_str());
  } else if (op == Op::Runners) {
    push(EventKind::Runners, body.c_str());
  } else if (op == Op::Models) {
    String names;
    for (JsonVariantConst v : d["models"].as<JsonArrayConst>()) {
      const char* n = v | "";
      if (!*n || !core::validModel(n)) continue;
      if (names.length()) names += '\n';
      names += n;
    }
    push(EventKind::Models, names.c_str());
  } else if (op == Op::StartTask) {
    String t = String((const char*)(d["id"] | "")) + "\t" + (const char*)(d["project"] | "") + "\t" +
               (const char*)(d["runner"] | "");
    logger::printf("[task] started %s", t.c_str());
    push(EventKind::TaskStarted, t.c_str());
  } else {
    push(EventKind::TaskStopped, d["project"] | "");
  }
  return false;
}

static void task(void*) {
  for (;;) {
    Request* r = nullptr;
    if (xQueueReceive(s_requests, &r, portMAX_DELAY) != pdTRUE || !r) continue;
    s_cancel = false;
    switch (r->op) {
      case Op::Transcribe: runTranscribe(r->audio, r->bytes); break;
      case Op::Chat: runRequest(r->text); break;
      default:
        if (runTaskOp(r->op, r->text ? r->text : "")) runTaskOp(Op::Projects, "runners");  // v1.3 fallback
        break;
    }
    if (r->text) free(r->text);
    delete r;
    s_busy = false;
    app::notify(app::Change::Chat);
  }
}

void begin() {
  s_requests = xQueueCreate(1, sizeof(Request*));
  s_events = xQueueCreate(48, sizeof(Event));
  s_convMutex = xSemaphoreCreateMutex();
  // TLS handshakes need a deep stack.
  xTaskCreatePinnedToCore(task, "relay", 12288, nullptr, 2, nullptr, 0);
}

bool configured() { return app::config().relayUrl[0] != 0; }
bool busy() { return s_busy; }

static bool enqueue(Request* r) {
  s_busy = true;
  if (xQueueSend(s_requests, &r, 0) != pdTRUE) {
    s_busy = false;
    if (r->text) free(r->text);
    delete r;
    return false;
  }
  return true;
}

bool send(const char* message) {
  if (s_busy || !configured() || !message || !*message) return false;
  char* m = dupStr(message, strlen(message));
  if (!m) return false;
  return enqueue(new Request{Op::Chat, m, nullptr, 0});
}

static bool enqueueText(Op op, const char* text) {
  if (s_busy || !configured()) return false;
  char* m = text ? dupStr(text, strlen(text)) : nullptr;
  if (text && !m) return false;
  return enqueue(new Request{op, m, nullptr, 0});
}

bool listProjects() { return enqueueText(Op::Projects, nullptr); }
bool listRunners() { return enqueueText(Op::Runners, nullptr); }
bool listModels() { return enqueueText(Op::Models, nullptr); }

bool startTask(const char* runner, const char* project, const char* prompt, const char* model) {
  if (!project || !*project || !prompt || !*prompt) return false;
  JsonDocument d;
  if (runner && *runner) d["runner"] = runner;
  if (model && *model) d["model"] = model;
  d["project"] = project;
  d["prompt"] = prompt;
  String body;
  serializeJson(d, body);
  return enqueueText(Op::StartTask, body.c_str());
}

bool taskReply(const char* taskId, uint32_t offset) {
  if (!taskId || strlen(taskId) != 36) return false;
  for (const char* p = taskId; *p; p++)
    if (!isxdigit((unsigned char)*p) && *p != '-') return false;  // goes into the URL path
  char path[80];
  snprintf(path, sizeof(path), "%s/reply?offset=%lu", taskId, (unsigned long)offset);
  return enqueueText(Op::TaskReply, path);
}

bool stopTask(const char* taskId) {
  if (!taskId || strlen(taskId) != 36) return false;
  for (const char* p = taskId; *p; p++)
    if (!isxdigit((unsigned char)*p) && *p != '-') return false;  // goes into the URL path
  return enqueueText(Op::StopTask, taskId);
}

bool transcribe(const uint8_t* adpcm, size_t bytes) {
  if (s_busy || !configured() || !adpcm || !bytes) return false;
  return enqueue(new Request{Op::Transcribe, nullptr, adpcm, bytes});
}

void cancel() {
  if (s_busy) s_cancel = true;
}

void conversation(char* out, size_t cap) {
  xSemaphoreTake(s_convMutex, portMAX_DELAY);
  snprintf(out, cap, "%s", s_conversation);
  xSemaphoreGive(s_convMutex);
}

void setConversation(const char* id) {
  xSemaphoreTake(s_convMutex, portMAX_DELAY);
  snprintf(s_conversation, sizeof(s_conversation), "%s", id ? id : "");
  xSemaphoreGive(s_convMutex);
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
