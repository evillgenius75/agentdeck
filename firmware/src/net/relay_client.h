// Chat relay client (M5b): sends a prompt to the user's relay over HTTPS
// and streams the reply back as events. Runs on its own task (core 0) so the
// UI never blocks; the UI drains events with poll().
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace relay {

enum class EventKind : uint8_t { Start, Text, Tool, Done, Error, Transcript };

struct Event {
  EventKind kind;
  char* text;  // heap string (may be null); release with freeEvent()
};

void begin();

// True if a relay URL is configured.
bool configured();
// True while a request is in flight.
bool busy();

// Queue a message. Returns false if busy or not configured.
bool send(const char* message);
// M5d/M5e: upload a recording (IMA ADPCM blocks, 16 kHz mono, see
// core/adpcm.h) for transcription. The buffer must stay valid until a
// Transcript or Error event arrives. Returns false if busy or not configured.
bool transcribe(const uint8_t* adpcm, size_t bytes);
// Abort the reply in progress (the relay kills its claude process).
void cancel();
// Forget the conversation id: the next message starts a new conversation.
void newConversation();
bool hasConversation();
// M5e chat history: read or restore the conversation the next message continues.
void conversation(char* out, size_t cap);
void setConversation(const char* id);

// Next event from the client task, or false if none. Call freeEvent() after.
bool poll(Event* out);
void freeEvent(Event& e);

}  // namespace relay
