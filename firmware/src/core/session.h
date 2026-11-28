// Session model and state machine (PRD FR-3). Pure C++: no Arduino calls.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

constexpr size_t kMaxSessions = 8;
constexpr size_t kIdLen = 64;
constexpr size_t kProjectLen = 48;
constexpr size_t kHostLen = 32;
constexpr size_t kToolLen = 32;
constexpr size_t kMessageLen = 201;  // 200 chars + NUL
constexpr size_t kToolHistory = 5;

constexpr uint32_t kStaleMs = 30u * 60u * 1000u;         // FR-3.2
constexpr uint32_t kDropMs = 24u * 60u * 60u * 1000u;    // FR-3.2
constexpr uint32_t kRemoveFadeMs = 10u * 1000u;          // SessionEnd fade

enum class State : uint8_t { Idle, Working, Waiting, Approval, Done, Error };

enum class EventType : uint8_t {
  SessionStart,
  UserPromptSubmit,
  PreToolUse,
  PostToolUse,
  Notification,
  Stop,
  SessionEnd,
  ApprovalCreated,
  ApprovalResolved,
  Unknown,
};

const char* stateName(State s);
bool parseState(const char* s, State* out);
const char* eventName(EventType e);
EventType parseEventType(const char* s);

// Lower is more urgent (FR-4.2 sort order).
int urgency(State s);

struct ToolUse {
  char tool[kToolLen];
  uint32_t atMs;
};

struct Session {
  bool used;
  char id[kIdLen];
  char project[kProjectLen];
  char host[kHostLen];
  State state;
  char lastTool[kToolLen];
  char lastMessage[kMessageLen];
  uint32_t startedMs;    // first seen
  uint32_t stateSinceMs; // last state change (elapsed timer)
  uint32_t runStartMs;   // reset on UserPromptSubmit; run time = done - runStart
  uint32_t lastEventMs;
  uint32_t removeAtMs;   // nonzero: SessionEnd received, remove at this time
  ToolUse tools[kToolHistory];  // ring, newest at toolsHead-1
  uint8_t toolsHead;
  uint8_t toolsCount;
  bool hub;              // v1.1: came through the relay hub (cleared on a hub reset)

  bool stale(uint32_t nowMs) const { return nowMs - lastEventMs >= kStaleMs; }
};

// One hook event, already parsed and validated.
struct Event {
  const char* sessionId;  // required
  const char* project;    // optional
  const char* host;       // optional
  EventType type;
  const char* tool;       // optional
  const char* message;    // optional
  bool error;             // FR-3: any event with "error" -> error state
  // Legacy /status: explicit state instead of an event type.
  bool hasExplicitState;
  State explicitState;
  bool fromHub;           // v1.1: delivered by the relay hub stream
};

enum class ApplyResult : uint8_t { Ok, Removed, Full, Invalid };

}  // namespace core
