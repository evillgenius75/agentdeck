// Chat history (M5e): index of saved conversations and the line formats used
// on the SD card. Pure C++ (native tests); storage/chatlog does the file I/O.
//   /agentdeck/chats/index.jsonl     {"id":"<uuid>","t":<epoch>,"q":"first question"}
//   /agentdeck/chats/<uuid>.jsonl    {"t":<epoch>,"k":"u|a|t|e","s":"text"}
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

constexpr size_t kChatKeep = 50;       // conversations kept (oldest deleted)
constexpr size_t kChatIdLen = 40;      // uuid + NUL
constexpr size_t kChatTitleLen = 64;   // first question, truncated (UTF-8 safe)

struct ChatEntry {
  char id[kChatIdLen];
  uint32_t t;  // epoch of last use (0 = unknown)
  char q[kChatTitleLen];
};

// Kept oldest-first (by last use). Holds at most kChatKeep entries.
class ChatIndex {
 public:
  void clear() { n_ = 0; }
  size_t size() const { return n_; }
  const ChatEntry& at(size_t i) const { return e_[i]; }       // 0 = oldest
  const ChatEntry* newest() const { return n_ ? &e_[n_ - 1] : nullptr; }
  const ChatEntry* find(const char* id) const;

  // Add `id` (or move it to newest, keeping its first question). If that
  // pushes the count over kChatKeep, the oldest id is copied to `evicted`
  // (caller deletes its file) and true is returned.
  bool touch(const char* id, uint32_t t, const char* firstQuestion, char* evicted, size_t evictedLen);

  // Parse/format one index line. parse() ignores bad lines (returns false).
  bool parseLine(const char* line);  // appends (oldest-first file order)
  static size_t formatLine(const ChatEntry& e, char* out, size_t cap);

 private:
  ChatEntry e_[kChatKeep];
  size_t n_ = 0;
};

// Valid conversation id for a file name: 8-4-4-4-12 lowercase hex.
bool validChatId(const char* id);

// One transcript line.
enum class ChatKind : uint8_t { User, Assistant, Tool, Error };
size_t formatChatLine(uint32_t t, ChatKind k, const char* text, char* out, size_t cap);
bool parseChatLine(const char* line, ChatKind& k, const char*& text, char* buf, size_t bufLen);

}  // namespace core
