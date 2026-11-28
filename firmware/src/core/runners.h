// v1.3 multiple runners: parse GET /v1/runners on the relay into a fixed
// list the chat UI shows as "pick a machine". Pure C++ (native tests).
//   {"runners":[{"name":"ejv-p1g4","projects":["sandbox"],"online":true}, ...]}
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

constexpr size_t kMaxRunners = 8;
constexpr size_t kMaxRunnerProjects = 16;

struct Runner {
  char name[33];
  char projects[kMaxRunnerProjects][33];
  uint8_t projectCount;
  // Built by the firmware from an older relay's GET /v1/projects: tasks go
  // to the server itself, so startTask leaves "runner" out of the body.
  bool legacy;
};

// Fills up to `cap` runners and returns how many. Skips entries that are
// offline ("online": false), have no name, or aren't objects; skips empty or
// non-string project names. Names are truncated UTF-8 safe. Malformed JSON
// or a missing "runners" array returns 0.
size_t parseRunners(const char* json, size_t len, Runner* out, size_t cap);

}  // namespace core
