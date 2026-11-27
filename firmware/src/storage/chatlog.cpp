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

// ~5.4 KB: kept in PSRAM, not internal RAM (allocated in begin()).
static core::ChatIndex* s_ix = nullptr;
static bool s_ok = false;
static char s_pendingId[core::kChatIdLen] = "";
static String s_pending;  // lines waiting for flush()

struct Lock {
  Lock() { xSemaphoreTake(board::spiMutex(), portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(board::spiMutex()); }
};

static String pathFor(const char* id) { return String(kDir) + "/" + id + ".jsonl"; }

void begin() {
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
  if (strcmp(s_pendingId, id) != 0) {
    flush();
    snprintf(s_pendingId, sizeof(s_pendingId), "%s", id);
  }
  size_t cap = strlen(text) * 2 + 64;  // JSON escaping can grow the text
  std::vector<char> buf(cap);
  size_t n = core::formatChatLine(app::epochNow(), k, text, buf.data(), cap - 1);
  if (!n) return;
  s_pending.concat(buf.data(), n);
  s_pending += '\n';
}

void flush() {
  if (!s_ok || s_pending.isEmpty() || !s_pendingId[0]) return;
  {
    Lock l;
    if (File f = SD.open(pathFor(s_pendingId), FILE_APPEND)) {
      f.write((const uint8_t*)s_pending.c_str(), s_pending.length());
      f.close();
    }
  }
  s_pending = "";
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

}  // namespace chatlog
