// Native unit tests for src/core (pio test -e native).
#include <string.h>
#include <unity.h>

#include "core/api.h"
#include "core/approvals.h"
#include "core/chunked.h"
#include "core/vad.h"
#include "core/adpcm.h"
#include "core/chatindex.h"
#include "core/ota.h"
#include "core/hub.h"
#include "core/portal.h"
#include "core/usage.h"
#include <math.h>
#include <vector>
#include "core/config.h"
#include <string>
#include "core/format.h"
#include "core/alerts.h"
#include "core/wav.h"
#include "core/session_store.h"
#include "core/runners.h"
#include "core/taskreply.h"
#include "core/keyguard.h"
#include "core/lanauth.h"

using namespace core;

void setUp() {}
void tearDown() {}

static Event ev(const char* id, EventType t, const char* tool = nullptr, const char* msg = nullptr) {
  Event e{};
  e.sessionId = id;
  e.project = "proj";
  e.type = t;
  e.tool = tool;
  e.message = msg;
  return e;
}

// ---------- FR-3 state transitions ----------

static void test_session_start_creates_idle() {
  SessionStore s;
  TEST_ASSERT_EQUAL(ApplyResult::Ok, s.apply(ev("a", EventType::SessionStart), 1000));
  const Session* x = s.find("a");
  TEST_ASSERT_NOT_NULL(x);
  TEST_ASSERT_EQUAL(State::Idle, x->state);
  TEST_ASSERT_EQUAL_STRING("proj", x->project);
}

static void test_prompt_submit_working_resets_timer() {
  SessionStore s;
  s.apply(ev("a", EventType::SessionStart), 1000);
  s.apply(ev("a", EventType::UserPromptSubmit), 2000);
  TEST_ASSERT_EQUAL(State::Working, s.find("a")->state);
  s.apply(ev("a", EventType::Stop), 3000);
  s.apply(ev("a", EventType::UserPromptSubmit), 5000);
  TEST_ASSERT_EQUAL_UINT32(5000, s.find("a")->stateSinceMs);
  TEST_ASSERT_EQUAL_UINT32(5000, s.find("a")->runStartMs);
}

static void test_tool_use_sets_last_tool_and_history() {
  SessionStore s;
  s.apply(ev("a", EventType::PreToolUse, "Bash"), 1000);
  s.apply(ev("a", EventType::PostToolUse, "Edit"), 2000);
  const Session* x = s.find("a");
  TEST_ASSERT_EQUAL(State::Working, x->state);
  TEST_ASSERT_EQUAL_STRING("Edit", x->lastTool);
  TEST_ASSERT_EQUAL(2, x->toolsCount);
  for (int i = 0; i < 6; i++) s.apply(ev("a", EventType::PreToolUse, "Read"), 3000 + i);
  TEST_ASSERT_EQUAL(kToolHistory, s.find("a")->toolsCount);
}

static void test_notification_waiting_sets_message() {
  SessionStore s;
  s.apply(ev("a", EventType::Notification, nullptr, "Claude needs your input"), 1000);
  TEST_ASSERT_EQUAL(State::Waiting, s.find("a")->state);
  TEST_ASSERT_EQUAL_STRING("Claude needs your input", s.find("a")->lastMessage);
}

static void test_approval_created_and_resolved() {
  SessionStore s;
  s.apply(ev("a", EventType::UserPromptSubmit), 1000);
  s.apply(ev("a", EventType::ApprovalCreated, "Bash"), 2000);
  TEST_ASSERT_EQUAL(State::Approval, s.find("a")->state);
  // Tool and notification events don't hide a pending approval.
  s.apply(ev("a", EventType::Notification, nullptr, "x"), 2500);
  s.apply(ev("a", EventType::PreToolUse, "Read"), 2600);
  TEST_ASSERT_EQUAL(State::Approval, s.find("a")->state);
  s.apply(ev("a", EventType::ApprovalResolved), 3000);
  TEST_ASSERT_EQUAL(State::Working, s.find("a")->state);
}

static void test_stop_done() {
  SessionStore s;
  s.apply(ev("a", EventType::UserPromptSubmit), 1000);
  s.apply(ev("a", EventType::Stop), 61000);
  const Session* x = s.find("a");
  TEST_ASSERT_EQUAL(State::Done, x->state);
  TEST_ASSERT_EQUAL_UINT32(60000, x->stateSinceMs - x->runStartMs);
}

static void test_session_end_removes_after_fade() {
  SessionStore s;
  s.apply(ev("a", EventType::SessionStart), 1000);
  s.apply(ev("a", EventType::SessionEnd), 2000);
  TEST_ASSERT_NOT_NULL(s.find("a"));
  s.tick(2000 + kRemoveFadeMs - 1);
  TEST_ASSERT_NOT_NULL(s.find("a"));
  s.tick(2000 + kRemoveFadeMs);
  TEST_ASSERT_NULL(s.find("a"));
}

static void test_session_end_for_unknown_is_noop() {
  SessionStore s;
  TEST_ASSERT_EQUAL(ApplyResult::Removed, s.apply(ev("zz", EventType::SessionEnd), 1000));
  TEST_ASSERT_EQUAL(0, s.count());
}

static void test_error_flag_sets_error() {
  SessionStore s;
  Event e = ev("a", EventType::PostToolUse, "Bash");
  e.error = true;
  s.apply(e, 1000);
  TEST_ASSERT_EQUAL(State::Error, s.find("a")->state);
}

static void test_legacy_explicit_state() {
  SessionStore s;
  Event e{};
  e.sessionId = "legacy:pi";
  e.project = "pi";
  e.hasExplicitState = true;
  e.explicitState = State::Waiting;
  e.message = "hi";
  TEST_ASSERT_EQUAL(ApplyResult::Ok, s.apply(e, 1000));
  TEST_ASSERT_EQUAL(State::Waiting, s.find("legacy:pi")->state);
}

static void test_invalid_event_rejected() {
  SessionStore s;
  TEST_ASSERT_EQUAL(ApplyResult::Invalid, s.apply(ev("", EventType::Stop), 1));
  TEST_ASSERT_EQUAL(ApplyResult::Invalid, s.apply(ev("a", EventType::Unknown), 1));
}

// ---------- FR-3.1 eviction, FR-3.2 stale/drop ----------

static void test_ninth_session_evicts_oldest_done() {
  SessionStore s;
  char id[8];
  for (int i = 0; i < 8; i++) {
    snprintf(id, sizeof(id), "s%d", i);
    s.apply(ev(id, EventType::UserPromptSubmit), 1000 + i);
  }
  s.apply(ev("s5", EventType::Stop), 2000);
  s.apply(ev("s2", EventType::Stop), 3000);
  TEST_ASSERT_EQUAL(ApplyResult::Ok, s.apply(ev("new", EventType::SessionStart), 4000));
  TEST_ASSERT_EQUAL(8, s.count());
  TEST_ASSERT_NULL(s.find("s5"));     // oldest done
  TEST_ASSERT_NOT_NULL(s.find("s2"));
  TEST_ASSERT_NOT_NULL(s.find("new"));
}

static void test_full_with_no_done_refuses() {
  SessionStore s;
  char id[8];
  for (int i = 0; i < 8; i++) {
    snprintf(id, sizeof(id), "s%d", i);
    s.apply(ev(id, EventType::UserPromptSubmit), 1000 + i);
  }
  TEST_ASSERT_EQUAL(ApplyResult::Full, s.apply(ev("new", EventType::SessionStart), 4000));
}

static void test_stale_and_drop() {
  SessionStore s;
  s.apply(ev("a", EventType::UserPromptSubmit), 1000);
  TEST_ASSERT_FALSE(s.find("a")->stale(1000 + kStaleMs - 1));
  TEST_ASSERT_TRUE(s.find("a")->stale(1000 + kStaleMs));
  s.tick(1000 + kDropMs - 1);
  TEST_ASSERT_NOT_NULL(s.find("a"));
  s.tick(1000 + kDropMs);
  TEST_ASSERT_NULL(s.find("a"));
}

static void test_sorted_by_urgency() {
  SessionStore s;
  s.apply(ev("idle", EventType::SessionStart), 1);
  s.apply(ev("work", EventType::UserPromptSubmit), 2);
  s.apply(ev("wait", EventType::Notification), 3);
  s.apply(ev("appr", EventType::ApprovalCreated, "Bash"), 4);
  s.apply(ev("done", EventType::Stop), 5);
  Event e = ev("err", EventType::PostToolUse);
  e.error = true;
  s.apply(e, 6);
  const Session* out[kMaxSessions];
  size_t n = s.sorted(out, kMaxSessions);
  TEST_ASSERT_EQUAL(6, n);
  const char* expect[] = {"appr", "wait", "err", "work", "done", "idle"};
  for (size_t i = 0; i < n; i++) TEST_ASSERT_EQUAL_STRING(expect[i], out[i]->id);
  TEST_ASSERT_EQUAL(3, s.attentionCount());
}

static void test_copy_str_utf8_safe() {
  char buf[5];
  copyStr(buf, sizeof(buf), "ab\xC3\xA9xyz");  // "abé..."
  TEST_ASSERT_EQUAL_STRING("ab\xC3\xA9", buf);
  copyStr(buf, 4, "ab\xC3\xA9");  // would split é
  TEST_ASSERT_EQUAL_STRING("ab", buf);
}

static void test_message_truncated_to_200() {
  SessionStore s;
  char big[400];
  memset(big, 'x', sizeof(big) - 1);
  big[sizeof(big) - 1] = 0;
  s.apply(ev("a", EventType::Notification, nullptr, big), 1);
  TEST_ASSERT_EQUAL(200, strlen(s.find("a")->lastMessage));
}

// ---------- API parsing ----------

static void test_parse_event_ok() {
  EventRequest r;
  const char* b = R"({"session_id":"abc","project":"web","event":"PreToolUse","tool":"Bash","host":"mac"})";
  TEST_ASSERT_EQUAL(ParseStatus::Ok, parseEvent(b, strlen(b), r));
  TEST_ASSERT_EQUAL_STRING("abc", r.ev.sessionId);
  TEST_ASSERT_EQUAL(EventType::PreToolUse, r.ev.type);
  TEST_ASSERT_EQUAL_STRING("Bash", r.ev.tool);
  TEST_ASSERT_EQUAL_STRING("mac", r.ev.host);
}

static void test_parse_event_errors() {
  EventRequest r;
  const char* bad = "{not json";
  TEST_ASSERT_EQUAL(ParseStatus::BadJson, parseEvent(bad, strlen(bad), r));
  const char* arr = "[1,2]";
  TEST_ASSERT_EQUAL(ParseStatus::BadJson, parseEvent(arr, strlen(arr), r));
  const char* missing = R"({"event":"Stop"})";
  TEST_ASSERT_EQUAL(ParseStatus::MissingField, parseEvent(missing, strlen(missing), r));
  const char* unknown = R"({"session_id":"a","event":"Bogus"})";
  TEST_ASSERT_EQUAL(ParseStatus::BadValue, parseEvent(unknown, strlen(unknown), r));
  const char* internal = R"({"session_id":"a","event":"ApprovalCreated"})";
  TEST_ASSERT_EQUAL(ParseStatus::BadValue, parseEvent(internal, strlen(internal), r));
}

static void test_parse_event_error_string() {
  EventRequest r;
  const char* b = R"({"session_id":"a","event":"PostToolUse","error":"exit 1"})";
  TEST_ASSERT_EQUAL(ParseStatus::Ok, parseEvent(b, strlen(b), r));
  TEST_ASSERT_TRUE(r.ev.error);
  TEST_ASSERT_EQUAL_STRING("exit 1", r.ev.message);
}

static void test_parse_legacy() {
  EventRequest r;
  const char* b = R"({"state":"working","text":"Building","source":"backup"})";
  TEST_ASSERT_EQUAL(ParseStatus::Ok, parseLegacyStatus(b, strlen(b), r));
  TEST_ASSERT_EQUAL_STRING("legacy:backup", r.ev.sessionId);
  TEST_ASSERT_EQUAL_STRING("backup", r.ev.project);
  TEST_ASSERT_TRUE(r.ev.hasExplicitState);
  TEST_ASSERT_EQUAL(State::Working, r.ev.explicitState);
  const char* nosrc = R"({"state":"idle"})";
  TEST_ASSERT_EQUAL(ParseStatus::Ok, parseLegacyStatus(nosrc, strlen(nosrc), r));
  TEST_ASSERT_EQUAL_STRING("legacy:default", r.ev.sessionId);
  const char* bad = R"({"state":"approval"})";
  TEST_ASSERT_EQUAL(ParseStatus::BadValue, parseLegacyStatus(bad, strlen(bad), r));
  const char* none = R"({"text":"x"})";
  TEST_ASSERT_EQUAL(ParseStatus::MissingField, parseLegacyStatus(none, strlen(none), r));
}

// ---------- token & rate limit ----------

static void test_bearer() {
  const char* tok = "abcdefghijklmnopqrstuvwx";
  TEST_ASSERT_TRUE(bearerMatches("Bearer abcdefghijklmnopqrstuvwx", tok));
  TEST_ASSERT_FALSE(bearerMatches("Bearer abcdefghijklmnopqrstuvwX", tok));
  TEST_ASSERT_FALSE(bearerMatches("Bearer abcdefghijklmnopqrstuvw", tok));
  TEST_ASSERT_FALSE(bearerMatches("Bearer abcdefghijklmnopqrstuvwxy", tok));
  TEST_ASSERT_FALSE(bearerMatches("abcdefghijklmnopqrstuvwx", tok));
  TEST_ASSERT_FALSE(bearerMatches(nullptr, tok));
  TEST_ASSERT_FALSE(bearerMatches("Bearer ", ""));
}

static void test_rate_limiter() {
  AuthRateLimiter rl;
  uint32_t ip = 0x0A000001;
  for (int i = 0; i < 4; i++) rl.recordFailure(ip, 1000 + i);
  TEST_ASSERT_FALSE(rl.blocked(ip, 2000));
  rl.recordFailure(ip, 2000);
  TEST_ASSERT_TRUE(rl.blocked(ip, 2001));
  TEST_ASSERT_FALSE(rl.blocked(0x0A000002, 2001));
  TEST_ASSERT_FALSE(rl.blocked(ip, 1000 + AuthRateLimiter::kWindowMs));
}

// ---------- config ----------

static uint32_t s_seed = 1;
static uint32_t fakeRand() { s_seed = s_seed * 1103515245u + 12345u; return s_seed; }

static void test_config_defaults_and_roundtrip() {
  Config c;
  const char* j = R"({"wifi":[{"ssid":"home","psk":"pw"}],"hostname":"desk","timezone":"CST6CDT,M3.2.0,M11.1.0",
    "volume":"low","quiet_hours":{"start":"22:00","end":"07:30"},"brightness":9,"screen_timeout_s":60,
    "legacy_status":true})";
  TEST_ASSERT_TRUE(parseConfig(j, strlen(j), c));
  TEST_ASSERT_EQUAL(1, c.wifiCount);
  TEST_ASSERT_EQUAL_STRING("home", c.wifi[0].ssid);
  TEST_ASSERT_EQUAL_STRING("desk", c.hostname);
  TEST_ASSERT_EQUAL(Volume::Low, c.volume);
  TEST_ASSERT_EQUAL(22 * 60, c.quietStartMin);
  TEST_ASSERT_EQUAL(7 * 60 + 30, c.quietEndMin);
  TEST_ASSERT_EQUAL(9, c.brightness);
  TEST_ASSERT_TRUE(c.legacyStatusEnabled);
  TEST_ASSERT_EQUAL_STRING("", c.token);

  generateToken(c.token, fakeRand);
  char buf[1024];
  size_t n = serializeConfig(c, buf, sizeof(buf));
  TEST_ASSERT_GREATER_THAN(0, n);
  Config d;
  TEST_ASSERT_TRUE(parseConfig(buf, n, d));
  TEST_ASSERT_EQUAL_STRING(c.token, d.token);
  TEST_ASSERT_EQUAL(c.quietStartMin, d.quietStartMin);
  TEST_ASSERT_EQUAL_STRING("home", d.wifi[0].ssid);
}

static void test_config_invalid_values_fall_back() {
  Config c;
  const char* j = R"({"hostname":"bad host!","brightness":99,"volume":"loud","token":"short"})";
  TEST_ASSERT_TRUE(parseConfig(j, strlen(j), c));
  TEST_ASSERT_EQUAL_STRING("agentdeck", c.hostname);
  TEST_ASSERT_EQUAL(12, c.brightness);
  TEST_ASSERT_EQUAL(Volume::Medium, c.volume);
  TEST_ASSERT_EQUAL_STRING("", c.token);
  TEST_ASSERT_FALSE(parseConfig("{oops", 5, c));
}

static void test_token_generation() {
  char t[kTokenLen];
  generateToken(t, fakeRand);
  TEST_ASSERT_EQUAL(24, strlen(t));
  for (int i = 0; i < 24; i++) {
    char ch = t[i];
    TEST_ASSERT_TRUE((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'));
  }
}

static void test_network_order_and_upsert() {
  Config c;
  setDefaults(c);
  TEST_ASSERT_TRUE(upsertNetwork(c, "a", "1"));
  TEST_ASSERT_TRUE(upsertNetwork(c, "b", "2"));
  TEST_ASSERT_TRUE(upsertNetwork(c, "c", "3"));
  markNetworkSuccess(c, 2);
  markNetworkSuccess(c, 1);
  uint8_t order[kMaxNetworks];
  TEST_ASSERT_EQUAL(3, networkOrder(c, order));
  TEST_ASSERT_EQUAL(1, order[0]);
  TEST_ASSERT_EQUAL(2, order[1]);
  TEST_ASSERT_EQUAL(0, order[2]);
  // Update existing; fill the list (v1.2: 5 slots), then one more replaces
  // the least recently successful ("a").
  TEST_ASSERT_TRUE(upsertNetwork(c, "b", "new"));
  TEST_ASSERT_EQUAL_STRING("new", c.wifi[1].psk);
  TEST_ASSERT_EQUAL(5u, kMaxNetworks);
  TEST_ASSERT_TRUE(upsertNetwork(c, "d", "4"));
  TEST_ASSERT_TRUE(upsertNetwork(c, "e", "5"));
  TEST_ASSERT_EQUAL(5, c.wifiCount);
  markNetworkSuccess(c, 3);
  markNetworkSuccess(c, 4);
  TEST_ASSERT_TRUE(upsertNetwork(c, "f", "6"));
  TEST_ASSERT_EQUAL_STRING("f", c.wifi[0].ssid);
}

static void test_parse_clock() {
  TEST_ASSERT_EQUAL(0, parseClock("00:00"));
  TEST_ASSERT_EQUAL(23 * 60 + 59, parseClock("23:59"));
  TEST_ASSERT_EQUAL(-1, parseClock("24:00"));
  TEST_ASSERT_EQUAL(-1, parseClock("7pm"));
  TEST_ASSERT_EQUAL(-1, parseClock("07:00x"));
}

static void test_format_duration() {
  char b[16];
  formatDuration(0, b, sizeof b); TEST_ASSERT_EQUAL_STRING("0s", b);
  formatDuration(59999, b, sizeof b); TEST_ASSERT_EQUAL_STRING("59s", b);
  formatDuration(65000, b, sizeof b); TEST_ASSERT_EQUAL_STRING("1m 05s", b);
  formatDuration(3600000 + 5 * 60000, b, sizeof b); TEST_ASSERT_EQUAL_STRING("1h 05m", b);
  formatDuration(2u * 86400000u + 3u * 3600000u, b, sizeof b); TEST_ASSERT_EQUAL_STRING("2d 03h", b);
}

static void test_short_id() {
  char b[12];
  shortId("0123456789abcdef", b, sizeof b); TEST_ASSERT_EQUAL_STRING("01234567", b);
  shortId("abc", b, sizeof b); TEST_ASSERT_EQUAL_STRING("abc", b);
  char tiny[4];
  shortId("0123456789", tiny, sizeof tiny); TEST_ASSERT_EQUAL_STRING("012", tiny);
}

static void test_card_detail_and_elapsed() {
  SessionStore s;
  s.apply(ev("a", EventType::UserPromptSubmit), 1000);
  s.apply(ev("a", EventType::PreToolUse, "Bash"), 2000);
  TEST_ASSERT_EQUAL_STRING("Bash", cardDetail(*s.find("a")));
  TEST_ASSERT_EQUAL_UINT32(4000, cardElapsedMs(*s.find("a"), 5000));  // working since 1000
  s.apply(ev("a", EventType::Notification, nullptr, "needs input"), 6000);
  TEST_ASSERT_EQUAL_STRING("needs input", cardDetail(*s.find("a")));
  s.apply(ev("a", EventType::Stop), 9000);
  TEST_ASSERT_EQUAL_UINT32(8000, cardElapsedMs(*s.find("a"), 60000));  // run time, frozen
  TEST_ASSERT_EQUAL_STRING("Bash", cardDetail(*s.find("a")));
}

static void test_card_line_shows_host() {
  Session x{};
  char buf[260];
  strcpy(x.lastTool, "Bash");
  cardLine(x, buf, sizeof(buf));
  TEST_ASSERT_EQUAL_STRING("Bash", buf);                 // no host: detail only
  strcpy(x.host, "ejv-p1g4");
  cardLine(x, buf, sizeof(buf));
  TEST_ASSERT_EQUAL_STRING("ejv-p1g4 | Bash", buf);
  x.lastTool[0] = 0;
  cardLine(x, buf, sizeof(buf));
  TEST_ASSERT_EQUAL_STRING("ejv-p1g4", buf);             // no detail yet: host only
  char small[6];
  strcpy(x.lastTool, "Bash");
  cardLine(x, small, sizeof(small));
  TEST_ASSERT_EQUAL_STRING("ejv-p", small);              // truncates safely
}

static Alert track(AlertTracker& t, SessionStore& s, uint32_t now) {
  const Session* p[kMaxSessions];
  size_t n = s.sorted(p, kMaxSessions);
  return t.update(p, n, now);
}

static Event approvalEv(const char* id) {
  Event e = ev(id, EventType::Unknown);
  e.hasExplicitState = true;
  e.explicitState = State::Approval;
  return e;
}

static void test_alert_on_state_entry() {
  SessionStore s; AlertTracker t;
  s.apply(ev("a", EventType::UserPromptSubmit), 1000);
  TEST_ASSERT_EQUAL(Alert::None, track(t, s, 1000));
  s.apply(ev("a", EventType::Notification, nullptr, "hi"), 2000);
  TEST_ASSERT_EQUAL(Alert::Waiting, track(t, s, 2000));
  TEST_ASSERT_EQUAL(Alert::None, track(t, s, 2500));          // no repeat for waiting
  s.apply(ev("a", EventType::PreToolUse, "Bash"), 3000);
  TEST_ASSERT_EQUAL(Alert::None, track(t, s, 3000));          // working: silent
  s.apply(ev("a", EventType::Stop), 4000);
  TEST_ASSERT_EQUAL(Alert::Done, track(t, s, 4000));
  Event err = ev("b", EventType::PostToolUse, "Bash"); err.error = true;
  s.apply(err, 5000);
  TEST_ASSERT_EQUAL(Alert::Error, track(t, s, 5000));          // new session already in error
}

static void test_alert_priority() {
  SessionStore s; AlertTracker t;
  s.apply(ev("a", EventType::UserPromptSubmit), 1000);
  s.apply(ev("b", EventType::UserPromptSubmit), 1000);
  track(t, s, 1000);
  s.apply(ev("a", EventType::Stop), 2000);
  s.apply(ev("b", EventType::Notification), 2000);
  TEST_ASSERT_EQUAL(Alert::Waiting, track(t, s, 2000));
}

static void test_approval_repeats_every_15s() {
  SessionStore s; AlertTracker t;
  s.apply(ev("a", EventType::UserPromptSubmit), 1000);
  track(t, s, 1000);
  s.apply(approvalEv("a"), 2000);
  TEST_ASSERT_EQUAL(Alert::Approval, track(t, s, 2000));
  TEST_ASSERT_EQUAL(Alert::None, track(t, s, 16999));
  TEST_ASSERT_EQUAL(Alert::Approval, track(t, s, 17000));
  TEST_ASSERT_EQUAL(Alert::None, track(t, s, 20000));
  s.apply(ev("a", EventType::ApprovalResolved), 21000);
  TEST_ASSERT_EQUAL(Alert::None, track(t, s, 40000));          // answered: stops
}

static void test_alert_names() {
  TEST_ASSERT_EQUAL(Alert::Approval, parseAlert("approval"));
  TEST_ASSERT_EQUAL(Alert::None, parseAlert("bogus"));
  TEST_ASSERT_EQUAL_STRING("done", alertName(Alert::Done));
}

static void test_quiet_hours() {
  TEST_ASSERT_FALSE(inQuietHours(-1, 420, 100));
  TEST_ASSERT_FALSE(inQuietHours(600, 600, 600));
  TEST_ASSERT_TRUE(inQuietHours(540, 1020, 600));   // 09:00-17:00
  TEST_ASSERT_FALSE(inQuietHours(540, 1020, 1020));
  TEST_ASSERT_TRUE(inQuietHours(1320, 420, 1400));  // 22:00-07:00 wraps
  TEST_ASSERT_TRUE(inQuietHours(1320, 420, 0));
  TEST_ASSERT_FALSE(inQuietHours(1320, 420, 420));
  TEST_ASSERT_FALSE(inQuietHours(1320, 420, 720));
}

static void test_screen_power() {
  TEST_ASSERT_EQUAL(Screen::Bright, screenFor(29999, 300));
  TEST_ASSERT_EQUAL(Screen::Dim, screenFor(30000, 300));
  TEST_ASSERT_EQUAL(Screen::Off, screenFor(300000, 300));
  TEST_ASSERT_EQUAL(Screen::Dim, screenFor(999999, 0));      // 0 = never off
  TEST_ASSERT_EQUAL(Screen::Bright, screenFor(19999, 20));   // timeout shorter than dim: never dims
  TEST_ASSERT_EQUAL(Screen::Off, screenFor(20000, 20));
  TEST_ASSERT_EQUAL_UINT8(4, dimLevel(12));
  TEST_ASSERT_EQUAL_UINT8(5, dimLevel(16));
  TEST_ASSERT_EQUAL_UINT8(1, dimLevel(1));
}

static void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put16(uint8_t* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

static void test_parse_wav() {
  uint8_t b[64] = {};
  memcpy(b, "RIFF", 4); put32(b + 4, 56); memcpy(b + 8, "WAVE", 4);
  memcpy(b + 12, "LIST", 4); put32(b + 16, 2);                 // extra chunk to skip
  memcpy(b + 22, "fmt ", 4); put32(b + 26, 16);
  put16(b + 30, 1); put16(b + 32, 1); put32(b + 34, 16000); put32(b + 38, 32000); put16(b + 42, 2); put16(b + 44, 16);
  memcpy(b + 46, "data", 4); put32(b + 50, 10);
  WavInfo w;
  TEST_ASSERT_TRUE(parseWav(b, 60, &w));
  TEST_ASSERT_EQUAL_UINT32(16000, w.sampleRate);
  TEST_ASSERT_EQUAL_UINT16(1, w.channels);
  TEST_ASSERT_EQUAL_UINT16(16, w.bitsPerSample);
  TEST_ASSERT_EQUAL(54, w.dataOffset);
  TEST_ASSERT_EQUAL(6, w.dataBytes);                           // truncated to buffer
  put16(b + 30, 3);                                            // float: rejected
  TEST_ASSERT_FALSE(parseWav(b, 60, &w));
  TEST_ASSERT_FALSE(parseWav((const uint8_t*)"RIFX....WAVE", 12, &w));
}

static ApprovalRequest areq(const char* sid, const char* tool = "Bash", uint32_t timeoutS = 60) {
  ApprovalRequest r{};
  r.sessionId = sid; r.tool = tool; r.project = "proj"; r.summary = "ls -la"; r.detail = "detail"; r.timeoutS = timeoutS;
  return r;
}


// ---- v1.1 deny with a reason ----------------------------------------------------
static const char* polled(const Approval& a, uint32_t now) {
  static char buf[256];
  JsonDocument d;
  writeApproval(a, now, d.to<JsonObject>());
  serializeJson(d, buf, sizeof(buf));
  return buf;
}

static void test_deny_reason_held_then_sent() {
  ApprovalQueue q;
  q.create(areq("s1"), "aaaa", 1000);
  q.decide("aaaa", false, 2000);
  const Approval* a = q.find("aaaa");
  TEST_ASSERT_TRUE(a->reasonOpen);
  TEST_ASSERT_EQUAL_UINT32(2000 + kReasonWindowMs, a->reasonUntilMs);
  TEST_ASSERT_FALSE(a->answered(2500));                      // the hook still sees pending
  TEST_ASSERT_NOT_NULL(strstr(polled(*a, 2500), "\"pending\""));
  bool logged = false;
  q.forEachUnlogged([&](Approval&) { logged = true; });
  TEST_ASSERT_FALSE(logged);                                  // logged once the reason is known
  TEST_ASSERT_TRUE(q.setReason("aaaa", "use staging", 5000));
  TEST_ASSERT_TRUE(a->answered(5000));
  TEST_ASSERT_EQUAL_STRING("{\"id\":\"aaaa\",\"decision\":\"deny\",\"remaining_s\":0,\"message\":\"use staging\"}",
                           polled(*a, 5000));
  TEST_ASSERT_FALSE(q.setReason("aaaa", "again", 5100));     // only once
  q.forEachUnlogged([&](Approval&) { logged = true; });
  TEST_ASSERT_TRUE(logged);
}

static void test_deny_reason_skip_and_timeout() {
  ApprovalQueue q;
  q.create(areq("s1"), "aaaa", 1000);
  q.create(areq("s2"), "bbbb", 1000);
  q.decide("aaaa", false, 2000);
  TEST_ASSERT_TRUE(q.setReason("aaaa", nullptr, 3000));      // skipped: plain deny
  TEST_ASSERT_TRUE(q.find("aaaa")->answered(3000));
  TEST_ASSERT_EQUAL_STRING("{\"id\":\"aaaa\",\"decision\":\"deny\",\"remaining_s\":0}", polled(*q.find("aaaa"), 3000));
  q.decide("bbbb", false, 4000);
  TEST_ASSERT_TRUE(q.tick(4000 + kReasonWindowMs, [](Approval&) {}));  // window times out
  TEST_ASSERT_FALSE(q.find("bbbb")->reasonOpen);
  TEST_ASSERT_TRUE(q.find("bbbb")->answered(4000 + kReasonWindowMs));
  TEST_ASSERT_FALSE(q.setReason("bbbb", "late", 4000 + kReasonWindowMs + 1));
}

static void test_deny_reason_window_ends_before_hook_gives_up() {
  ApprovalQueue q;
  q.create(areq("s1", "Bash", 10), "aaaa", 1000);            // expires at 11000
  q.decide("aaaa", false, 10000);
  TEST_ASSERT_EQUAL_UINT32(11000 + kReasonSlackMs, q.find("aaaa")->reasonUntilMs);
}

static void test_deny_reason_extends_while_typing() {
  ApprovalQueue q;
  q.create(areq("s1", "Bash", 60), "aaaa", 0);               // expires at 60000
  q.decide("aaaa", false, 5000);                              // closes at 25000, limit 62000
  TEST_ASSERT_EQUAL_UINT32(25000, q.find("aaaa")->reasonUntilMs);
  TEST_ASSERT_EQUAL_UINT32(35000, q.extendReason("aaaa", 20000));   // typing
  TEST_ASSERT_EQUAL_UINT32(35000, q.extendReason("aaaa", 10000));   // never shortens
  TEST_ASSERT_EQUAL_UINT32(49000, q.extendReason("aaaa", 34000));
  TEST_ASSERT_EQUAL_UINT32(62000, q.extendReason("aaaa", 48000));   // capped at the limit
  TEST_ASSERT_EQUAL_UINT32(0, q.extendReason("aaaa", 62000));       // closed
  TEST_ASSERT_EQUAL_UINT32(0, q.extendReason("nope", 1000));
}

static void test_hub_deny_reason_closes_before_hub_expiry() {
  ApprovalQueue q;
  Approval* a = q.create(areq("s1", "Bash", 60), "aaaa", 0);
  a->hub = true;
  q.decide("aaaa", false, 40000);                             // 20 s left, minus the 8 s margin
  TEST_ASSERT_EQUAL_UINT32(40000 + 12000, q.find("aaaa")->reasonUntilMs);
  TEST_ASSERT_EQUAL_UINT32(52000, q.extendReason("aaaa", 50000));
  Approval* b = q.create(areq("s2", "Bash", 60), "bbbb", 0);
  b->hub = true;
  q.decide("bbbb", false, 55000);                             // too late for a reason: plain deny now
  TEST_ASSERT_FALSE(q.find("bbbb")->reasonOpen);
  TEST_ASSERT_TRUE(q.find("bbbb")->answered(55000));
}

static void test_allow_has_no_reason_window() {
  ApprovalQueue q;
  q.create(areq("s1"), "aaaa", 1000);
  q.decide("aaaa", true, 2000);
  TEST_ASSERT_FALSE(q.find("aaaa")->reasonOpen);
  TEST_ASSERT_TRUE(q.find("aaaa")->answered(2000));
  TEST_ASSERT_FALSE(q.setReason("aaaa", "x", 2001));
}

static void test_deny_reason_truncated_utf8() {
  ApprovalQueue q;
  q.create(areq("s1"), "aaaa", 1000);
  q.decide("aaaa", false, 2000);
  char big[400];
  for (int i = 0; i < 398; i += 2) { big[i] = (char)0xC3; big[i + 1] = (char)0xA9; }  // é x199
  big[398] = 0;
  q.setReason("aaaa", big, 3000);
  size_t n = strlen(q.find("aaaa")->message);
  TEST_ASSERT_TRUE(n <= kReasonLen - 1);
  TEST_ASSERT_EQUAL(0, n % 2);                                // no split character
}


// ---- v1.1 hub stream ---------------------------------------------------------------
static const char* kHid = "0123456789abcdef0123456789abcdef";

static bool hubParse(const char* line, HubMsg& m) { return parseHubLine(line, strlen(line), m); }

static void test_hub_parse_event_and_reset() {
  HubMsg m;
  TEST_ASSERT_TRUE(hubParse(R"({"type":"reset"})", m));
  TEST_ASSERT_EQUAL(HubKind::Reset, m.kind);
  TEST_ASSERT_TRUE(hubParse(R"({"type":"ping"})", m));
  TEST_ASSERT_EQUAL(HubKind::Ping, m.kind);
  TEST_ASSERT_TRUE(hubParse(
      R"({"type":"event","age_ms":1500,"event":{"session_id":"s1","event":"PreToolUse","tool":"Edit","project":"web","host":"laptop"}})", m));
  TEST_ASSERT_EQUAL(HubKind::Event, m.kind);
  TEST_ASSERT_EQUAL_UINT32(1500, m.ageMs);
  TEST_ASSERT_TRUE(m.ev.fromHub);
  TEST_ASSERT_EQUAL_STRING("Edit", m.ev.tool);
  TEST_ASSERT_EQUAL_STRING("laptop", m.ev.host);
  // Same validation as the LAN API: device-internal and unknown events refused.
  TEST_ASSERT_FALSE(hubParse(R"({"type":"event","event":{"session_id":"s1","event":"ApprovalCreated"}})", m));
  TEST_ASSERT_FALSE(hubParse(R"({"type":"event","event":{"event":"Stop"}})", m));
  TEST_ASSERT_FALSE(hubParse(R"({"type":"event"})", m));
  TEST_ASSERT_FALSE(hubParse(R"({"type":"bogus"})", m));
  TEST_ASSERT_FALSE(hubParse("not json", m));
}

static void test_hub_parse_approvals() {
  HubMsg m;
  char line[400];
  snprintf(line, sizeof line,
           R"({"type":"approval","id":"%s","session_id":"s1","tool":"Bash","project":"web","host":"laptop","summary":"rm -rf build","detail":"d","remaining_s":42})",
           kHid);
  TEST_ASSERT_TRUE(hubParse(line, m));
  TEST_ASSERT_EQUAL(HubKind::Approval, m.kind);
  TEST_ASSERT_EQUAL_STRING(kHid, m.hubId);
  TEST_ASSERT_EQUAL_UINT32(42, m.req.timeoutS);
  TEST_ASSERT_EQUAL_STRING("rm -rf build", m.req.summary);
  snprintf(line, sizeof line, R"({"type":"approval","id":"%s","session_id":"s1","tool":"Bash","remaining_s":0})", kHid);
  TEST_ASSERT_FALSE(hubParse(line, m));  // already over
  TEST_ASSERT_FALSE(hubParse(R"({"type":"approval","id":"short","session_id":"s1","tool":"Bash","remaining_s":9})", m));
  TEST_ASSERT_FALSE(hubParse(R"({"type":"approval","id":"0123456789ABCDEF0123456789ABCDEF","session_id":"s1","tool":"Bash","remaining_s":9})", m));
  snprintf(line, sizeof line, R"({"type":"approval_closed","id":"%s","decision":"expired"})", kHid);
  TEST_ASSERT_TRUE(hubParse(line, m));
  TEST_ASSERT_EQUAL(HubKind::ApprovalClosed, m.kind);
  TEST_ASSERT_EQUAL(Decision::Expired, m.closed);
}

static void test_hub_event_time_never_before_boot() {
  TEST_ASSERT_EQUAL_UINT32(9000, hubEventTime(10000, 1000));
  TEST_ASSERT_EQUAL_UINT32(1, hubEventTime(10000, 3600000));
}

static void test_hub_reset_keeps_lan_sessions() {
  SessionStore st;
  Event lan = ev("lan", EventType::UserPromptSubmit);
  Event hub = ev("hub", EventType::UserPromptSubmit);
  hub.fromHub = true;
  st.apply(lan, 1000);
  st.apply(hub, 1000);
  TEST_ASSERT_EQUAL(2, st.count());
  TEST_ASSERT_EQUAL(1, st.removeHub());
  TEST_ASSERT_NOT_NULL(st.find("lan"));
  TEST_ASSERT_NULL(st.find("hub"));
}

static void test_hub_decision_reported_once_after_reason() {
  ApprovalQueue q;
  Approval* a = q.create(areq("s1"), "aaaa", 1000);
  a->hub = true;
  strcpy(a->hubId, kHid);
  Approval* lan = q.create(areq("s2"), "bbbb", 1000);
  (void)lan;
  TEST_ASSERT_NULL(q.nextUnreported(1500));            // pending
  q.decide("aaaa", false, 2000);
  q.find("aaaa");
  TEST_ASSERT_NULL(q.nextUnreported(2500));            // reason window open
  q.setReason("aaaa", "use staging", 3000);
  Approval* r = q.nextUnreported(3000);
  TEST_ASSERT_NOT_NULL(r);
  char body[300];
  r->via = (uint8_t)DecidedVia::Key;
  TEST_ASSERT_TRUE(formatHubDecision(*r, body, sizeof body) > 0);
  TEST_ASSERT_EQUAL_STRING(R"({"decision":"deny","message":"use staging","via":"key"})", body);
  r->reported = true;
  TEST_ASSERT_NULL(q.nextUnreported(3000));
  q.decide("bbbb", true, 3500);                         // LAN approvals are never reported to the hub
  TEST_ASSERT_NULL(q.nextUnreported(3500));
  TEST_ASSERT_EQUAL_PTR(q.find("aaaa"), q.findHub(kHid));
}

static void test_hub_cancelled_is_not_reported() {
  ApprovalQueue q;
  Approval* a = q.create(areq("s1"), "aaaa", 1000);
  a->hub = true;
  strcpy(a->hubId, kHid);
  q.cancel("aaaa", 2000);
  TEST_ASSERT_NULL(q.nextUnreported(2000));
  char body[64];
  TEST_ASSERT_EQUAL(0, formatHubDecision(*q.find("aaaa"), body, sizeof body));
}


// ---- v1.2 Wi-Fi sign-in pages -----------------------------------------------------
static void test_probe_classification() {
  TEST_ASSERT_EQUAL(NetStatus::Online, classifyProbe(204, 0));
  TEST_ASSERT_EQUAL(NetStatus::Online, classifyProbe(200, 0));
  TEST_ASSERT_EQUAL(NetStatus::Portal, classifyProbe(200, 512));      // a page instead of an empty 204
  TEST_ASSERT_EQUAL(NetStatus::Portal, classifyProbe(302, 0));
  TEST_ASSERT_EQUAL(NetStatus::Portal, classifyProbe(307, 120));
  TEST_ASSERT_EQUAL(NetStatus::Portal, classifyProbe(511, 10));       // Network Authentication Required
  TEST_ASSERT_EQUAL(NetStatus::NoInternet, classifyProbe(0, 0));      // DNS or connect failed
  TEST_ASSERT_EQUAL(NetStatus::NoInternet, classifyProbe(503, 0));
  TEST_ASSERT_EQUAL_STRING("no_internet", netStatusName(NetStatus::NoInternet));
}

static void test_wifi_qr_escaping() {
  char buf[96];
  TEST_ASSERT_TRUE(wifiQr("AgentDeck-1a2b", "12345678", buf, sizeof buf) > 0);
  TEST_ASSERT_EQUAL_STRING("WIFI:T:WPA;S:AgentDeck-1a2b;P:12345678;;", buf);
  wifiQr("a;b,c:d\\e\"f", "p;w", buf, sizeof buf);
  TEST_ASSERT_EQUAL_STRING("WIFI:T:WPA;S:a\\;b\\,c\\:d\\\\e\\\"f;P:p\\;w;;", buf);
  TEST_ASSERT_EQUAL(0, wifiQr("AgentDeck-1a2b", "12345678", buf, 20));  // doesn't fit
  TEST_ASSERT_EQUAL_STRING("", buf);
}


// ---- v1.4 usage limits ---------------------------------------------------------------
static void test_usage_parse_from_hub() {
  HubMsg m;
  const char* line = R"({"type":"usage","age_s":42,"host":"ejv-predator","windows":[{"name":"five_hour","pct":70,"resets_at":1795847400},{"name":"seven_day","pct":37,"resets_at":1796101200},{"name":"","pct":5},{"name":"seven_day_opus","pct":120}]})";
  TEST_ASSERT_TRUE(parseHubLine(line, strlen(line), m));
  TEST_ASSERT_EQUAL(HubKind::Usage, m.kind);
  TEST_ASSERT_TRUE(m.usage.valid);
  TEST_ASSERT_EQUAL(3, m.usage.n);                    // nameless window skipped
  TEST_ASSERT_EQUAL(70, findWindow(m.usage, "five_hour")->pct);
  TEST_ASSERT_EQUAL_UINT32(1796101200, findWindow(m.usage, "seven_day")->resetsAt);
  TEST_ASSERT_EQUAL(100, findWindow(m.usage, "seven_day_opus")->pct);  // clamped
  TEST_ASSERT_EQUAL_UINT32(42, m.usage.ageS);
  TEST_ASSERT_EQUAL_STRING("ejv-predator", m.usage.host);
  const char* empty = R"({"type":"usage","windows":[]})";
  TEST_ASSERT_FALSE(parseHubLine(empty, strlen(empty), m));
}

static void test_usage_labels_and_levels() {
  char buf[40];
  TEST_ASSERT_EQUAL_STRING("Current session", windowLabel("five_hour", buf, sizeof buf));
  TEST_ASSERT_EQUAL_STRING("This week (all models)", windowLabel("seven_day", buf, sizeof buf));
  TEST_ASSERT_EQUAL_STRING("This week (Opus)", windowLabel("seven_day_opus", buf, sizeof buf));
  TEST_ASSERT_EQUAL_STRING("This week (Oauth apps)", windowLabel("seven_day_oauth_apps", buf, sizeof buf));
  TEST_ASSERT_EQUAL(0, usageLevel(69));
  TEST_ASSERT_EQUAL(1, usageLevel(70));
  TEST_ASSERT_EQUAL(2, usageLevel(90));
}

static void test_usage_crossed_high_once() {
  Usage a{}, b{};
  a.valid = b.valid = true;
  a.n = b.n = 1;
  strcpy(a.w[0].name, "five_hour");
  strcpy(b.w[0].name, "five_hour");
  a.w[0].pct = 85;
  b.w[0].pct = 91;
  TEST_ASSERT_NOT_NULL(crossedHigh(a, b));            // 85 -> 91: warn
  TEST_ASSERT_NULL(crossedHigh(b, b));                // still above: no repeat
  Usage none{};
  TEST_ASSERT_NOT_NULL(crossedHigh(none, b));         // first numbers already high
}

static void test_valid_model_names() {
  TEST_ASSERT_TRUE(validModel(""));
  TEST_ASSERT_TRUE(validModel("haiku"));
  TEST_ASSERT_TRUE(validModel("claude-haiku-5-5"));
  TEST_ASSERT_FALSE(validModel("Haiku"));
  TEST_ASSERT_FALSE(validModel("-x"));
  TEST_ASSERT_FALSE(validModel("a b"));
}

static void test_approval_queue_fifo_and_decide() {
  ApprovalQueue q;
  TEST_ASSERT_NOT_NULL(q.create(areq("s1"), "aaaa", 1000));
  TEST_ASSERT_NOT_NULL(q.create(areq("s2"), "bbbb", 2000));
  TEST_ASSERT_EQUAL(2, q.pendingCount());
  TEST_ASSERT_EQUAL_STRING("aaaa", q.front()->id);
  TEST_ASSERT_NULL(q.decide("bbbb", true, 3000));           // only the front can be decided
  Approval* a = q.decide("aaaa", false, 3000);
  TEST_ASSERT_NOT_NULL(a);
  TEST_ASSERT_EQUAL(Decision::Deny, a->decision);
  TEST_ASSERT_EQUAL_STRING("bbbb", q.front()->id);
  TEST_ASSERT_EQUAL(Decision::Allow, q.decide("bbbb", true, 3500)->decision);
  TEST_ASSERT_NULL(q.front());
  TEST_ASSERT_EQUAL(Decision::Deny, q.find("aaaa")->decision);  // still visible to late polls
}

static void test_approval_expiry_never_allows() {
  ApprovalQueue q;
  q.create(areq("s1", "Bash", 10), "aaaa", 1000);
  int expired = 0;
  TEST_ASSERT_FALSE(q.tick(10999, [&](Approval&) { expired++; }));
  TEST_ASSERT_TRUE(q.tick(11000, [&](Approval&) { expired++; }));
  TEST_ASSERT_EQUAL(1, expired);
  TEST_ASSERT_EQUAL(Decision::Expired, q.find("aaaa")->decision);
  TEST_ASSERT_NULL(q.decide("aaaa", true, 11001));          // too late for a keypress
  TEST_ASSERT_EQUAL(Decision::Expired, q.find("aaaa")->decision);
}

static void test_approval_cancel_and_purge() {
  ApprovalQueue q;
  q.create(areq("s1"), "aaaa", 1000);
  TEST_ASSERT_TRUE(q.sessionHasPending("s1"));
  TEST_ASSERT_NOT_NULL(q.cancel("aaaa", 2000));
  TEST_ASSERT_NULL(q.cancel("aaaa", 2001));                 // already resolved
  TEST_ASSERT_FALSE(q.sessionHasPending("s1"));
  // Not purged until logged, then kept for kKeepResolvedMs.
  q.tick(2000 + kKeepResolvedMs, [](Approval&) {});
  TEST_ASSERT_NOT_NULL(q.find("aaaa"));
  q.forEachUnlogged([](Approval& a) { a.logged = true; });
  q.tick(2000 + kKeepResolvedMs, [](Approval&) {});
  TEST_ASSERT_NULL(q.find("aaaa"));
}

static void test_approval_pending_limit() {
  ApprovalQueue q;
  char id[8];
  for (int i = 0; i < (int)kMaxPending; i++) {
    snprintf(id, sizeof id, "id%d", i);
    TEST_ASSERT_NOT_NULL(q.create(areq("s"), id, 1000));
  }
  TEST_ASSERT_NULL(q.create(areq("s"), "over", 1000));
}

static void test_approval_timeout_clamp() {
  TEST_ASSERT_EQUAL_UINT32(60, clampApprovalTimeout(0));
  TEST_ASSERT_EQUAL_UINT32(5, clampApprovalTimeout(1));
  TEST_ASSERT_EQUAL_UINT32(600, clampApprovalTimeout(100000));
  TEST_ASSERT_EQUAL_UINT32(90, clampApprovalTimeout(90));
}

static void test_parse_approval() {
  ApprovalBody b;
  const char* ok = "{\"session_id\":\"s\",\"tool\":\"Bash\",\"summary\":\"ls\",\"timeout_s\":30}";
  TEST_ASSERT_EQUAL(ParseStatus::Ok, parseApproval(ok, strlen(ok), b));
  TEST_ASSERT_EQUAL_STRING("Bash", b.req.tool);
  TEST_ASSERT_EQUAL_UINT32(30, b.req.timeoutS);
  const char* noTool = "{\"session_id\":\"s\"}";
  TEST_ASSERT_EQUAL(ParseStatus::MissingField, parseApproval(noTool, strlen(noTool), b));
  const char* badT = "{\"session_id\":\"s\",\"tool\":\"Bash\",\"timeout_s\":\"x\"}";
  TEST_ASSERT_EQUAL(ParseStatus::BadValue, parseApproval(badT, strlen(badT), b));
  TEST_ASSERT_EQUAL(ParseStatus::BadJson, parseApproval("{", 1, b));
  const char* dflt = "{\"session_id\":\"s\",\"tool\":\"Bash\"}";
  parseApproval(dflt, strlen(dflt), b);
  TEST_ASSERT_EQUAL_UINT32(60, b.req.timeoutS);
}

static void test_relay_config_round_trip() {
  Config c;
  setDefaults(c);
  TEST_ASSERT_EQUAL_STRING("", c.relayUrl);
  copyStr(c.relayUrl, sizeof c.relayUrl, "https://srv.tail1234.ts.net");
  copyStr(c.relayToken, sizeof c.relayToken, "abcDEF123_-xyz");
  char buf[2048];
  size_t n = serializeConfig(c, buf, sizeof buf, false);
  TEST_ASSERT_TRUE(n > 0);
  Config d;
  TEST_ASSERT_TRUE(parseConfig(buf, n, d));
  TEST_ASSERT_EQUAL_STRING("https://srv.tail1234.ts.net", d.relayUrl);
  TEST_ASSERT_EQUAL_STRING("abcDEF123_-xyz", d.relayToken);
}

static void test_relay_config_validation() {
  TEST_ASSERT_TRUE(validRelayUrl(""));
  TEST_ASSERT_TRUE(validRelayUrl("http://192.168.1.5:8788"));
  TEST_ASSERT_FALSE(validRelayUrl("ftp://x"));
  TEST_ASSERT_FALSE(validRelayUrl("https://"));
  TEST_ASSERT_FALSE(validRelayUrl("https://a b"));
  TEST_ASSERT_TRUE(validRelayToken(""));
  TEST_ASSERT_FALSE(validRelayToken("has space"));
  const char* bad = "{\"relay\":{\"url\":\"javascript:x\",\"token\":\"t\"}}";
  Config c;
  parseConfig(bad, strlen(bad), c);
  TEST_ASSERT_EQUAL_STRING("", c.relayUrl);
}

static std::string dechunk(const char* wire, ChunkedDecoder& d) {
  std::string out;
  for (const char* p = wire; *p; p++) {
    int b = d.feed((uint8_t)*p);
    if (b >= 0) out += (char)b;
  }
  return out;
}

static void test_chunked_decodes_stream() {
  ChunkedDecoder d;
  // Two NDJSON lines split across chunks the way a proxy would, including a
  // chunk boundary in the middle of a line, then the terminating chunk.
  const char* wire = "11\r\n{\"type\":\"start\"}\n\r\n8\r\n{\"type\":\r\na\r\n\"done\"}\nXX\r\n0\r\n\r\n";
  std::string out = dechunk(wire, d);
  TEST_ASSERT_EQUAL_STRING("{\"type\":\"start\"}\n{\"type\":\"done\"}\nXX", out.c_str());
  TEST_ASSERT_TRUE(d.done());
  TEST_ASSERT_FALSE(d.error());
}

static void test_chunked_byte_at_a_time_and_ext() {
  ChunkedDecoder d;
  // Upper-case hex, a chunk extension, a trailer header, and bare LF line ends.
  std::string out = dechunk("A;name=x\r\n0123456789\r\n1\nZ\n0\r\nX-T: 1\r\n\r\n", d);
  TEST_ASSERT_EQUAL_STRING("0123456789Z", out.c_str());
  TEST_ASSERT_TRUE(d.done());
  // Bytes after the end are ignored.
  TEST_ASSERT_EQUAL_INT(-1, d.feed('q'));
}

static void test_chunked_errors() {
  ChunkedDecoder a;
  dechunk("zz\r\n", a);
  TEST_ASSERT_TRUE(a.error());
  ChunkedDecoder b;
  dechunk("\r\n", b);  // size line with no digits
  TEST_ASSERT_TRUE(b.error());
  ChunkedDecoder c;
  dechunk("2\r\nabX", c);  // data not followed by CRLF
  TEST_ASSERT_TRUE(c.error());
  ChunkedDecoder e;
  dechunk("FFFFFFFFFF\r\n", e);  // overflow
  TEST_ASSERT_TRUE(e.error());
  ChunkedDecoder f;
  dechunk("3\r\nab", f);  // incomplete: neither done nor error
  TEST_ASSERT_FALSE(f.done());
  TEST_ASSERT_FALSE(f.error());
}

static void test_hold_to_approve() {
  HoldToApprove h;
  h.reset(10000);
  h.press(10200);                        // inside the 500 ms guard: ignored
  TEST_ASSERT_FALSE(h.holding());
  TEST_ASSERT_FALSE(h.tick(12000));      // still nothing, even much later
  h.press(10600);                        // a new press after the guard
  TEST_ASSERT_TRUE(h.holding());
  TEST_ASSERT_EQUAL_UINT8(50, h.progressPercent(11100));
  TEST_ASSERT_FALSE(h.tick(11599));
  TEST_ASSERT_TRUE(h.tick(11600));       // exactly 1 s
  TEST_ASSERT_FALSE(h.tick(11700));      // fires once
  TEST_ASSERT_FALSE(h.holding());
}

static void test_hold_released_early_or_reset() {
  HoldToApprove h;
  h.reset(0);
  h.press(1000);
  h.release();                           // let go at any point: cancelled
  TEST_ASSERT_FALSE(h.tick(5000));
  TEST_ASSERT_EQUAL_UINT8(0, h.progressPercent(5000));
  h.press(6000);
  h.reset(6500);                         // a different approval appeared mid-hold
  TEST_ASSERT_FALSE(h.holding());
  TEST_ASSERT_FALSE(h.tick(8000));       // the finger still down doesn't count
  h.press(6700);                         // a fresh press inside the new guard
  TEST_ASSERT_FALSE(h.holding());
  h.reset(100);
  h.press(50);                           // press clock older than the modal: ignored
  TEST_ASSERT_FALSE(h.holding());
}

// 20 ms frames at 16 kHz: a sine of the given amplitude, or near-silence.
static Endpointer::Stop feedFor(Endpointer& e, int amplitude, uint32_t ms) {
  static int16_t frame[320];
  static uint32_t phase = 0;
  Endpointer::Stop st = Endpointer::Stop::None;
  for (uint32_t t = 0; t < ms && st == Endpointer::Stop::None; t += 20) {
    for (int i = 0; i < 320; i++, phase++)
      frame[i] = (int16_t)(amplitude * ((phase / 8) % 2 ? 1 : -1) + ((int)(phase * 7919 % 61) - 30));
    st = e.feed(frame, 320, 20);
  }
  return st;
}

static void test_rms_level() {
  int16_t a[4] = {1000, -1000, 1000, -1000};
  TEST_ASSERT_EQUAL_UINT16(1000, rmsLevel(a, 4));
  TEST_ASSERT_EQUAL_UINT16(0, rmsLevel(a, 0));
}

static void test_endpointer_stops_after_silence() {
  Endpointer e;
  TEST_ASSERT_EQUAL(Endpointer::Stop::None, feedFor(e, 0, 500));     // room noise
  TEST_ASSERT_FALSE(e.heardSpeech());
  TEST_ASSERT_EQUAL(Endpointer::Stop::None, feedFor(e, 3000, 1500)); // talking
  TEST_ASSERT_TRUE(e.heardSpeech());
  TEST_ASSERT_EQUAL(Endpointer::Stop::None, feedFor(e, 0, 1900));    // a pause < 2 s
  TEST_ASSERT_EQUAL(Endpointer::Stop::None, feedFor(e, 3000, 500));  // talking again
  TEST_ASSERT_EQUAL(Endpointer::Stop::Silence, feedFor(e, 0, 2100)); // done
}

static void test_endpointer_no_speech_and_cap() {
  Endpointer a;
  TEST_ASSERT_EQUAL(Endpointer::Stop::None, feedFor(a, 3000, 60));     // a click is not speech
  TEST_ASSERT_EQUAL(Endpointer::Stop::NoSpeech, feedFor(a, 0, 9000));
  TEST_ASSERT_FALSE(a.heardSpeech());
  Endpointer b;
  TEST_ASSERT_EQUAL(Endpointer::Stop::MaxLength, feedFor(b, 3000, 31000));  // talks non-stop
  TEST_ASSERT_UINT32_WITHIN(20, Endpointer::kMaxMs, b.elapsedMs());
}

// Reference IMA ADPCM block decoder (same algorithm as the relay's).
static std::vector<int16_t> adpcmDecode(const uint8_t* d, size_t bytes) {
  std::vector<int16_t> out;
  for (size_t b = 0; b + AdpcmEncoder::kBlockBytes <= bytes; b += AdpcmEncoder::kBlockBytes) {
    const uint8_t* h = d + b;
    int32_t pred = (int16_t)(h[0] | (h[1] << 8));
    int idx = h[2];
    out.push_back((int16_t)pred);
    for (size_t k = 0; k < 504; k++) {
      uint8_t nib = (k % 2 == 0) ? (h[4 + k / 2] & 0x0F) : (h[4 + k / 2] >> 4);
      int32_t step = kAdpcmStep[idx];
      int32_t delta = step >> 3;
      if (nib & 4) delta += step;
      if (nib & 2) delta += step >> 1;
      if (nib & 1) delta += step >> 2;
      pred += (nib & 8) ? -delta : delta;
      if (pred > 32767) pred = 32767;
      if (pred < -32768) pred = -32768;
      idx += kAdpcmIndex[nib];
      if (idx < 0) idx = 0;
      if (idx > 88) idx = 88;
      out.push_back((int16_t)pred);
    }
  }
  return out;
}

static double snrDb(const int16_t* a, const int16_t* b, size_t n) {
  double sig = 0, err = 0;
  for (size_t i = 0; i < n; i++) {
    sig += (double)a[i] * a[i];
    err += (double)(a[i] - b[i]) * (a[i] - b[i]);
  }
  return 10 * log10(sig / (err + 1));
}

static void test_adpcm_round_trip() {
  const size_t n = 16000;  // 1 s
  std::vector<int16_t> pcm(n);
  for (size_t i = 0; i < n; i++)  // speech-band tone mix
    pcm[i] = (int16_t)(6000 * sin(2 * M_PI * 220 * i / 16000.0) + 3000 * sin(2 * M_PI * 1100 * i / 16000.0));
  std::vector<uint8_t> buf(64 * 1024);
  AdpcmEncoder e;
  e.begin(buf.data(), buf.size());
  for (size_t i = 0; i < n; i += 320) TEST_ASSERT_TRUE(e.add(&pcm[i], 320));
  size_t bytes = e.finish();
  size_t blocks = (n + 504) / 505;
  TEST_ASSERT_EQUAL_UINT32(blocks * 256, bytes);           // 32 blocks, ~4:1
  TEST_ASSERT_EQUAL_UINT32(n, e.samples());
  auto dec = adpcmDecode(buf.data(), bytes);
  TEST_ASSERT_EQUAL_UINT32(blocks * 505, dec.size());      // padded last block
  TEST_ASSERT_EQUAL_INT16(pcm[0], dec[0]);                  // header sample is exact
  TEST_ASSERT_EQUAL_INT16(pcm[505], dec[505]);
  double snr = snrDb(pcm.data(), dec.data(), n);
  TEST_ASSERT_TRUE_MESSAGE(snr > 20.0, "ADPCM SNR too low");
}

static void test_adpcm_buffer_full() {
  std::vector<int16_t> pcm(2000, 1000);
  uint8_t buf[600];  // room for 2 whole blocks (512 bytes); the rest is unused
  AdpcmEncoder e;
  e.begin(buf, sizeof(buf));
  TEST_ASSERT_FALSE(e.add(pcm.data(), pcm.size()));  // only 1010 samples fit
  TEST_ASSERT_EQUAL_UINT32(1010, e.samples());
  TEST_ASSERT_EQUAL_UINT32(512, e.finish());
}

static void chatId(char* out, int n) { snprintf(out, 40, "%08x-0000-4000-8000-000000000000", n); }

static void test_chat_index_touch_and_evict() {
  ChatIndex ix;
  char id[40], ev[40] = "";
  for (int i = 0; i < (int)kChatKeep; i++) {
    chatId(id, i);
    TEST_ASSERT_FALSE(ix.touch(id, 1000 + i, "question", ev, sizeof(ev)));
  }
  TEST_ASSERT_EQUAL_UINT32(kChatKeep, ix.size());
  chatId(id, 0);                                   // resuming the oldest moves it to newest
  TEST_ASSERT_FALSE(ix.touch(id, 5000, "ignored", ev, sizeof(ev)));
  TEST_ASSERT_EQUAL_STRING(id, ix.newest()->id);
  TEST_ASSERT_EQUAL_STRING("question", ix.newest()->q);   // keeps its first question
  chatId(id, 999);                                 // a 51st conversation evicts the oldest (now #1)
  TEST_ASSERT_TRUE(ix.touch(id, 6000, "new one", ev, sizeof(ev)));
  char want[40];
  chatId(want, 1);
  TEST_ASSERT_EQUAL_STRING(want, ev);
  TEST_ASSERT_EQUAL_UINT32(kChatKeep, ix.size());
  TEST_ASSERT_NULL(ix.find(want));
  TEST_ASSERT_FALSE(ix.touch("../../etc/passwd", 1, "x", ev, sizeof(ev)));  // never a path
}

static void test_chat_index_lines() {
  ChatIndex a, b;
  char id[40], line[200];
  chatId(id, 7);
  a.touch(id, 1795800000, "what OS is this \"machine\"?", nullptr, 0);
  TEST_ASSERT_TRUE(ChatIndex::formatLine(*a.newest(), line, sizeof(line)) > 0);
  TEST_ASSERT_TRUE(b.parseLine(line));
  TEST_ASSERT_EQUAL_STRING(id, b.newest()->id);
  TEST_ASSERT_EQUAL_UINT32(1795800000, b.newest()->t);
  TEST_ASSERT_EQUAL_STRING("what OS is this \"machine\"?", b.newest()->q);
  TEST_ASSERT_FALSE(b.parseLine(line));            // duplicate id ignored
  TEST_ASSERT_FALSE(b.parseLine("{nope"));
  TEST_ASSERT_FALSE(b.parseLine("{\"id\":\"x\",\"t\":1}"));

  ChatKind k;
  const char* text;
  char buf[64];
  TEST_ASSERT_TRUE(formatChatLine(5, ChatKind::Assistant, "hi\nthere", line, sizeof(line)) > 0);
  TEST_ASSERT_TRUE(parseChatLine(line, k, text, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL(ChatKind::Assistant, k);
  TEST_ASSERT_EQUAL_STRING("hi\nthere", text);
  TEST_ASSERT_FALSE(parseChatLine("{\"k\":\"z\",\"s\":\"x\"}", k, text, buf, sizeof(buf)));
}

static void test_ota_flow_confirm_and_decline() {
  OtaFlow f;
  TEST_ASSERT_TRUE(f.begin(1700000, "1.0.1"));
  TEST_ASSERT_FALSE(f.begin(10, "x"));                       // one at a time
  TEST_ASSERT_FALSE(f.confirm(0));                           // nothing to confirm while receiving
  f.uploaded(true, nullptr, 1000);
  TEST_ASSERT_EQUAL(OtaState::Awaiting, f.state());
  TEST_ASSERT_FALSE(f.begin(10, "x"));                       // waiting for you: no new upload
  TEST_ASSERT_TRUE(f.confirm(5000));
  TEST_ASSERT_EQUAL(OtaState::Installing, f.state());
  TEST_ASSERT_EQUAL_STRING("installing", otaStateName(f.state()));

  OtaFlow g;
  g.begin(1, "1.0.2");
  g.uploaded(true, nullptr, 0);
  g.decline();
  TEST_ASSERT_EQUAL(OtaState::Declined, g.state());
  TEST_ASSERT_FALSE(g.confirm(10));                          // declined stays declined
  TEST_ASSERT_TRUE(g.begin(1, "1.0.3"));                     // a new upload may start
}

static void test_ota_flow_timeout_and_failure() {
  OtaFlow f;
  f.begin(1, "1.0.1");
  f.uploaded(true, nullptr, 1000);
  f.tick(1000 + kOtaConfirmMs - 1);
  TEST_ASSERT_TRUE(f.waiting());
  TEST_ASSERT_FALSE(f.confirm(1000 + kOtaConfirmMs));        // too late even before tick runs
  f.tick(1000 + kOtaConfirmMs);
  TEST_ASSERT_EQUAL(OtaState::Declined, f.state());
  OtaFlow g;
  g.begin(1, "");
  TEST_ASSERT_EQUAL_STRING("unknown", g.version());
  g.uploaded(false, "MD5 mismatch", 0);
  TEST_ASSERT_EQUAL(OtaState::Failed, g.state());
  TEST_ASSERT_EQUAL_STRING("MD5 mismatch", g.reason());
  TEST_ASSERT_FALSE(g.confirm(1));
}

static void test_ota_healthy_rule() {
  const core::OtaSelfCheck ok{1000, 50, true};
  TEST_ASSERT_FALSE(otaHealthy(29999, true, ok));
  TEST_ASSERT_TRUE(otaHealthy(30000, true, ok));
  TEST_ASSERT_FALSE(otaHealthy(89999, false, ok));
  TEST_ASSERT_TRUE(otaHealthy(90000, false, ok));
  // P-8: an image that boots but doesn't serve is not kept.
  TEST_ASSERT_FALSE(otaHealthy(90000, true, core::OtaSelfCheck{1000, 50, false}));   // no API server
  TEST_ASSERT_FALSE(otaHealthy(90000, true, core::OtaSelfCheck{199, 50, true}));     // UI loop barely ran
  TEST_ASSERT_FALSE(otaHealthy(90000, true, core::OtaSelfCheck{1000, 5000, true}));  // a loop pass stalled
  TEST_ASSERT_TRUE(otaHealthy(90000, true, core::OtaSelfCheck{200, 4999, true}));
}

// ---- v1.3 runners ---------------------------------------------------------------

static void test_runners_parse_basic() {
  const char* j =
      "{\"runners\":[{\"name\":\"ejv-p1g4\",\"projects\":[\"sandbox\",\"agentdeck\"],\"online\":true},"
      "{\"name\":\"ejv-predator\",\"projects\":[],\"online\":true}]}";
  Runner r[4];
  TEST_ASSERT_EQUAL(2, parseRunners(j, strlen(j), r, 4));
  TEST_ASSERT_EQUAL_STRING("ejv-p1g4", r[0].name);
  TEST_ASSERT_EQUAL(2, r[0].projectCount);
  TEST_ASSERT_EQUAL_STRING("sandbox", r[0].projects[0]);
  TEST_ASSERT_EQUAL_STRING("agentdeck", r[0].projects[1]);
  TEST_ASSERT_FALSE(r[0].legacy);
  TEST_ASSERT_EQUAL_STRING("ejv-predator", r[1].name);
  TEST_ASSERT_EQUAL(0, r[1].projectCount);
}

static void test_runners_skip_offline_and_invalid() {
  const char* j =
      "{\"runners\":[{\"name\":\"off\",\"projects\":[\"a\"],\"online\":false},"
      "{\"projects\":[\"a\"],\"online\":true},{\"name\":\"\",\"online\":true},42,\"x\","
      "{\"name\":\"ok\",\"projects\":[\"\",7,null,\"p\"]},"
      "{\"name\":\"legacy\",\"projects\":[\"q\"],\"legacy\":true}]}";
  Runner r[8];
  TEST_ASSERT_EQUAL(2, parseRunners(j, strlen(j), r, 8));
  TEST_ASSERT_EQUAL_STRING("ok", r[0].name);  // "online" missing counts as online
  TEST_ASSERT_EQUAL(1, r[0].projectCount);
  TEST_ASSERT_EQUAL_STRING("p", r[0].projects[0]);
  TEST_ASSERT_TRUE(r[1].legacy);
}

static void test_runners_caps_and_truncation() {
  std::string j = "{\"runners\":[";
  for (int i = 0; i < 5; i++) {
    if (i) j += ",";
    j += "{\"name\":\"r" + std::to_string(i) + "\",\"projects\":[";
    for (int k = 0; k < 20; k++) j += (k ? ",\"p" : "\"p") + std::to_string(k) + "\"";
    j += "]}";
  }
  j += "]}";
  Runner r[3];
  TEST_ASSERT_EQUAL(3, parseRunners(j.c_str(), j.size(), r, 3));
  TEST_ASSERT_EQUAL(kMaxRunnerProjects, r[2].projectCount);
  TEST_ASSERT_EQUAL_STRING("p15", r[2].projects[15]);

  // 31 ASCII bytes then a 2-byte character: 33 bytes don't fit in 32, so the
  // character is dropped whole rather than split.
  std::string longName(31, 'a');
  longName += "\xC3\xA9";
  std::string j2 = "{\"runners\":[{\"name\":\"" + longName + "\",\"projects\":[\"" + longName + "\"]}]}";
  TEST_ASSERT_EQUAL(1, parseRunners(j2.c_str(), j2.size(), r, 3));
  TEST_ASSERT_EQUAL(31, strlen(r[0].name));
  TEST_ASSERT_EQUAL(31, strlen(r[0].projects[0]));
}

static void test_runners_malformed() {
  Runner r[2];
  TEST_ASSERT_EQUAL(0, parseRunners("not json", 8, r, 2));
  TEST_ASSERT_EQUAL(0, parseRunners("{}", 2, r, 2));
  TEST_ASSERT_EQUAL(0, parseRunners("{\"runners\":{}}", 14, r, 2));
  TEST_ASSERT_EQUAL(0, parseRunners("{\"runners\":[]}", 14, r, 2));
  TEST_ASSERT_EQUAL(0, parseRunners(nullptr, 0, r, 2));
  TEST_ASSERT_EQUAL(0, parseRunners("{\"runners\":[{\"name\":\"a\"}]}", 26, r, 0));
}

// ---- v1.4.2 task replies ----------------------------------------------------
static void test_reply_piece_parse() {
  const char* j =
      "{\"id\":\"x\",\"project\":\"web\",\"prompt\":\"fix it\",\"model\":\"haiku\",\"state\":\"done\","
      "\"runner\":\"laptop\",\"total\":10,\"offset\":0,\"next\":5,\"text\":\"caf\\u00e9\"}";
  core::ReplyPiece m;
  char text[16];
  size_t n = 0;
  TEST_ASSERT_TRUE(core::parseReplyPiece(j, strlen(j), m, text, sizeof(text), n));
  TEST_ASSERT_EQUAL_STRING("x", m.id);
  TEST_ASSERT_EQUAL_STRING("web", m.project);
  TEST_ASSERT_EQUAL_STRING("laptop", m.runner);
  TEST_ASSERT_EQUAL_STRING("fix it", m.prompt);
  TEST_ASSERT_EQUAL_UINT32(10, m.total);
  TEST_ASSERT_EQUAL_UINT32(5, m.next);
  TEST_ASSERT_EQUAL_STRING("caf\xc3\xa9", text);
  TEST_ASSERT_EQUAL(5, (int)n);
  // Truncated to fit, never mid-character: "caf" + 2-byte e-acute into 5 bytes -> "caf".
  char small[5];
  TEST_ASSERT_TRUE(core::parseReplyPiece(j, strlen(j), m, small, sizeof(small), n));
  TEST_ASSERT_EQUAL_STRING("caf", small);
}

static void test_reply_piece_malformed() {
  core::ReplyPiece m;
  char text[16];
  size_t n = 9;
  const char* bad[] = {"", "nope", "[]", "{\"total\":1,\"offset\":0}", "{\"total\":4,\"offset\":3,\"next\":2}",
                       "{\"total\":4,\"offset\":0,\"next\":5}", "{\"total\":-1,\"offset\":0,\"next\":0}"};
  for (const char* j : bad) TEST_ASSERT_FALSE(core::parseReplyPiece(j, strlen(j), m, text, sizeof(text), n));
  TEST_ASSERT_EQUAL(0, (int)n);
}

static void test_reply_pages() {
  // Breaks after a newline in the page's last quarter.
  const char* a = "aaaaaaa\nbbbbbbbbbbbbbbbb";
  TEST_ASSERT_EQUAL(8, (int)core::replyPageEnd(a, strlen(a), 0, 10));
  // No newline: hard cut, but never inside a UTF-8 character (\xc3\xa9 at 9..10).
  const char* b = "abcdefghi\xc3\xa9xyz";
  TEST_ASSERT_EQUAL(9, (int)core::replyPageEnd(b, strlen(b), 0, 10));
  TEST_ASSERT_EQUAL((int)strlen(b), (int)core::replyPageEnd(b, strlen(b), 9, 10));
  TEST_ASSERT_EQUAL(2, (int)core::replyPageCount(b, strlen(b), 10));
  TEST_ASSERT_EQUAL(1, (int)core::replyPageCount("", 0, 10));
  // Pages tile the whole text.
  char big[1000];
  for (int i = 0; i < 999; i++) big[i] = (i % 37 == 36) ? '\n' : 'x';
  big[999] = 0;
  size_t at = 0, pages = 0;
  while (at < 999) {
    size_t e = core::replyPageEnd(big, 999, at, 100);
    TEST_ASSERT_TRUE(e > at && e - at <= 100);
    at = e;
    pages++;
  }
  TEST_ASSERT_EQUAL((int)pages, (int)core::replyPageCount(big, 999, 100));
}

// Re-audit N-5: legacy /status is off by default, and the pre-1.5.0 key
// (saved as true by the old default) no longer turns it on.
static void test_config_legacy_status_opt_in() {
  Config c;
  TEST_ASSERT_TRUE(parseConfig("{}", 2, c));
  TEST_ASSERT_FALSE(c.legacyStatusEnabled);
  const char* old = R"({"legacy_status_enabled":true})";
  TEST_ASSERT_TRUE(parseConfig(old, strlen(old), c));
  TEST_ASSERT_FALSE(c.legacyStatusEnabled);
}

// Re-audit N-7: the SD copy carries no secrets, and only its preferences are
// ever applied to the NVS config.
static void test_config_sd_copy_has_no_secrets() {
  Config c;
  setDefaults(c);
  upsertNetwork(c, "home", "wifi-password-1");
  generateToken(c.token, fakeRand);
  copyStr(c.relayUrl, sizeof(c.relayUrl), "https://relay.example");
  copyStr(c.relayToken, sizeof(c.relayToken), "relay-secret-token");
  c.brightness = 7;
  char buf[2048];
  TEST_ASSERT_TRUE(serializeConfig(c, buf, sizeof(buf), true, false));
  TEST_ASSERT_NULL(strstr(buf, "wifi-password-1"));
  TEST_ASSERT_NULL(strstr(buf, c.token));
  TEST_ASSERT_NULL(strstr(buf, "relay-secret-token"));
  TEST_ASSERT_NULL(strstr(buf, "relay.example"));
  Config sd;
  TEST_ASSERT_TRUE(parseConfig(buf, strlen(buf), sd));
  TEST_ASSERT_FALSE(hasSecrets(sd));
  TEST_ASSERT_EQUAL(7, sd.brightness);
  TEST_ASSERT_TRUE(hasSecrets(c));

  // A planted card: other networks, token and relay. Only preferences apply.
  const char* planted = R"({"wifi":[{"ssid":"evil","psk":"x"}],"token":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
    "relay":{"url":"https://evil.example","token":"t"},"brightness":3,"gen":99})";
  Config p;
  TEST_ASSERT_TRUE(parseConfig(planted, strlen(planted), p));
  Config merged = c;
  applyPreferences(merged, p);
  TEST_ASSERT_EQUAL(3, merged.brightness);
  TEST_ASSERT_EQUAL_STRING(c.token, merged.token);
  TEST_ASSERT_EQUAL_STRING("https://relay.example", merged.relayUrl);
  TEST_ASSERT_EQUAL(1, merged.wifiCount);
  TEST_ASSERT_EQUAL_STRING("home", merged.wifi[0].ssid);
}

static void test_config_copy_choice() {
  using core::pickConfigCopy;
  TEST_ASSERT_EQUAL(1, pickConfigCopy(true, 5, true, 5));   // tie: SD (edited on a PC)
  TEST_ASSERT_EQUAL(1, pickConfigCopy(true, 6, true, 5));
  TEST_ASSERT_EQUAL(2, pickConfigCopy(true, 4, true, 5));   // SD write failed earlier: NVS is newer
  TEST_ASSERT_EQUAL(1, pickConfigCopy(true, 0, false, 0));
  TEST_ASSERT_EQUAL(2, pickConfigCopy(false, 0, true, 3));
  TEST_ASSERT_EQUAL(0, pickConfigCopy(false, 0, false, 0));
  // gen round-trips; older configs without it read as 0.
  core::Config c;
  core::setDefaults(c);
  c.gen = 42;
  char buf[2048];
  TEST_ASSERT_TRUE(core::serializeConfig(c, buf, sizeof(buf), true));
  core::Config d;
  TEST_ASSERT_TRUE(core::parseConfig(buf, strlen(buf), d));
  TEST_ASSERT_EQUAL_UINT32(42, d.gen);
  TEST_ASSERT_TRUE(core::parseConfig("{}", 2, d));
  TEST_ASSERT_EQUAL_UINT32(0, d.gen);
}


// ---- v1.4.4 audit S-1 / S-4 / S-6 ------------------------------------------

static void test_keyguard_continuous_typing_never_arms() {
  KeyGuard g;
  uint32_t t = 10000;
  for (int i = 0; i < 20; i++) g.noteKey(t += 300);   // typing before the modal
  g.onShow(t += 100);
  TEST_ASSERT_TRUE(g.locked());                         // was typing: locked
  for (int i = 0; i < 20; i++) {
    t += 300;
    TEST_ASSERT_FALSE(g.armed(t));                      // a 'y' here never counts
    g.noteKey(t);
  }
  t += 5000;
  TEST_ASSERT_FALSE(g.armed(t));                        // still locked after a pause
  g.unlock();                                           // trackball click
  TEST_ASSERT_TRUE(g.armed(t));
}

static void test_keyguard_quiet_period() {
  KeyGuard g;
  g.onShow(1000);                                       // no typing before
  TEST_ASSERT_FALSE(g.locked());
  TEST_ASSERT_FALSE(g.armed(1000 + kKeyQuietMs - 1));
  TEST_ASSERT_TRUE(g.armed(1000 + kKeyQuietMs));
  g.noteKey(2000);                                      // any key restarts the quiet period
  TEST_ASSERT_FALSE(g.armed(2000 + kKeyQuietMs - 1));
  TEST_ASSERT_TRUE(g.armed(2000 + kKeyQuietMs));
  // Typing that stopped more than 2 s before the modal doesn't lock it.
  KeyGuard h;
  h.noteKey(5000);
  h.onShow(5000 + kTypingLockMs);
  TEST_ASSERT_FALSE(h.locked());
  TEST_ASSERT_TRUE(h.armed(5000 + kTypingLockMs + kKeyQuietMs));
}

// Re-audit N-13: a text field had the keyboard, so even after a long pause
// the modal starts locked until a trackball click.
static void test_keyguard_text_open_starts_locked() {
  KeyGuard g;
  g.noteKey(1000);
  g.onShow(60000, true);          // a minute after the last key, but chat was open
  TEST_ASSERT_TRUE(g.locked());
  TEST_ASSERT_FALSE(g.armed(70000));
  g.unlock();
  TEST_ASSERT_TRUE(g.armed(70000));
  KeyGuard h;
  h.noteKey(1000);
  h.onShow(60000, false);         // the list screen: not locked
  TEST_ASSERT_FALSE(h.locked());
}

static void test_keyguard_reason_editor_hands_over() {
  // Deny A, type a reason; B takes the screen mid-sentence: B starts locked.
  KeyGuard g;
  g.onShow(1000);
  g.noteKey(3000);                                      // 'n' on A
  for (uint32_t t = 3200; t < 6000; t += 150) g.noteKey(t);   // "you should use..."
  g.onShow(6000);                                       // B appears
  TEST_ASSERT_TRUE(g.locked());
  TEST_ASSERT_FALSE(g.armed(6100));
  g.restart(9000);                                      // screen woke: keeps the lock
  TEST_ASSERT_TRUE(g.locked());
}

static void test_hidden_bytes_block_allow() {
  ApprovalQueue q;
  ApprovalRequest r = areq("s1");
  r.hiddenBytes = 2048;
  TEST_ASSERT_NOT_NULL(q.create(r, "aaaa", 1000));
  TEST_ASSERT_NULL(q.decide("aaaa", true, 1500));       // allow refused
  TEST_ASSERT_EQUAL(Decision::Pending, q.find("aaaa")->decision);
  TEST_ASSERT_NOT_NULL(q.decide("aaaa", false, 1600));  // deny still works
  ApprovalBody b;
  const char* json = R"({"session_id":"s","tool":"Bash","detail":"x","hidden_bytes":4096})";
  TEST_ASSERT_EQUAL(ParseStatus::Ok, parseApproval(json, strlen(json), b));
  TEST_ASSERT_EQUAL_UINT32(4096, b.req.hiddenBytes);
  const char* json2 = R"({"session_id":"s","tool":"Bash","hidden_bytes":-5})";
  TEST_ASSERT_EQUAL(ParseStatus::Ok, parseApproval(json2, strlen(json2), b));
  TEST_ASSERT_EQUAL_UINT32(0, b.req.hiddenBytes);
}

static void test_hub_remaining_not_raised() {
  HubMsg m;
  char line[300];
  snprintf(line, sizeof line, R"({"type":"approval","id":"%s","session_id":"s1","tool":"Bash","remaining_s":2})", kHid);
  TEST_ASSERT_TRUE(hubParse(line, m));
  TEST_ASSERT_EQUAL_UINT32(2, m.req.timeoutS);          // S-6: not raised to 5 s
  ApprovalQueue q;
  q.create(m.req, "bbbb", 1000);
  TEST_ASSERT_EQUAL_UINT32(2000, q.find("bbbb")->timeoutMs);
}


static void test_sha256_known() {
  char h[65];
  sha256Hex("", 0, h);
  TEST_ASSERT_EQUAL_STRING("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", h);
  sha256Hex("abc", 3, h);
  TEST_ASSERT_EQUAL_STRING("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", h);
  std::string big(1000, 'a');
  sha256Hex(big.data(), big.size(), h);
  TEST_ASSERT_EQUAL_STRING("41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3", h);
  // RFC 4231 test case 2
  hmacSha256Hex("Jefe", "what do ya want for nothing?", 28, h);
  TEST_ASSERT_EQUAL_STRING("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", h);
}

// Same vector as host/tests/test_hook.py::test_signature_vector.
static void test_lan_hmac_vector() {
  const char* token = "kkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkk";
  char body[65];
  sha256Hex("{\"a\":1}", 7, body);
  const char* hdr = "AgentDeck ts=1795980000,nonce=00112233aabbccdd,"
                    "sig=10e936165c10fde6fb78ec9045da4ed9ae394c641aba3c86538ad1b17e85449d";
  SignedAuth a;
  TEST_ASSERT_EQUAL(AuthResult::Ok, verifyRequest(token, hdr, "POST", "/api/v1/approvals", body, 0, &a));
  TEST_ASSERT_EQUAL_STRING("00112233aabbccdd", a.nonce);
  TEST_ASSERT_EQUAL(AuthResult::Ok, verifyRequest(token, hdr, "POST", "/api/v1/approvals", body, 1795980100, nullptr));
  TEST_ASSERT_EQUAL(AuthResult::Stale, verifyRequest(token, hdr, "POST", "/api/v1/approvals", body, 1795980200, nullptr));
  TEST_ASSERT_EQUAL(AuthResult::BadSig, verifyRequest(token, hdr, "POST", "/api/v1/events", body, 0, nullptr));
  TEST_ASSERT_EQUAL(AuthResult::BadSig, verifyRequest("other-token-xxxxxxxxxxxxxxxxxxxx", hdr, "POST", "/api/v1/approvals", body, 0, nullptr));
  TEST_ASSERT_EQUAL(AuthResult::BadHeader, verifyRequest(token, "Bearer kkkk", "POST", "/api/v1/approvals", body, 0, nullptr));
  TEST_ASSERT_EQUAL(AuthResult::BadHeader, verifyRequest(token, nullptr, "GET", "/", body, 0, nullptr));
  TEST_ASSERT_FALSE(parseSignedAuth("AgentDeck ts=1,nonce=XYZ,sig=00", a));
  char d[65];
  decisionSig(token, "abc", "allow", "00112233aabbccdd", "8899aabbccddeeff", d);
  TEST_ASSERT_EQUAL_STRING("c35a9daaf54c6fbb5c207e07dfd75799d33cc6fbb2b7dad1ed7a0875fed6e998", d);
  createdSig(token, "abc", "8899aabbccddeeff", d);
  TEST_ASSERT_EQUAL_STRING("743c2204930da998a7c511f090647d62c1bb02a45bdaa8120828ed402bac309c", d);
  // A query is part of the signed path (v1.5.0, N-9): the same header no longer verifies.
  TEST_ASSERT_EQUAL(AuthResult::BadSig, verifyRequest(token, hdr, "POST", "/api/v1/approvals?wait=5", body, 0, nullptr));
}

static void test_nonce_ring() {
  NonceRing r;
  const uint32_t t0 = 1795980000;
  TEST_ASSERT_FALSE(r.replayed("00112233aabbccdd", t0));
  r.add("00112233aabbccdd", t0);
  TEST_ASSERT_TRUE(r.replayed("00112233aabbccdd", t0));
  char n[17];
  for (int i = 0; i < (int)kNonceRing; i++) {
    snprintf(n, sizeof n, "%016x", i + 1);
    TEST_ASSERT_FALSE(r.replayed(n, t0 + 1));
    r.add(n, t0 + 1);
  }
  // Re-audit N-2: pushed out of the ring, but its timestamp is now below the
  // floor, so the replay is still refused.
  TEST_ASSERT_EQUAL_UINT32(t0, r.floor());
  TEST_ASSERT_TRUE(r.replayed("00112233aabbccdd", t0));
  TEST_ASSERT_FALSE(r.replayed("ffffffffffffffff", t0 + 1));  // same second as the ring: still fine
  r.raiseFloor(t0 + 100);                                      // first NTP time after a reboot
  TEST_ASSERT_TRUE(r.replayed("eeeeeeeeeeeeeeee", t0 + 100));
  TEST_ASSERT_FALSE(r.replayed("eeeeeeeeeeeeeeee", t0 + 101));
  r.raiseFloor(t0);                                            // never lowers
  TEST_ASSERT_EQUAL_UINT32(t0 + 100, r.floor());
}


static void test_ota_versions_and_message() {
  TEST_ASSERT_EQUAL(0, compareVersions("1.4.4", "1.4.4"));
  TEST_ASSERT_EQUAL(-1, compareVersions("1.4.3", "1.4.4"));
  TEST_ASSERT_EQUAL(1, compareVersions("1.4.10", "1.4.9"));
  TEST_ASSERT_EQUAL(1, compareVersions("1.5", "1.4.9"));
  TEST_ASSERT_EQUAL(0, compareVersions("1.4.4-bad", "1.4.4"));
  TEST_ASSERT_EQUAL(-1, compareVersions("", "1.0"));
  char m[160];
  TEST_ASSERT_TRUE(otaSignedMessage("1.4.4", "ab12", m, sizeof m));
  TEST_ASSERT_EQUAL_STRING("agentdeck-ota\n1.4.4\nab12", m);
  TEST_ASSERT_FALSE(otaSignedMessage("1.4.4", "ab12", m, 10));
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_relay_config_round_trip);
  RUN_TEST(test_relay_config_validation);
  RUN_TEST(test_approval_queue_fifo_and_decide);
  RUN_TEST(test_usage_parse_from_hub);
  RUN_TEST(test_usage_labels_and_levels);
  RUN_TEST(test_usage_crossed_high_once);
  RUN_TEST(test_valid_model_names);
  RUN_TEST(test_probe_classification);
  RUN_TEST(test_wifi_qr_escaping);
  RUN_TEST(test_hub_parse_event_and_reset);
  RUN_TEST(test_hub_parse_approvals);
  RUN_TEST(test_hub_event_time_never_before_boot);
  RUN_TEST(test_hub_reset_keeps_lan_sessions);
  RUN_TEST(test_hub_decision_reported_once_after_reason);
  RUN_TEST(test_hub_cancelled_is_not_reported);
  RUN_TEST(test_deny_reason_held_then_sent);
  RUN_TEST(test_deny_reason_skip_and_timeout);
  RUN_TEST(test_deny_reason_window_ends_before_hook_gives_up);
  RUN_TEST(test_allow_has_no_reason_window);
  RUN_TEST(test_deny_reason_extends_while_typing);
  RUN_TEST(test_hub_deny_reason_closes_before_hub_expiry);
  RUN_TEST(test_deny_reason_truncated_utf8);
  RUN_TEST(test_approval_expiry_never_allows);
  RUN_TEST(test_approval_cancel_and_purge);
  RUN_TEST(test_approval_pending_limit);
  RUN_TEST(test_approval_timeout_clamp);
  RUN_TEST(test_parse_approval);
  RUN_TEST(test_alert_on_state_entry);
  RUN_TEST(test_alert_priority);
  RUN_TEST(test_approval_repeats_every_15s);
  RUN_TEST(test_alert_names);
  RUN_TEST(test_quiet_hours);
  RUN_TEST(test_screen_power);
  RUN_TEST(test_parse_wav);
  RUN_TEST(test_format_duration);
  RUN_TEST(test_short_id);
  RUN_TEST(test_card_detail_and_elapsed);
  RUN_TEST(test_card_line_shows_host);
  RUN_TEST(test_session_start_creates_idle);
  RUN_TEST(test_prompt_submit_working_resets_timer);
  RUN_TEST(test_tool_use_sets_last_tool_and_history);
  RUN_TEST(test_notification_waiting_sets_message);
  RUN_TEST(test_approval_created_and_resolved);
  RUN_TEST(test_stop_done);
  RUN_TEST(test_session_end_removes_after_fade);
  RUN_TEST(test_session_end_for_unknown_is_noop);
  RUN_TEST(test_error_flag_sets_error);
  RUN_TEST(test_legacy_explicit_state);
  RUN_TEST(test_invalid_event_rejected);
  RUN_TEST(test_ninth_session_evicts_oldest_done);
  RUN_TEST(test_full_with_no_done_refuses);
  RUN_TEST(test_stale_and_drop);
  RUN_TEST(test_sorted_by_urgency);
  RUN_TEST(test_copy_str_utf8_safe);
  RUN_TEST(test_message_truncated_to_200);
  RUN_TEST(test_parse_event_ok);
  RUN_TEST(test_parse_event_errors);
  RUN_TEST(test_parse_event_error_string);
  RUN_TEST(test_parse_legacy);
  RUN_TEST(test_bearer);
  RUN_TEST(test_rate_limiter);
  RUN_TEST(test_config_defaults_and_roundtrip);
  RUN_TEST(test_config_invalid_values_fall_back);
  RUN_TEST(test_token_generation);
  RUN_TEST(test_network_order_and_upsert);
  RUN_TEST(test_parse_clock);
  RUN_TEST(test_chunked_decodes_stream);
  RUN_TEST(test_chunked_byte_at_a_time_and_ext);
  RUN_TEST(test_chunked_errors);
  RUN_TEST(test_hold_to_approve);
  RUN_TEST(test_hold_released_early_or_reset);
  RUN_TEST(test_rms_level);
  RUN_TEST(test_endpointer_stops_after_silence);
  RUN_TEST(test_endpointer_no_speech_and_cap);
  RUN_TEST(test_adpcm_round_trip);
  RUN_TEST(test_adpcm_buffer_full);
  RUN_TEST(test_chat_index_touch_and_evict);
  RUN_TEST(test_chat_index_lines);
  RUN_TEST(test_ota_flow_confirm_and_decline);
  RUN_TEST(test_ota_flow_timeout_and_failure);
  RUN_TEST(test_ota_healthy_rule);
  RUN_TEST(test_runners_parse_basic);
  RUN_TEST(test_runners_skip_offline_and_invalid);
  RUN_TEST(test_runners_caps_and_truncation);
  RUN_TEST(test_runners_malformed);
  RUN_TEST(test_reply_piece_parse);
  RUN_TEST(test_reply_piece_malformed);
  RUN_TEST(test_reply_pages);
  RUN_TEST(test_config_copy_choice);
  RUN_TEST(test_keyguard_continuous_typing_never_arms);
  RUN_TEST(test_keyguard_quiet_period);
  RUN_TEST(test_keyguard_reason_editor_hands_over);
  RUN_TEST(test_keyguard_text_open_starts_locked);
  RUN_TEST(test_config_legacy_status_opt_in);
  RUN_TEST(test_config_sd_copy_has_no_secrets);
  RUN_TEST(test_hidden_bytes_block_allow);
  RUN_TEST(test_hub_remaining_not_raised);
  RUN_TEST(test_sha256_known);
  RUN_TEST(test_lan_hmac_vector);
  RUN_TEST(test_nonce_ring);
  RUN_TEST(test_ota_versions_and_message);
  return UNITY_END();
}
