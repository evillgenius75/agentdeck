#include "chatlog.h"

#include <Arduino.h>
#include <SD.h>
#include <esp_heap_caps.h>

#include <new>
#include <vector>

#include "../app/state.h"
#include "../board/board.h"
#include "logger.h"
#include "sdcard.h"

namespace chatlog {

static constexpr const char* kDir = "/agentdeck/chats";
static constexpr const char* kIndex = "/agentdeck/chats/index.jsonl";
static constexpr size_t kTailBytes = 16 * 1024;
static constexpr const char* kReplyDir = "/agentdeck/replies";

// ~5.4 KB: kept in PSRAM, not internal RAM (allocated in begin()).
static core::ChatIndex* s_ix = nullptr;
static bool s_ok = false;
static char s_pendingId[core::kChatIdLen] = "";
static String s_pending;  // lines waiting for flush()
// P-1: append() runs on the UI task, flush() on the storage task.
static SemaphoreHandle_t s_pendMutex = nullptr;  // created first thing in begin()
struct PendLock {
  PendLock() { xSemaphoreTake(s_pendMutex, portMAX_DELAY); }
  ~PendLock() { xSemaphoreGive(s_pendMutex); }
};

struct Lock {
  Lock() { xSemaphoreTake(board::spiMutex(), portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(board::spiMutex()); }
};

static String pathFor(const char* id) { return String(kDir) + "/" + id + ".jsonl"; }

void begin() {
  if (!s_pendMutex) s_pendMutex = xSemaphoreCreateMutex();
  void* mem = heap_caps_malloc(sizeof(core::ChatIndex), MALLOC_CAP_SPIRAM);
  if (!mem) mem = malloc(sizeof(core::ChatIndex));  // no PSRAM: normal heap, so index() always works
  s_ix = new (mem) core::ChatIndex();
  if (sdcard::status() != sdcard::Status::Ok) return;
  Lock l;
  if (!SD.exists(kDir)) SD.mkdir(kDir);
  s_ix->clear();
  if (File f = SD.open(kIndex, FILE_READ)) {
    while (f.available()) {
      String line = f.readStringUntil('\n');
      s_ix->parseLine(line.c_str());
    }
    f.close();
  }
  s_ok = true;
  logger::printf("[chatlog] %u saved conversation(s)", (unsigned)s_ix->size());
}

bool available() { return s_ok; }
const core::ChatIndex& index() { return *s_ix; }  // begin() runs first at boot

static void writeIndex() {
  Lock l;
  File f = SD.open(kIndex, FILE_WRITE);  // truncates
  if (!f) return;
  char line[256];
  for (size_t i = 0; i < s_ix->size(); i++) {
    size_t n = core::ChatIndex::formatLine(s_ix->at(i), line, sizeof(line) - 1);
    if (!n) continue;
    line[n++] = '\n';
    f.write((const uint8_t*)line, n);
  }
  f.close();
}

void touch(const char* id, const char* firstQuestion) {
  if (!s_ok || !core::validChatId(id)) return;
  char evicted[core::kChatIdLen] = "";
  bool dropped = s_ix->touch(id, app::epochNow(), firstQuestion, evicted, sizeof(evicted));
  if (dropped && core::validChatId(evicted)) {
    Lock l;
    SD.remove(pathFor(evicted));
  }
  writeIndex();
}

void append(const char* id, core::ChatKind k, const char* text) {
  if (!s_ok || !core::validChatId(id) || !text || !*text) return;
  bool other;
  {
    PendLock p;
    other = strcmp(s_pendingId, id) != 0;
  }
  if (other) {
    flush();
    PendLock p;
    snprintf(s_pendingId, sizeof(s_pendingId), "%s", id);
  }
  // M-4: format into one reused PSRAM buffer (grown when needed) instead of a
  // fresh vector per line. JSON escaping can grow the text up to 6x for
  // control characters; 2x covers ordinary text and formatChatLine refuses
  // (returns 0) rather than overflow.
  static char* buf = nullptr;
  static size_t cap = 0;
  size_t want = strlen(text) * 2 + 64;
  if (want > cap) {
    char* nb = (char*)heap_caps_realloc(buf, want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!nb) return;
    buf = nb;
    cap = want;
  }
  size_t n = core::formatChatLine(app::epochNow(), k, text, buf, cap - 1);
  if (!n) return;
  PendLock p;
  s_pending.concat(buf, n);
  s_pending += '\n';
}

void flush() {
  String out;
  char id[core::kChatIdLen];
  {
    PendLock p;
    if (!s_ok || s_pending.isEmpty() || !s_pendingId[0]) return;
    out = std::move(s_pending);
    s_pending = "";
    snprintf(id, sizeof(id), "%s", s_pendingId);
  }
  if (sdcard::status() != sdcard::Status::Ok) return;  // card gone: drop it, don't pile up
  bool ok = false;
  {
    Lock l;
    if (File f = SD.open(pathFor(id), FILE_APPEND)) {
      ok = f.write((const uint8_t*)out.c_str(), out.length()) == out.length();
      f.close();
    }
  }
  if (!ok) sdcard::noteIoError();
}

bool load(const char* id, void (*cb)(core::ChatKind, const char*)) {
  if (!s_ok || !core::validChatId(id)) return false;
  if (!strcmp(s_pendingId, id)) flush();
  std::vector<String> lines;
  {
    Lock l;
    File f = SD.open(pathFor(id), FILE_READ);
    if (!f) return false;
    size_t size = f.size();
    if (size > kTailBytes) {
      f.seek(size - kTailBytes);
      f.readStringUntil('\n');  // skip the partial first line
    }
    while (f.available()) lines.push_back(f.readStringUntil('\n'));
    f.close();
  }
  static char* buf = (char*)heap_caps_malloc(kTailBytes, MALLOC_CAP_SPIRAM);  // keep internal RAM free
  if (!buf) return false;
  for (auto& line : lines) {
    core::ChatKind k;
    const char* text;
    if (core::parseChatLine(line.c_str(), k, text, buf, kTailBytes)) cb(k, text);
  }
  return true;
}

static String replyPath(const char* id) { return String(kReplyDir) + "/" + id + ".txt"; }

bool saveReply(const char* id, const char* title, const char* text, size_t len) {
  if (!s_ok || !core::validChatId(id) || !text) return false;
  Lock l;
  if (!SD.exists(kReplyDir)) SD.mkdir(kReplyDir);
  // Keep at most ~50 (64 KB each at worst): drop an old one to make room.
  if (File dir = SD.open(kReplyDir)) {
    int n = 0;
    String victim;
    for (File e = dir.openNextFile(); e; e = dir.openNextFile()) {
      if (!e.isDirectory()) {
        if (victim.isEmpty()) victim = String(kReplyDir) + "/" + e.name();
        n++;
      }
      e.close();
    }
    dir.close();
    if (n >= 50 && !victim.isEmpty()) SD.remove(victim);
  }
  File f = SD.open(replyPath(id), FILE_WRITE);  // truncates
  if (!f) return false;
  for (const char* p = title ? title : ""; *p; p++) f.write((uint8_t)(*p == '\n' ? ' ' : *p));
  f.write((uint8_t)'\n');
  bool ok = f.write((const uint8_t*)text, len) == len;
  f.close();
  return ok;
}

long loadReply(const char* id, char* title, size_t titleCap, char* text, size_t textCap) {
  if (!s_ok || !core::validChatId(id) || !title || !titleCap || !text || !textCap) return -1;
  Lock l;
  File f = SD.open(replyPath(id), FILE_READ);
  if (!f) return -1;
  String t = f.readStringUntil('\n');
  snprintf(title, titleCap, "%s", t.c_str());
  size_t n = f.read((uint8_t*)text, textCap - 1);
  f.close();
  text[n] = 0;
  return (long)n;
}

}  // namespace chatlog
