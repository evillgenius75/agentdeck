#include "taskreply.h"

#include <ArduinoJson.h>
#include <string.h>

#include "session_store.h"  // copyStr (UTF-8 safe truncation)

namespace core {

static bool isCont(char c) { return ((uint8_t)c & 0xC0) == 0x80; }

bool parseReplyPiece(const char* json, size_t len, ReplyPiece& meta, char* text, size_t textCap, size_t& textLen) {
  textLen = 0;
  if (text && textCap) text[0] = 0;
  if (!json || !text || !textCap) return false;
  JsonDocument d;
  if (deserializeJson(d, json, len) != DeserializationError::Ok || !d.is<JsonObjectConst>()) return false;
  for (const char* k : {"total", "offset", "next"})
    if (!d[k].is<uint32_t>()) return false;
  memset(&meta, 0, sizeof(meta));
  meta.total = d["total"];
  meta.offset = d["offset"];
  meta.next = d["next"];
  if (meta.next < meta.offset || meta.next > meta.total) return false;
  copyStr(meta.id, sizeof(meta.id), d["id"] | "");
  copyStr(meta.project, sizeof(meta.project), d["project"] | "");
  copyStr(meta.runner, sizeof(meta.runner), d["runner"] | "");
  copyStr(meta.model, sizeof(meta.model), d["model"] | "");
  copyStr(meta.prompt, sizeof(meta.prompt), d["prompt"] | "");
  const char* t = d["text"] | "";
  size_t n = strlen(t);
  if (n >= textCap) {
    n = textCap - 1;
    while (n && isCont(t[n])) n--;  // don't cut a character
  }
  memcpy(text, t, n);
  text[n] = 0;
  textLen = n;
  return true;
}

size_t replyPageEnd(const char* buf, size_t len, size_t start, size_t pageBytes) {
  if (!buf || start >= len) return len;
  if (pageBytes < 8) pageBytes = 8;
  if (len - start <= pageBytes) return len;
  size_t end = start + pageBytes;
  for (size_t i = end; i > start + pageBytes * 3 / 4; i--)
    if (buf[i - 1] == '\n') return i;
  while (end > start + 1 && isCont(buf[end])) end--;
  return end;
}

size_t replyPageCount(const char* buf, size_t len, size_t pageBytes) {
  size_t n = 0, at = 0;
  do {
    at = replyPageEnd(buf, len, at, pageBytes);
    n++;
  } while (at < len);
  return n;
}

}  // namespace core
