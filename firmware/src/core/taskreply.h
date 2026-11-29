// v1.4.2: a finished task's full reply, read on the device page by page.
// The relay serves it in pieces (GET /v1/tasks/{id}/reply?offset=N):
//   {"id","project","prompt"?,"model","state","runner"?,"total","offset","next","text"}
// offset/next/total count UTF-8 bytes; "prompt" is only on the first piece.
// Pure C++ (native tests).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

constexpr size_t kReplyMaxBytes = 64 * 1024;  // the relay's cap (MAX_REPLY_BYTES)
constexpr size_t kReplyPageBytes = 3072;      // one screen page on the device

struct ReplyPiece {
  char id[37];
  char project[48];
  char runner[33];
  char model[41];
  char prompt[200];  // "" on pieces after the first
  uint32_t total, offset, next;
};

// Parses one piece. Copies its text (NUL-terminated, truncated UTF-8 safe to
// fit) into `text`, and its length into `textLen`. False for malformed JSON,
// a missing/negative number, or next < offset or next > total.
bool parseReplyPiece(const char* json, size_t len, ReplyPiece& meta, char* text, size_t textCap, size_t& textLen);

// End (exclusive) of the display page that starts at `start` in buf[0..len):
// at most `pageBytes` long, preferring to break just after a newline in the
// page's last quarter, never splitting a UTF-8 character. Returns len at the end.
size_t replyPageEnd(const char* buf, size_t len, size_t start, size_t pageBytes);

// Number of display pages for buf[0..len) (at least 1).
size_t replyPageCount(const char* buf, size_t len, size_t pageBytes);

}  // namespace core
