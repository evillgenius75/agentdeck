#include "chatindex.h"

#include <ArduinoJson.h>
#include <string.h>

#include "session_store.h"  // copyStr (UTF-8 safe truncation)

namespace core {

bool validChatId(const char* id) {
  if (!id || strlen(id) != 36) return false;
  for (int i = 0; i < 36; i++) {
    char c = id[i];
    bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

const ChatEntry* ChatIndex::find(const char* id) const {
  for (size_t i = 0; i < n_; i++)
    if (!strcmp(e_[i].id, id)) return &e_[i];
  return nullptr;
}

bool ChatIndex::touch(const char* id, uint32_t t, const char* firstQuestion, char* evicted, size_t evictedLen) {
  if (!validChatId(id)) return false;
  ChatEntry ent{};
  bool found = false;
  for (size_t i = 0; i < n_; i++) {
    if (!strcmp(e_[i].id, id)) {
      ent = e_[i];
      memmove(&e_[i], &e_[i + 1], (n_ - i - 1) * sizeof(ChatEntry));
      n_--;
      found = true;
      break;
    }
  }
  if (!found) {
    copyStr(ent.id, sizeof(ent.id), id);
    copyStr(ent.q, sizeof(ent.q), firstQuestion ? firstQuestion : "");
  }
  ent.t = t;
  bool dropped = false;
  if (n_ == kChatKeep) {  // full: drop the oldest
    if (evicted && evictedLen) copyStr(evicted, evictedLen, e_[0].id);
    memmove(&e_[0], &e_[1], (n_ - 1) * sizeof(ChatEntry));
    n_--;
    dropped = true;
  }
  e_[n_++] = ent;
  return dropped;
}

bool ChatIndex::parseLine(const char* line) {
  JsonDocument d;
  if (deserializeJson(d, line) != DeserializationError::Ok) return false;
  const char* id = d["id"] | "";
  if (!validChatId(id) || find(id)) return false;
  if (n_ == kChatKeep) {  // more lines than we keep: the file is oldest-first
    memmove(&e_[0], &e_[1], (n_ - 1) * sizeof(ChatEntry));
    n_--;
  }
  ChatEntry& e = e_[n_++];
  copyStr(e.id, sizeof(e.id), id);
  e.t = d["t"] | 0u;
  copyStr(e.q, sizeof(e.q), d["q"] | "");
  return true;
}

size_t ChatIndex::formatLine(const ChatEntry& e, char* out, size_t cap) {
  JsonDocument d;
  d["id"] = e.id;
  d["t"] = e.t;
  d["q"] = e.q;
  size_t n = serializeJson(d, out, cap);
  return n < cap ? n : 0;
}

static const char kKinds[] = {'u', 'a', 't', 'e'};

size_t formatChatLine(uint32_t t, ChatKind k, const char* text, char* out, size_t cap) {
  JsonDocument d;
  d["t"] = t;
  char kk[2] = {kKinds[(int)k], 0};
  d["k"] = kk;
  d["s"] = text ? text : "";
  size_t n = serializeJson(d, out, cap);
  return n < cap ? n : 0;
}

bool parseChatLine(const char* line, ChatKind& k, const char*& text, char* buf, size_t bufLen) {
  JsonDocument d;
  if (deserializeJson(d, line) != DeserializationError::Ok) return false;
  const char* kind = d["k"] | "";
  int idx = -1;
  for (int i = 0; i < 4; i++)
    if (kind[0] == kKinds[i] && !kind[1]) idx = i;
  if (idx < 0) return false;
  copyStr(buf, bufLen, d["s"] | "");
  k = (ChatKind)idx;
  text = buf;
  return true;
}

}  // namespace core
