#include "logger.h"

#include <Arduino.h>
#include <SD.h>
#include <esp_heap_caps.h>
#include <stdarg.h>
#include <time.h>

#include "../app/state.h"
#include "../board/board.h"
#include "sdcard.h"

namespace logger {

static constexpr const char* kDir = "/agentdeck/logs";
static constexpr const char* kPath = "/agentdeck/logs/agentdeck.log";
static constexpr size_t kBufBytes = 16 * 1024;

static char* s_buf = nullptr;    // pending lines (PSRAM)
static char* s_out = nullptr;    // swap buffer used while writing
static size_t s_len = 0;
static uint32_t s_dropped = 0;
static SemaphoreHandle_t s_mutex = nullptr;

void begin() {
  s_buf = (char*)heap_caps_malloc(kBufBytes, MALLOC_CAP_SPIRAM);
  s_out = (char*)heap_caps_malloc(kBufBytes, MALLOC_CAP_SPIRAM);
  s_mutex = xSemaphoreCreateMutex();
}

static void stamp(char* out, size_t cap) {
  if (app::epochNow()) {
    time_t t = time(nullptr);
    struct tm lt;
    localtime_r(&t, &lt);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &lt);
  } else {
    uint32_t ms = millis();
    snprintf(out, cap, "+%lu.%03lus", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000));
  }
}

void printf(const char* fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n < 0) return;
  size_t len = strlen(line);
  while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
  Serial.println(line);
  if (!s_buf || !s_mutex) return;

  char ts[24];
  stamp(ts, sizeof(ts));
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  size_t need = strlen(ts) + 1 + len + 1;
  if (s_len + need <= kBufBytes) {
    s_len += snprintf(s_buf + s_len, kBufBytes - s_len, "%s %s\n", ts, line);
  } else {
    s_dropped++;
  }
  xSemaphoreGive(s_mutex);
}

static void rolledName(const char* path, int i, char* out, size_t cap) {
  const char* dot = strrchr(path, '.');
  const char* slash = strrchr(path, '/');
  if (!dot || (slash && dot < slash)) {
    snprintf(out, cap, "%s.%d", path, i);
    return;
  }
  snprintf(out, cap, "%.*s.%d%s", (int)(dot - path), path, i, dot);
}

bool appendRolling(const char* path, const char* data, size_t len) {
  if (!len) return true;
  if (sdcard::status() != sdcard::Status::Ok) return false;
  bool ok = false;
  xSemaphoreTake(board::spiMutex(), portMAX_DELAY);
  if (!SD.exists(kDir)) SD.mkdir(kDir);
  size_t size = 0;
  if (File f = SD.open(path, FILE_READ)) {
    size = f.size();
    f.close();
  }
  if (size && size + len > kMaxFileBytes) {
    char from[64], to[64];
    rolledName(path, kKeepFiles - 1, to, sizeof(to));
    SD.remove(to);
    for (int i = kKeepFiles - 2; i >= 1; i--) {
      rolledName(path, i, from, sizeof(from));
      rolledName(path, i + 1, to, sizeof(to));
      if (SD.exists(from)) SD.rename(from, to);
    }
    rolledName(path, 1, to, sizeof(to));
    SD.rename(path, to);
  }
  if (File f = SD.open(path, FILE_APPEND)) {
    ok = f.write((const uint8_t*)data, len) == len;
    f.close();
  }
  xSemaphoreGive(board::spiMutex());
  if (!ok) sdcard::noteIoError();  // P-1: stop retrying a dead card on every flush
  return ok;
}

void flush() {
  if (!s_buf || !s_mutex) return;
  // Flushes come from the storage task and occasionally others (OTA, settings,
  // console): one at a time, since they share the swap buffer.
  static SemaphoreHandle_t flushing = xSemaphoreCreateMutex();
  xSemaphoreTake(flushing, portMAX_DELAY);
  struct Release {
    SemaphoreHandle_t m;
    ~Release() { xSemaphoreGive(m); }
  } release{flushing};
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  size_t len = s_len;
  uint32_t dropped = s_dropped;
  char* tmp = s_out;
  s_out = s_buf;
  s_buf = tmp;
  s_len = 0;
  s_dropped = 0;
  xSemaphoreGive(s_mutex);
  if (dropped) {
    char note[64];
    int n = snprintf(note, sizeof(note), "(%lu log lines dropped)\n", (unsigned long)dropped);
    appendRolling(kPath, note, n);
  }
  appendRolling(kPath, s_out, len);
}

bool tailToSerial(size_t bytes) {
  flush();
  if (sdcard::status() != sdcard::Status::Ok) return false;
  // Someone asked over USB, so they're reading: wait for the host, but never
  // while holding the SPI bus (the display shares it).
  Serial.setTxTimeoutMs(250);
  bool ok = false;
  size_t pos = 0, end = 0;
  xSemaphoreTake(board::spiMutex(), portMAX_DELAY);
  if (File f = SD.open(kPath, FILE_READ)) {
    end = f.size();
    pos = end > bytes ? end - bytes : 0;
    f.close();
    ok = true;
  }
  xSemaphoreGive(board::spiMutex());
  uint8_t buf[256];
  while (ok && pos < end) {
    int n = 0;
    xSemaphoreTake(board::spiMutex(), portMAX_DELAY);
    if (File f = SD.open(kPath, FILE_READ)) {
      f.seek(pos);
      n = f.read(buf, sizeof(buf));
      f.close();
    }
    xSemaphoreGive(board::spiMutex());
    if (n <= 0) break;
    Serial.write(buf, n);
    pos += n;
  }
  Serial.println();
  Serial.setTxTimeoutMs(10);
  return ok;
}

}  // namespace logger
