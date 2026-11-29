// Chat history on the SD card (M5e, PRD FR-10.7). UI task only; takes
// board::spiMutex() around SD access. Keeps the last core::kChatKeep
// conversations. Without an SD card everything is a no-op.
#pragma once
#include "../core/chatindex.h"

namespace chatlog {

void begin();  // after sdcard::mount(); loads the index
bool available();
const core::ChatIndex& index();

// A conversation started or was resumed: record it as most recent (rewrites
// the small index file and deletes the conversation that falls off the end).
void touch(const char* id, const char* firstQuestion);

// Add one transcript line. Buffered; written by flush().
void append(const char* id, core::ChatKind k, const char* text);
void flush();

// Read the end of a conversation (newest ~16 KB) and call cb per line,
// oldest first, after the card is released.
bool load(const char* id, void (*cb)(core::ChatKind k, const char* text));

// v1.4.2: a finished task's full reply, kept on the card so it can be reread
// without the network (/agentdeck/replies/<task id>.txt: title line, then text).
bool saveReply(const char* id, const char* title, const char* text, size_t len);
// Loads into title/text (NUL-terminated, text truncated to textCap-1). Returns
// the text length, or -1 if there's no saved reply.
long loadReply(const char* id, char* title, size_t titleCap, char* text, size_t textCap);

}  // namespace chatlog
