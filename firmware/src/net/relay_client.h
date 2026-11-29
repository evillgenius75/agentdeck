// Chat relay client (M5b): sends a prompt to the user's relay over HTTPS
// and streams the reply back as events. Runs on its own task (core 0) so the
// UI never blocks; the UI drains events with poll().
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace relay {

enum class EventKind : uint8_t {
  Start, Text, Tool, Done, Error, Transcript,
  Projects,     // v1.1: text = project names, one per line ("" = none)
  TaskStarted,  // v1.1: text = "<task id>\t<project>\t<runner>" (v1.3; runner may be "")
  TaskStopped,  // v1.1: text = project
  Runners,      // v1.3: text = GET /v1/runners JSON (see core/runners.h)
  Models,       // v1.4: text = allowed model names, one per line ("" = none / older relay)
  TaskReply,    // v1.4.2: text = one piece of a task's reply as JSON (core/taskreply.h); "" = not stored
};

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
// v1.1 tasks (M9): list the server's allowed projects, start Claude Code on
// a task there (its approvals come to the device like any session), or stop
// one. Results arrive as Projects / TaskStarted / TaskStopped or Error events.
bool listProjects();
// v1.3: list the online runners (machines) and their projects as a Runners
// event. An older relay without /v1/runners (404) falls back to /v1/projects,
// presented as one legacy runner named "server".
bool listRunners();
// runner: the machine to run on; null/"" runs on the server (v1.1 behaviour).
bool startTask(const char* runner, const char* project, const char* prompt, const char* model = nullptr);
// v1.4: the models the relay lets the device pick (a Models event).
bool listModels();
bool stopTask(const char* taskId);
// v1.4.2: one piece of a finished task's full reply, from byte `offset`
// (a TaskReply event, or Error).
bool taskReply(const char* taskId, uint32_t offset);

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
