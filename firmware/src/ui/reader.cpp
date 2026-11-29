#include "reader.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <string.h>

#include "../core/taskreply.h"
#include "../net/relay_client.h"
#include "../storage/chatlog.h"

namespace ui::reader {

static lv_obj_t *s_root, *s_title, *s_body, *s_text, *s_footer;
static std::function<void()> s_onExit;
static char s_id[37] = "";
static char s_head[300] = "";       // "project on runner: prompt" (fits every field)
static char* s_buf = nullptr;       // whole reply so far (PSRAM), NUL-terminated
static size_t s_len = 0;
static uint32_t s_total = 0;        // bytes the relay says there are (0 = unknown yet)
static bool s_waiting = false;      // a piece is in flight
static bool s_complete = false;
static size_t s_pageStart = 0;      // byte offset of the page shown
static char* s_page = nullptr;      // copy of the page shown (labels need a NUL)

static bool ensureBuf() {
  if (!s_buf) s_buf = (char*)heap_caps_malloc(core::kReplyMaxBytes + 1, MALLOC_CAP_SPIRAM);
  if (!s_page) s_page = (char*)heap_caps_malloc(core::kReplyPageBytes + 1, MALLOC_CAP_SPIRAM);
  return s_buf && s_page;
}

void build(lv_obj_t* scr) {
  s_root = panel(scr);
  lv_obj_set_style_bg_color(s_root, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
  s_title = label(s_root, &lv_font_montserrat_12, theme::kAmber);
  lv_obj_set_pos(s_title, 8, 3);
  lv_obj_set_width(s_title, kW - 16);
  lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);
  s_body = lv_obj_create(s_root);
  lv_obj_remove_style_all(s_body);
  lv_obj_set_pos(s_body, 0, 20);
  lv_obj_set_size(s_body, kW, kH - kBarH - 20 - 18);
  lv_obj_set_style_pad_hor(s_body, 8, 0);
  lv_obj_set_scroll_dir(s_body, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s_body, LV_SCROLLBAR_MODE_ACTIVE);
  s_text = wrapLabel(s_body, &lv_font_montserrat_14, theme::kText);
  s_footer = label(s_root, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_align(s_footer, LV_ALIGN_BOTTOM_LEFT, 8, -2);
  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

bool active() { return s_root && visible(s_root); }
bool waiting() { return s_waiting; }

static size_t pageIndex() {
  size_t n = 0, at = 0;
  while (at < s_pageStart) {
    at = core::replyPageEnd(s_buf, s_len, at, core::kReplyPageBytes);
    n++;
  }
  return n;
}

static void showPage(size_t start) {
  s_pageStart = start;
  size_t end = core::replyPageEnd(s_buf, s_len, start, core::kReplyPageBytes);
  memcpy(s_page, s_buf + start, end - start);
  s_page[end - start] = 0;
  lv_label_set_text(s_text, s_page);
  lv_obj_scroll_to_y(s_body, 0, LV_ANIM_OFF);
  char foot[96];
  size_t pages = core::replyPageCount(s_buf, s_len, core::kReplyPageBytes);
  if (!s_complete)
    snprintf(foot, sizeof(foot), "Page %u of %u+  loading %lu of %lu KB...", (unsigned)pageIndex() + 1,
             (unsigned)pages, (unsigned long)(s_len / 1024), (unsigned long)((s_total + 1023) / 1024));
  else
    snprintf(foot, sizeof(foot), "Page %u of %u   N: next  P: prev  Bksp: back", (unsigned)pageIndex() + 1,
             (unsigned)pages);
  setText(s_footer, foot);
}

static void message(const char* text) {
  lv_label_set_text(s_text, text);
  setText(s_footer, "Backspace: back");
}

static void request(uint32_t offset) {
  if (relay::taskReply(s_id, offset)) {
    s_waiting = true;
  } else {
    s_waiting = false;
    if (!s_len) message(relay::configured() ? "The chat server is busy. Try again in a moment."
                                            : "No chat server is set up (Settings > Relay).");
  }
}

void open(const char* id, const char* title, std::function<void()> onExit) {
  s_onExit = std::move(onExit);
  show(s_root, true);
  snprintf(s_id, sizeof(s_id), "%s", id ? id : "");
  snprintf(s_head, sizeof(s_head), "%s", title ? title : "");
  setText(s_title, s_head);
  s_len = 0;
  s_total = 0;
  s_complete = false;
  bool stale = s_waiting;  // a piece of another reply is still on its way
  if (!ensureBuf()) {
    message("Not enough memory to show the reply.");
    return;
  }
  s_buf[0] = 0;
  long n = chatlog::loadReply(s_id, s_head, sizeof(s_head), s_buf, core::kReplyMaxBytes + 1);
  if (n >= 0) {  // saved earlier: no network needed
    s_len = (size_t)n;
    s_total = (uint32_t)n;
    s_complete = true;
    setText(s_title, s_head);
    showPage(0);
    return;
  }
  message("Loading the reply...");
  if (!stale) request(0);  // else onPiece() asks once the stale piece lands
}

static void close() {
  show(s_root, false);
  auto cb = std::move(s_onExit);
  s_onExit = nullptr;
  if (cb) cb();
}

void onPiece(const char* json) {
  s_waiting = false;
  if (!s_buf || !s_id[0] || s_complete) return;
  if (!json || !json[0]) {
    message("No stored reply for this task. The relay keeps the last 10 tasks' replies, until it restarts.");
    return;
  }
  core::ReplyPiece m;
  size_t room = core::kReplyMaxBytes - s_len;
  size_t n = 0;
  bool ok = core::parseReplyPiece(json, strlen(json), m, s_buf + s_len, room + 1, n);
  s_buf[s_len + (ok ? n : 0)] = 0;
  if (ok && strcmp(m.id, s_id) != 0) {  // a late piece of a reply opened before this one
    s_buf[s_len] = 0;
    if (!s_len && !s_complete) request(0);
    return;
  }
  if (!ok || m.offset != s_len) {
    s_buf[s_len] = 0;
    if (!s_len) message("Couldn't read the server's answer.");
    return;
  }
  if (m.offset == 0) {
    if (m.runner[0])
      snprintf(s_head, sizeof(s_head), "%s on %s: %s", m.project, m.runner, m.prompt);
    else
      snprintf(s_head, sizeof(s_head), "%s: %s", m.project, m.prompt);
    setText(s_title, s_head);
  }
  bool first = s_len == 0;
  s_len += n;
  s_total = m.total;
  s_complete = m.next >= m.total || s_len >= core::kReplyMaxBytes || n == 0;
  if (s_complete) {
    if (!s_len) {
      message("The task finished without a reply.");
      return;
    }
    chatlog::saveReply(s_id, s_head, s_buf, s_len);
  } else {
    request(m.next);
  }
  if (!active()) return;
  if (first) showPage(0);
  else showPage(s_pageStart);  // refresh the footer (and the page if it was the last, partial one)
}

void onError(const char* msg) {
  s_waiting = false;
  if (!s_len) message(msg && msg[0] ? msg : "Couldn't load the reply.");
}

void input(int key, const Nav& nav, uint32_t now) {
  (void)now;
  if (key == 0x08 || nav.press) {
    close();
    return;
  }
  if (nav.steps) lv_obj_scroll_by_bounded(s_body, 0, -nav.steps * 40, LV_ANIM_ON);
  if (!s_len) return;
  int c = key > 0 ? tolower(key) : 0;
  if (c == ' ' || c == 'n' || nav.horiz > 0) {
    size_t end = core::replyPageEnd(s_buf, s_len, s_pageStart, core::kReplyPageBytes);
    if (end < s_len) showPage(end);
  } else if (c == 'p' || c == 'b' || nav.horiz < 0) {
    if (!s_pageStart) return;
    size_t at = 0, prev = 0;
    while (at < s_pageStart) {
      prev = at;
      at = core::replyPageEnd(s_buf, s_len, at, core::kReplyPageBytes);
    }
    showPage(prev);
  }
}

}  // namespace ui::reader
