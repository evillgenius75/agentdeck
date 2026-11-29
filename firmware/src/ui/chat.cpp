#include "chat.h"

#include <Arduino.h>
#include <esp_heap_caps.h>

#include "../app/state.h"
#include "../core/runners.h"
#include "../audio/audio.h"
#include "../audio/mic.h"
#include "../net/relay_client.h"
#include "../storage/chatlog.h"
#include "../storage/config_store.h"
#include "../storage/logger.h"
#include <time.h>
#include "reader.h"
#include "reason.h"
#include "ui.h"

namespace ui::chat {

static constexpr int kInputH = 30;
static constexpr size_t kMaxTranscriptChars = 12 * 1024;  // oldest messages dropped first
static constexpr uint32_t kMaxLabels = 200;               // M-4: and never more labels than this
static constexpr size_t kReplyPiece = 4096;               // M-4: a reply is shown and saved in pieces this big
static constexpr uint32_t kUserScrollHoldMs = 8000;       // don't auto-scroll right after a manual scroll

enum class Kind : uint8_t { User, Assistant, Tool, Info, Error };

static lv_obj_t *s_root, *s_log, *s_input, *s_spinner, *s_mic, *s_micIcon;
enum class Voice : uint8_t { None, Listening, Transcribing };
static Voice s_voice = Voice::None;
static void toggleVoice();
static lv_obj_t* s_current = nullptr;  // assistant label receiving text deltas
static std::function<void()> s_onExit;
static uint32_t s_userScrollMs = 0;
static bool s_needScroll = false;

// M5e chat history (FR-10.7).
static String s_reply;        // assistant text so far, saved as one line
static String s_pendingUser;  // question sent before the new conversation's id is known
static bool s_restored = false;
static lv_obj_t *s_hist, *s_histList, *s_histEmpty;
static Row s_histRows[core::kChatKeep];
static int s_histSel = 0;
static void openHistory();
static void pickHistory(int row);

// v1.1 tasks (M9): "/task" lists the server's projects in the same panel,
// then the next message (typed or spoken) starts Claude Code there.
// v1.3: with several runners online it first lists the machines.
enum class ListMode : uint8_t { History, Machines, Projects, Models };
static ListMode s_listMode = ListMode::History;
static lv_obj_t *s_histTitle, *s_histHint;
static constexpr int kMaxProjects = 16;
static char s_projNames[kMaxProjects][33];
static int s_projCount = 0;
static char s_taskProject[33] = "";       // set: the next message starts a task here
static core::Runner* s_runners = nullptr;  // v1.3: online runners from the last /task (PSRAM)
static int s_runnerCount = 0;
static int s_runner = -1;                 // runner whose projects are listed / chosen
static char s_taskRunner[33] = "";        // machine the next task runs on (display name)
static char s_taskRunnerSend[33] = "";    // what startTask sends ("" = the server, older relay)
static char s_startedRunner[33] = "";     // machine of the task in flight, for the started message
static bool s_taskOp = false;             // a task request is in flight (its errors aren't chat history)
static char s_taskIds[8][37];             // tasks started from here (session id = task id)
static int s_taskNext = 0;
static void setPlaceholder();
// v1.4 model choice: the relay's allowed list (fetched once), and whether the
// list panel is choosing the chat model or this task's model.
static char s_models[8][41];
static int s_modelCount = -1;             // -1: not fetched yet
enum class ModelFor : uint8_t { Chat, Task };
static ModelFor s_modelFor = ModelFor::Chat;
static char s_taskModelSend[41] = "";     // model for the task being described ("" = default)
static void openModels(ModelFor what);
static void finishTaskSetup();
static void beginTask();

void build(lv_obj_t* scr) {
  s_root = panel(scr);
  lv_obj_set_style_bg_color(s_root, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

  s_log = lv_obj_create(s_root);
  lv_obj_remove_style_all(s_log);
  lv_obj_set_pos(s_log, 0, 0);
  lv_obj_set_size(s_log, kW, kH - kBarH - kInputH);
  lv_obj_set_flex_flow(s_log, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_hor(s_log, 8, 0);
  lv_obj_set_style_pad_ver(s_log, 6, 0);
  lv_obj_set_style_pad_row(s_log, 6, 0);
  lv_obj_set_scroll_dir(s_log, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s_log, LV_SCROLLBAR_MODE_ACTIVE);
  onTap(s_log, [](int) {  // tap the transcript while a reply streams: stop it
    if (relay::busy()) {
      relay::cancel();
      toast("Stopping...");
    }
  });

  lv_obj_t* bar = lv_obj_create(s_root);
  lv_obj_remove_style_all(bar);
  lv_obj_set_size(bar, kW, kInputH);
  lv_obj_align(bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
  lv_obj_set_style_bg_color(bar, lv_color_hex(theme::kBar), 0);
  lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
  lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

  s_input = lv_textarea_create(bar);
  lv_textarea_set_one_line(s_input, true);
  lv_textarea_set_max_length(s_input, 1000);
  lv_textarea_set_placeholder_text(s_input, "Ask the server...");
  lv_obj_set_size(s_input, kW - 104, kInputH - 4);
  lv_obj_align(s_input, LV_ALIGN_LEFT_MID, 3, 0);
  lv_obj_set_style_text_font(s_input, &lv_font_montserrat_14, 0);
  lv_obj_set_style_bg_color(s_input, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_text_color(s_input, lv_color_hex(theme::kText), 0);
  lv_obj_set_style_border_width(s_input, 0, 0);
  lv_obj_set_style_pad_ver(s_input, 4, 0);
  lv_obj_add_state(s_input, LV_STATE_FOCUSED);

  // Task button (v1.3): same as typing /task.
  lv_obj_t* tb = lv_obj_create(bar);
  lv_obj_remove_style_all(tb);
  lv_obj_set_size(tb, 30, kInputH - 4);
  lv_obj_align(tb, LV_ALIGN_RIGHT_MID, -70, 0);
  lv_obj_set_style_radius(tb, 5, 0);
  lv_obj_set_style_bg_color(tb, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(tb, LV_OPA_COVER, 0);
  lv_obj_remove_flag(tb, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t* ti = label(tb, &lv_font_montserrat_16, theme::kMuted);
  lv_label_set_text(ti, LV_SYMBOL_PLAY);
  lv_obj_center(ti);
  onTap(tb, [](int) { beginTask(); });

  // History button (M5e): past conversations.
  lv_obj_t* hb = lv_obj_create(bar);
  lv_obj_remove_style_all(hb);
  lv_obj_set_size(hb, 30, kInputH - 4);
  lv_obj_align(hb, LV_ALIGN_RIGHT_MID, -36, 0);
  lv_obj_set_style_radius(hb, 5, 0);
  lv_obj_set_style_bg_color(hb, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(hb, LV_OPA_COVER, 0);
  lv_obj_remove_flag(hb, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t* hi = label(hb, &lv_font_montserrat_16, theme::kMuted);
  lv_label_set_text(hi, LV_SYMBOL_LIST);
  lv_obj_center(hi);
  onTap(hb, [](int) {
    if (s_voice == Voice::None) openHistory();
  });

  // Mic button (M5d): tap to start/stop a voice question.
  s_mic = lv_obj_create(bar);
  lv_obj_remove_style_all(s_mic);
  lv_obj_set_size(s_mic, 30, kInputH - 4);
  lv_obj_align(s_mic, LV_ALIGN_RIGHT_MID, -2, 0);
  lv_obj_set_style_radius(s_mic, 5, 0);
  lv_obj_set_style_bg_color(s_mic, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(s_mic, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_mic, LV_OBJ_FLAG_SCROLLABLE);
  s_micIcon = label(s_mic, &lv_font_montserrat_16, theme::kMuted);
  lv_label_set_text(s_micIcon, LV_SYMBOL_AUDIO);
  lv_obj_center(s_micIcon);
  onTap(s_mic, [](int) { toggleVoice(); });

  s_spinner = lv_spinner_create(bar);
  lv_obj_set_size(s_spinner, 22, 22);
  // Busy indicator at the right end of the input line (the three buttons
  // use the bar's right edge).
  lv_obj_align(s_spinner, LV_ALIGN_RIGHT_MID, -108, 0);
  lv_obj_set_style_arc_width(s_spinner, 3, LV_PART_MAIN);
  lv_obj_set_style_arc_width(s_spinner, 3, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(s_spinner, lv_color_hex(0x30363D), LV_PART_MAIN);
  lv_obj_set_style_arc_color(s_spinner, lv_color_hex(theme::kBlue), LV_PART_INDICATOR);
  lv_obj_add_flag(s_spinner, LV_OBJ_FLAG_HIDDEN);

  // History list (M5e): covers the chat area, newest first.
  s_hist = lv_obj_create(s_root);
  lv_obj_remove_style_all(s_hist);
  lv_obj_set_size(s_hist, kW, kH - kBarH);
  lv_obj_set_style_bg_color(s_hist, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_hist, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_hist, LV_OBJ_FLAG_SCROLLABLE);
  s_histTitle = label(s_hist, &lv_font_montserrat_16, theme::kText);
  lv_label_set_text(s_histTitle, LV_SYMBOL_LIST " Past conversations");
  lv_obj_set_pos(s_histTitle, 10, 6);
  s_histHint = label(s_hist, &lv_font_montserrat_12, theme::kMuted);
  lv_label_set_text(s_histHint, "Press/tap: continue   Backspace: back");
  lv_obj_align(s_histHint, LV_ALIGN_BOTTOM_LEFT, 10, -4);
  s_histList = lv_obj_create(s_hist);
  lv_obj_remove_style_all(s_histList);
  lv_obj_set_pos(s_histList, 0, 30);
  lv_obj_set_size(s_histList, kW, kH - kBarH - 30 - 20);
  lv_obj_set_flex_flow(s_histList, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_hor(s_histList, 8, 0);
  lv_obj_set_style_pad_row(s_histList, 4, 0);
  lv_obj_set_scroll_dir(s_histList, LV_DIR_VER);
  for (int i = 0; i < (int)core::kChatKeep; i++) {
    s_histRows[i] = makeRow(s_histList, 28);
    lv_obj_set_width(s_histRows[i].left, kW - 40);
    lv_label_set_long_mode(s_histRows[i].left, LV_LABEL_LONG_DOT);
    onTap(s_histRows[i].root, [](int row) { pickHistory(row); }, i);
  }
  s_histEmpty = label(s_hist, &lv_font_montserrat_14, theme::kMuted);
  lv_obj_align(s_histEmpty, LV_ALIGN_CENTER, 0, 0);
  lv_obj_add_flag(s_hist, LV_OBJ_FLAG_HIDDEN);

  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

// M-4: a running count of the transcript's characters (re-summing every label
// on each streamed piece was O(n^2)).
static size_t s_chars = 0;

static void trim() {
  while (lv_obj_get_child_count(s_log) > 1 &&
         (s_chars > kMaxTranscriptChars || lv_obj_get_child_count(s_log) > kMaxLabels)) {
    lv_obj_t* oldest = lv_obj_get_child(s_log, 0);
    if (oldest == s_current) break;
    size_t n = strlen(lv_label_get_text(oldest));
    s_chars = s_chars > n ? s_chars - n : 0;
    lv_obj_delete(oldest);
  }
}

static void clearLog() {
  lv_obj_clean(s_log);
  s_chars = 0;
  s_current = nullptr;
}

static lv_obj_t* addMessage(Kind k, const char* text) {
  uint32_t color = k == Kind::User        ? theme::kBlue
                   : k == Kind::Assistant ? theme::kText
                   : k == Kind::Tool      ? theme::kMuted
                   : k == Kind::Info      ? theme::kAmber
                                          : theme::kRed;
  const lv_font_t* font = (k == Kind::Tool || k == Kind::Info) ? &lv_font_montserrat_12 : &lv_font_montserrat_14;
  lv_obj_t* l = wrapLabel(s_log, font, color);
  lv_label_set_text(l, text ? text : "");
  s_chars += text ? strlen(text) : 0;
  trim();
  s_needScroll = true;
  return l;
}

static void setBusy(bool busy) { show(s_spinner, busy); }

// ---- history (M5e) -----------------------------------------------------------
static void saveReply() {
  if (s_reply.isEmpty()) return;
  char conv[core::kChatIdLen];
  relay::conversation(conv, sizeof(conv));
  chatlog::append(conv, core::ChatKind::Assistant, s_reply.c_str());
  s_reply = "";
}

static void saveLine(core::ChatKind k, const char* text) {
  char conv[core::kChatIdLen];
  relay::conversation(conv, sizeof(conv));
  chatlog::append(conv, k, text);
}

static void showSaved(core::ChatKind k, const char* text) {
  if (k == core::ChatKind::Tool) {
    char buf[220];
    snprintf(buf, sizeof(buf), LV_SYMBOL_RIGHT " %s", text);
    addMessage(Kind::Tool, buf);
  } else {
    addMessage(k == core::ChatKind::User ? Kind::User : k == core::ChatKind::Assistant ? Kind::Assistant : Kind::Error,
               text);
  }
}

static void whenText(uint32_t t, char* out, size_t cap) {
  if (!t) {
    snprintf(out, cap, "-");
    return;
  }
  time_t tt = t;
  struct tm lt;
  localtime_r(&tt, &lt);
  strftime(out, cap, "%b %d %H:%M", &lt);
}

// Show a saved conversation and make the next question continue it.
static void loadConversation(const core::ChatEntry& e, const char* note) {
  clearLog();
  s_reply = "";
  s_pendingUser = "";
  relay::setConversation(e.id);
  chatlog::load(e.id, showSaved);
  char when[24], buf[96];
  whenText(e.t, when, sizeof(when));
  snprintf(buf, sizeof(buf), note, when);
  addMessage(Kind::Info, buf);
  s_userScrollMs = 0;
  s_needScroll = true;
}

static bool historyOpen() { return s_hist && visible(s_hist); }

static void renderMachines() {
  if (s_histSel >= s_runnerCount) s_histSel = s_runnerCount - 1;
  if (s_histSel < 0) s_histSel = 0;
  char buf[64];
  for (int i = 0; i < (int)core::kChatKeep; i++) {
    bool used = i < s_runnerCount;
    show(s_histRows[i].root, used);
    if (!used) continue;
    const core::Runner& r = s_runners[i];
    snprintf(buf, sizeof(buf), "%s (%u project%s)", r.name, (unsigned)r.projectCount, r.projectCount == 1 ? "" : "s");
    setText(s_histRows[i].left, buf);
    selectRow(s_histRows[i], i == s_histSel);
  }
  show(s_histEmpty, s_runnerCount == 0);
  lv_label_set_text(s_histEmpty, "No machines online.\nStart the AgentDeck runner on a computer.");
}

static void renderProjects() {
  if (s_histSel >= s_projCount) s_histSel = s_projCount - 1;
  if (s_histSel < 0) s_histSel = 0;
  for (int i = 0; i < (int)core::kChatKeep; i++) {
    bool used = i < s_projCount;
    show(s_histRows[i].root, used);
    if (!used) continue;
    setText(s_histRows[i].left, s_projNames[i]);
    selectRow(s_histRows[i], i == s_histSel);
  }
  show(s_histEmpty, s_projCount == 0);
  bool legacy = s_runner >= 0 && s_runner < s_runnerCount && s_runners[s_runner].legacy;
  if (legacy || s_runner < 0) {
    lv_label_set_text(s_histEmpty, "No projects on the server.\nThere: agentdeck_relay.py add-project");
  } else {
    char buf[96];
    snprintf(buf, sizeof(buf), "No projects on %s.", s_runners[s_runner].name);
    lv_label_set_text(s_histEmpty, buf);
  }
}

static const char* currentModel() {
  return s_modelFor == ModelFor::Chat ? app::config().chatModel : app::config().taskModel;
}

static void renderModels() {
  int n = s_modelCount + 1;  // row 0 = Default
  if (s_histSel >= n) s_histSel = n - 1;
  if (s_histSel < 0) s_histSel = 0;
  char buf[64];
  const char* cur = currentModel();
  for (int i = 0; i < (int)core::kChatKeep; i++) {
    bool used = i < n;
    show(s_histRows[i].root, used);
    if (!used) continue;
    const char* name = i == 0 ? "Default" : s_models[i - 1];
    bool chosen = i == 0 ? !cur[0] : !strcmp(cur, s_models[i - 1]);
    snprintf(buf, sizeof(buf), "%s%s%s", chosen ? LV_SYMBOL_OK " " : "   ", name,
             i == 0 ? "   (the computer's own setting)" : "");
    setText(s_histRows[i].left, buf);
    selectRow(s_histRows[i], i == s_histSel);
  }
  show(s_histEmpty, false);
}

static void renderHistory() {
  if (s_listMode == ListMode::Models) {
    renderModels();
    return;
  }
  if (s_listMode == ListMode::Projects) {
    renderProjects();
    return;
  }
  if (s_listMode == ListMode::Machines) {
    renderMachines();
    return;
  }
  const auto& ix = chatlog::index();
  size_t n = ix.size();
  if (s_histSel >= (int)n) s_histSel = (int)n - 1;
  if (s_histSel < 0) s_histSel = 0;
  char when[24], buf[128];
  for (size_t i = 0; i < core::kChatKeep; i++) {
    bool used = i < n;
    show(s_histRows[i].root, used);
    if (!used) continue;
    const core::ChatEntry& e = ix.at(n - 1 - i);  // newest first
    whenText(e.t, when, sizeof(when));
    snprintf(buf, sizeof(buf), "%s   %s", when, e.q[0] ? e.q : "(no question)");
    setText(s_histRows[i].left, buf);
    selectRow(s_histRows[i], (int)i == s_histSel);
  }
  show(s_histEmpty, n == 0);
  lv_label_set_text(s_histEmpty, chatlog::available() ? "No saved conversations yet." : "No SD card: history is off.");
}

static void openHistory() {
  chatlog::flush();
  s_listMode = ListMode::History;
  lv_label_set_text(s_histTitle, LV_SYMBOL_LIST " Past conversations");
  lv_label_set_text(s_histHint, "Press/tap: continue   Backspace: back");
  s_histSel = 0;
  renderHistory();
  show(s_hist, true);
  lv_obj_scroll_to_y(s_histList, 0, LV_ANIM_OFF);
}

static void showList(ListMode mode, const char* title, const char* hint) {
  s_listMode = mode;
  lv_label_set_text(s_histTitle, title);
  lv_label_set_text(s_histHint, hint);
  s_histSel = 0;
  renderHistory();
  show(s_hist, true);
  lv_obj_scroll_to_y(s_histList, 0, LV_ANIM_OFF);
}

static void openMachines() {
  s_runner = -1;
  showList(ListMode::Machines, LV_SYMBOL_PLAY " New task: pick a machine", "Press/tap: choose   Backspace: cancel");
}

// List one runner's projects (v1.3; a single runner skips the machine list).
static void openProjects(int runner) {
  if (runner < 0 || runner >= s_runnerCount) return;
  s_runner = runner;
  const core::Runner& r = s_runners[runner];
  s_projCount = 0;
  for (int i = 0; i < r.projectCount && s_projCount < kMaxProjects; i++)
    snprintf(s_projNames[s_projCount++], sizeof(s_projNames[0]), "%s", r.projects[i]);
  char title[80];
  if (r.legacy) snprintf(title, sizeof(title), LV_SYMBOL_PLAY " New task: pick a project");
  else snprintf(title, sizeof(title), LV_SYMBOL_PLAY " New task on %s", r.name);
  showList(ListMode::Projects, title,
           s_runnerCount > 1 ? "Press/tap: choose   Backspace: machines" : "Press/tap: choose   Backspace: cancel");
}

static void onRunners(const char* json) {
  if (!s_runners) {
    s_runners = (core::Runner*)heap_caps_malloc(sizeof(core::Runner) * core::kMaxRunners,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_runners) s_runners = (core::Runner*)malloc(sizeof(core::Runner) * core::kMaxRunners);
    if (!s_runners) {
      addMessage(Kind::Error, "Out of memory listing machines.");
      return;
    }
  }
  s_runnerCount = json ? (int)core::parseRunners(json, strlen(json), s_runners, core::kMaxRunners) : 0;
  if (s_runnerCount == 1) openProjects(0);
  else openMachines();  // several, or none (shows "No machines online")
}

static void chooseProject(int row) {
  if (row < 0 || row >= s_projCount || s_runner < 0 || s_runner >= s_runnerCount) return;
  const core::Runner& r = s_runners[s_runner];
  snprintf(s_taskProject, sizeof(s_taskProject), "%s", s_projNames[row]);
  snprintf(s_taskRunner, sizeof(s_taskRunner), "%s", r.name);
  snprintf(s_taskRunnerSend, sizeof(s_taskRunnerSend), "%s", r.legacy ? "" : r.name);
  openModels(ModelFor::Task);  // v1.4: then pick the model (last one highlighted)
}

// The model list for chat (/model) or for the task being set up. Fetches the
// relay's list the first time; an older relay without models skips the step.
static void openModels(ModelFor what) {
  s_modelFor = what;
  if (s_modelCount < 0) {
    if (relay::busy() || !relay::listModels()) {
      if (what == ModelFor::Task) finishTaskSetup();
      else toast("Chat server busy; try again in a moment");
      return;
    }
    show(s_hist, false);
    s_taskOp = true;
    setBusy(true);
    return;  // continues in poll() when the Models event arrives
  }
  if (s_modelCount == 0) {  // the relay offers no choice
    if (what == ModelFor::Task) finishTaskSetup();
    else addMessage(Kind::Info, "This chat server doesn't offer a model choice.");
    return;
  }
  char title[112];
  if (what == ModelFor::Task) snprintf(title, sizeof(title), LV_SYMBOL_PLAY " Model for %s on %s", s_taskProject, s_taskRunner);
  else snprintf(title, sizeof(title), LV_SYMBOL_SETTINGS " Model for chat");
  showList(ListMode::Models, title, what == ModelFor::Task ? "Press/tap: choose   Backspace: projects" : "Press/tap: choose   Backspace: back");
  // Highlight the current choice so one Enter keeps it.
  const char* cur = currentModel();
  for (int i = 0; i < s_modelCount; i++)
    if (!strcmp(cur, s_models[i])) s_histSel = i + 1;
  renderHistory();
}

static void chooseModel(int row) {
  if (row < 0 || row > s_modelCount) return;
  const char* m = row == 0 ? "" : s_models[row - 1];
  auto& cfg = app::config();
  if (s_modelFor == ModelFor::Chat) {
    snprintf(cfg.chatModel, sizeof(cfg.chatModel), "%s", m);
    config_store::save(cfg);
    show(s_hist, false);
    char buf[96];
    snprintf(buf, sizeof(buf), "Chat now uses %s.", m[0] ? m : "the default model");
    addMessage(Kind::Info, buf);
    setPlaceholder();
    return;
  }
  snprintf(cfg.taskModel, sizeof(cfg.taskModel), "%s", m);
  config_store::save(cfg);
  finishTaskSetup();
}

static void finishTaskSetup() {
  show(s_hist, false);
  snprintf(s_taskModelSend, sizeof(s_taskModelSend), "%s", s_modelCount > 0 ? app::config().taskModel : "");
  char buf[300];
  snprintf(buf, sizeof(buf),
           "New task on %s in %s (%s). Type or speak what Claude should do, then Enter. Anything it wants to "
           "change asks you here first. Backspace on empty cancels.",
           s_taskRunner, s_taskProject, s_taskModelSend[0] ? s_taskModelSend : "default model");
  addMessage(Kind::Info, buf);
  setPlaceholder();
}

bool isTask(const char* sessionId) {
  for (auto& t : s_taskIds)
    if (t[0] && !strcmp(t, sessionId)) return true;
  return false;
}

bool stopTask(const char* sessionId) {
  if (!isTask(sessionId)) return false;
  if (relay::busy()) {
    toast("Chat server busy; try again in a moment");
    return false;
  }
  if (!relay::stopTask(sessionId)) return false;
  s_taskOp = true;
  return true;
}

static void pickHistory(int row) {
  if (s_listMode == ListMode::Models) {
    chooseModel(row);
    return;
  }
  if (s_listMode == ListMode::Projects) {
    chooseProject(row);
    return;
  }
  if (s_listMode == ListMode::Machines) {
    openProjects(row);
    return;
  }
  const auto& ix = chatlog::index();
  if (row < 0 || row >= (int)ix.size()) return;
  if (relay::busy()) {
    toast("Still answering; press the ball to stop");
    return;
  }
  core::ChatEntry e = ix.at(ix.size() - 1 - row);
  show(s_hist, false);
  loadConversation(e, "Conversation from %s. Ask to continue it; /new starts a fresh one.");
}

static void showHelp() {
  const char* url = app::config().relayUrl;
  if (!url[0]) {
    addMessage(Kind::Info, "No chat server set. Settings > Chat server, or send it over USB.");
    return;
  }
  char buf[400];
  snprintf(buf, sizeof(buf),
           "Ask %s anything.\nEnter: send   Enter on empty / mic: speak\nBackspace on empty: back   Ball press: stop\n/new: new conversation   /model: choose the model\n/task or the play button: start work in a project",
           url);
  addMessage(Kind::Info, buf);
}

void open(std::function<void()> onExit) {
  s_onExit = std::move(onExit);
  show(s_root, true);
  if (!s_restored) {  // first open since boot: continue the last saved conversation
    s_restored = true;
    const core::ChatEntry* last = chatlog::index().newest();
    if (last && lv_obj_get_child_count(s_log) == 0 && !relay::hasConversation() && !relay::busy()) {
      core::ChatEntry e = *last;
      loadConversation(e, "Continuing your conversation from %s. /new starts a fresh one, /history lists others.");
    }
  }
  if (lv_obj_get_child_count(s_log) == 0) showHelp();
  setBusy(relay::busy());
  s_needScroll = true;
}

bool active() { return s_root && visible(s_root); }

static void leave() {
  cancelVoice();
  show(s_hist, false);
  show(s_root, false);
  auto cb = std::move(s_onExit);
  s_onExit = nullptr;
  if (cb) cb();
}

static void setVoice(Voice v) {
  s_voice = v;
  uint32_t col = v == Voice::Listening ? theme::kRed : v == Voice::Transcribing ? theme::kAmber : theme::kMuted;
  lv_obj_set_style_text_color(s_micIcon, lv_color_hex(col), 0);
  if (v == Voice::None) setPlaceholder();
  if (v == Voice::Transcribing) lv_textarea_set_placeholder_text(s_input, "Transcribing...");
  setBusy(v == Voice::Transcribing || relay::busy());
}

static void setPlaceholder() {
  static char buf[80];
  if (s_taskProject[0])
    snprintf(buf, sizeof(buf), "Describe the task (%s); Enter starts it", s_taskModelSend[0] ? s_taskModelSend : "default");
  else if (app::config().chatModel[0])
    snprintf(buf, sizeof(buf), "Ask the server (%s)...", app::config().chatModel);
  else
    snprintf(buf, sizeof(buf), "Ask the server...");
  lv_textarea_set_placeholder_text(s_input, buf);
}

static void startVoice() {
  if (!audio::mic::present()) {
    toast("No microphone found");
    return;
  }
  if (!relay::configured()) {
    showHelp();
    return;
  }
  if (relay::busy()) {
    toast("Still answering; press the ball to stop");
    return;
  }
  if (!audio::mic::start()) {
    toast("Couldn't start the microphone");
    return;
  }
  audio::tone(1200, 60, 40);
  setVoice(Voice::Listening);
}

// Recording finished (you, silence, or the 30 s cap): upload it.
static void finishVoice() {
  audio::tone(800, 60, 40);
  size_t n = audio::mic::sampleCount();
  if (!audio::mic::heardSpeech() || n < 16000 / 3) {
    audio::mic::release();
    setVoice(Voice::None);
    addMessage(Kind::Info, "Didn't hear anything.");
    return;
  }
  if (!relay::transcribe(audio::mic::data(), audio::mic::bytes())) {
    audio::mic::release();
    setVoice(Voice::None);
    addMessage(Kind::Error, "Couldn't send the recording.");
    return;
  }
  setVoice(Voice::Transcribing);
}

static void toggleVoice() {
  if (s_voice == Voice::Listening) audio::mic::stop();
  else if (s_voice == Voice::None) startVoice();
}

void cancelVoice() {
  if (s_voice != Voice::Listening) return;
  audio::mic::discard();  // freed once the recording task has stopped (no busy-wait)
  setVoice(Voice::None);
  logger::printf("[voice] recording cancelled");
}

// "/task" or the task button: ask the relay which machines and projects exist.
static void beginTask() {
  if (s_voice != Voice::None) return;
  if (!relay::configured()) {
    showHelp();
    return;
  }
  if (relay::busy() || !relay::listRunners()) {
    toast("Still answering; press the ball to stop");
    return;
  }
  s_taskOp = true;
  lv_textarea_set_text(s_input, "");
  setBusy(true);
}

static void sendInput() {
  const char* text = lv_textarea_get_text(s_input);
  if (!text[0]) return;
  if (!strcmp(text, "/task")) {
    beginTask();
    return;
  }
  if (!strcmp(text, "/model")) {  // v1.4: choose the chat model
    lv_textarea_set_text(s_input, "");
    openModels(ModelFor::Chat);
    return;
  }
  if (s_taskProject[0]) {  // v1.1: this message starts a task
    if (relay::busy()) {
      toast("Still answering; press the ball to stop");
      return;
    }
    if (!relay::startTask(s_taskRunnerSend, s_taskProject, text, s_taskModelSend)) {
      addMessage(Kind::Error, "Couldn't send the task.");
      return;
    }
    char buf[340];
    snprintf(buf, sizeof(buf), LV_SYMBOL_PLAY " [%s: %s] %s", s_taskRunner, s_taskProject, text);
    addMessage(Kind::User, buf);
    s_taskOp = true;
    snprintf(s_startedRunner, sizeof(s_startedRunner), "%s", s_taskRunner);
    s_taskProject[0] = 0;
    s_taskRunner[0] = 0;
    s_taskRunnerSend[0] = 0;
    setPlaceholder();
    lv_textarea_set_text(s_input, "");
    setBusy(true);
    return;
  }
  if (!strcmp(text, "/history")) {
    lv_textarea_set_text(s_input, "");
    openHistory();
    return;
  }
  if (!strcmp(text, "/new")) {
    saveReply();
    s_pendingUser = "";
    relay::newConversation();
    clearLog();
    addMessage(Kind::Info, "New conversation.");
    lv_textarea_set_text(s_input, "");
    return;
  }
  if (!relay::configured()) {
    showHelp();
    return;
  }
  if (relay::busy()) {
    toast("Still answering; press the ball to stop");
    return;
  }
  if (!relay::send(text)) {
    addMessage(Kind::Error, "Couldn't send the message.");
    return;
  }
  addMessage(Kind::User, text);
  {  // history: a known conversation is saved now; a new one once its id arrives
    char conv[core::kChatIdLen];
    relay::conversation(conv, sizeof(conv));
    if (conv[0]) {
      chatlog::touch(conv, text);
      chatlog::append(conv, core::ChatKind::User, text);
    } else {
      s_pendingUser = text;
    }
  }
  s_current = nullptr;
  lv_textarea_set_text(s_input, "");
  setBusy(true);
  s_userScrollMs = 0;
}

void input(int key, const Nav& nav, uint32_t now) {
  if (historyOpen()) {
    int n = s_listMode == ListMode::Projects   ? s_projCount
            : s_listMode == ListMode::Machines ? s_runnerCount
            : s_listMode == ListMode::Models   ? s_modelCount + 1
                                               : (int)chatlog::index().size();
    if (nav.steps && n) {
      s_histSel += nav.steps;
      renderHistory();
      lv_obj_scroll_to_view(s_histRows[s_histSel].root, LV_ANIM_ON);
    }
    if (nav.press || key == '\r' || key == '\n') pickHistory(s_histSel);
    else if (key == 0x08 || nav.horiz < 0) {
      if (s_listMode == ListMode::Models && s_modelFor == ModelFor::Task) openProjects(s_runner);  // back to projects
      else if (s_listMode == ListMode::Projects && s_runnerCount > 1) openMachines();  // back to the machines
      else show(s_hist, false);
    }
    return;
  }
  if (nav.steps) {
    lv_obj_scroll_by_bounded(s_log, 0, -nav.steps * 30, LV_ANIM_ON);
    s_userScrollMs = now ? now : 1;
  }
  if (nav.press && relay::busy()) {
    relay::cancel();
    toast("Stopping...");
  }
  if (nav.horiz < 0 && !lv_textarea_get_text(s_input)[0]) {
    leave();
    return;
  }
  if (key <= 0) return;
  if (s_voice == Voice::Listening) {  // Enter stops (and sends), Backspace discards
    if (key == '\r' || key == '\n') audio::mic::stop();
    else if (key == 0x08) cancelVoice();
    return;
  }
  if (s_voice == Voice::Transcribing) return;
  if ((key == '\r' || key == '\n') && !lv_textarea_get_text(s_input)[0]) {
    startVoice();
  } else if (key == '\r' || key == '\n') {
    sendInput();
  } else if (key == 0x08) {
    if (lv_textarea_get_text(s_input)[0]) lv_textarea_delete_char(s_input);
    else if (s_taskProject[0]) {  // cancel the task being described
      s_taskProject[0] = 0;
      s_taskRunner[0] = 0;
      s_taskRunnerSend[0] = 0;
      setPlaceholder();
      addMessage(Kind::Info, "Task cancelled.");
    } else leave();
  } else if (key >= 0x20 && key < 0x7f) {
    lv_textarea_add_char(s_input, (uint32_t)key);
  }
}

void poll(uint32_t now) {
  relay::Event e;
  int handled = 0;
  while (handled < 16 && relay::poll(&e)) {  // bounded so a burst can't starve the UI loop
    handled++;
    switch (e.kind) {
      case relay::EventKind::Start:
        if (e.text && !s_pendingUser.isEmpty()) {  // a new conversation got its id
          chatlog::touch(e.text, s_pendingUser.c_str());
          chatlog::append(e.text, core::ChatKind::User, s_pendingUser.c_str());
          s_pendingUser = "";
        }
        break;
      case relay::EventKind::Text:
        if (e.text && e.text[0]) {
          // M-4: a long reply continues in a new label every 4 KB, so trim()
          // can drop its start, and is saved to history in 4 KB pieces.
          if (s_current && strlen(lv_label_get_text(s_current)) >= kReplyPiece) s_current = nullptr;
          if (!s_current) s_current = addMessage(Kind::Assistant, "");
          lv_label_ins_text(s_current, LV_LABEL_POS_LAST, e.text);
          s_chars += strlen(e.text);
          s_reply += e.text;
          if (s_reply.length() >= kReplyPiece) saveReply();
          trim();
          s_needScroll = true;
        }
        break;
      case relay::EventKind::Tool: {
        char buf[220];
        snprintf(buf, sizeof(buf), LV_SYMBOL_RIGHT " %s", e.text ? e.text : "");
        addMessage(Kind::Tool, buf);
        s_current = nullptr;  // text after a tool call starts a new paragraph
        saveReply();
        saveLine(core::ChatKind::Tool, e.text ? e.text : "");
        break;
      }
      case relay::EventKind::Done:
        s_current = nullptr;
        saveReply();
        chatlog::flush();
        setBusy(false);
        if (!active()) toast(LV_SYMBOL_OK " Chat reply ready (press T)");
        break;
      case relay::EventKind::Error: {
        if (reason::ownsTranscript()) {  // the deny-reason panel's recording
          reason::onTranscript(false, nullptr);
          break;
        }
        if (reason::ownsOrphan()) {  // a closed panel's transcription ended
          reason::onOrphanDone();
          break;
        }
        if (reader::waiting()) {  // v1.4.2: fetching a task's reply
          reader::onError(e.text);
          break;
        }
        bool wasVoice = s_voice != Voice::None || s_taskOp;
        s_taskOp = false;
        s_current = nullptr;
        if (s_voice == Voice::Transcribing) {
          audio::mic::release();
          setVoice(Voice::None);
        }
        setBusy(false);
        addMessage(Kind::Error, e.text ? e.text : "error");
        if (!wasVoice && s_pendingUser.isEmpty()) {  // chat (not transcription) errors go in the history
          saveReply();
          saveLine(core::ChatKind::Error, e.text ? e.text : "error");
        }
        s_pendingUser = "";
        break;
      }
      case relay::EventKind::Projects:  // only from listProjects(), which the UI no longer calls (v1.3)
        s_taskOp = false;
        setBusy(false);
        break;
      case relay::EventKind::Runners:
        s_taskOp = false;
        setBusy(false);
        onRunners(e.text);
        break;
      case relay::EventKind::Models: {  // v1.4
        s_taskOp = false;
        setBusy(false);
        s_modelCount = 0;
        const char* t = e.text ? e.text : "";
        while (*t && s_modelCount < 8) {
          size_t n = strcspn(t, "\n");
          snprintf(s_models[s_modelCount++], sizeof(s_models[0]), "%.*s", (int)n, t);
          t += n + (t[n] == '\n');
        }
        openModels(s_modelFor);
        break;
      }
      case relay::EventKind::TaskStarted: {
        s_taskOp = false;
        setBusy(false);
        // "<id>\t<project>\t<runner>" (runner "" from an older relay)
        const char* t = e.text ? e.text : "";
        const char* tab = strchr(t, '\t');
        if (tab && tab - t == 36) {
          snprintf(s_taskIds[s_taskNext], sizeof(s_taskIds[0]), "%.36s", t);
          s_taskNext = (s_taskNext + 1) % 8;
        }
        const char* proj = tab ? tab + 1 : "";
        const char* tab2 = strchr(proj, '\t');
        int projLen = tab2 ? (int)(tab2 - proj) : (int)strlen(proj);
        const char* runner = tab2 && tab2[1] ? tab2 + 1 : s_startedRunner;
        char buf[200];
        if (!projLen) {
          proj = "the project";
          projLen = (int)strlen(proj);
        }
        if (runner[0])
          snprintf(buf, sizeof(buf),
                   "Task started on %s in %.*s. It shows as a card on Home; open it and press K to stop it.", runner,
                   projLen, proj);
        else
          snprintf(buf, sizeof(buf), "Task started in %.*s. It shows as a card on Home; open it and press K to stop it.",
                   projLen, proj);
        addMessage(Kind::Info, buf);
        if (!active()) toast(LV_SYMBOL_PLAY " Task started");
        break;
      }
      case relay::EventKind::TaskReply:
        reader::onPiece(e.text);
        break;
      case relay::EventKind::TaskStopped:
        s_taskOp = false;
        setBusy(false);
        toast(LV_SYMBOL_STOP " Task stopped");
        break;
      case relay::EventKind::Transcript:
        if (reason::ownsTranscript()) {
          reason::onTranscript(true, e.text);
          break;
        }
        if (reason::ownsOrphan()) {
          reason::onOrphanDone();
          break;
        }
        audio::mic::release();
        setVoice(Voice::None);
        if (e.text && e.text[0]) {
          lv_textarea_set_text(s_input, e.text);  // check it, then Enter sends
          if (!active()) toast(LV_SYMBOL_AUDIO " Transcript ready (press T)");
        } else {
          addMessage(Kind::Info, "Didn't catch that.");
        }
        break;
    }
    relay::freeEvent(e);
  }
  audio::mic::poll();
  if (s_voice == Voice::Listening) {
    if (audio::mic::state() == audio::mic::State::Stopped) {
      finishVoice();
    } else {
      static char buf[48];
      int bars = audio::mic::level() / 400;
      if (bars > 10) bars = 10;
      snprintf(buf, sizeof(buf), "Listening... %lus  %.*s", (unsigned long)(audio::mic::elapsedMs() / 1000), bars,
               "||||||||||");
      lv_textarea_set_placeholder_text(s_input, buf);
    }
  }
  if (!relay::busy() && s_voice != Voice::Transcribing && visible(s_spinner)) setBusy(false);
  if (s_needScroll && active() && (!s_userScrollMs || now - s_userScrollMs > kUserScrollHoldMs)) {
    s_needScroll = false;
    lv_obj_update_layout(s_log);
    int32_t below = lv_obj_get_scroll_bottom(s_log);
    if (below > 0) lv_obj_scroll_by(s_log, 0, -below, LV_ANIM_OFF);
  }
}

}  // namespace ui::chat
