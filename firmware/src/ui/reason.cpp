#include "reason.h"

#include <Arduino.h>
#include <string.h>

#include "../app/approvals.h"
#include "../app/state.h"
#include "../audio/audio.h"
#include "../audio/mic.h"
#include "../net/relay_client.h"
#include "../storage/logger.h"
#include "ui.h"
#include "widgets.h"

namespace ui::reason {

enum class Voice : uint8_t { None, Listening, Transcribing };

static lv_obj_t *s_root, *s_head, *s_time, *s_ta, *s_hint;
static char s_id[core::kApprovalIdLen];
static uint32_t s_until = 0;
static Voice s_voice = Voice::None;
// M-1: a transcription still uploading from the mic buffer after the panel
// closed. The buffer is freed only when the relay reports back.
static bool s_orphan = false;

static void setVoice(Voice v) {
  s_voice = v;
  lv_textarea_set_placeholder_text(s_ta, v == Voice::Listening      ? LV_SYMBOL_AUDIO " Listening... Enter to stop"
                                         : v == Voice::Transcribing ? "Transcribing..."
                                                                    : "e.g. use the staging database instead");
}

static void stopVoice() {
  if (s_voice == Voice::Listening) {
    audio::mic::discard();  // freed once the recording task has stopped (no busy-wait)
  } else if (s_voice == Voice::Transcribing) {
    // The relay task is still reading the buffer: cancel, and free it when its
    // Transcript or Error event arrives (onOrphanDone).
    relay::cancel();
    s_orphan = true;
  }
  setVoice(Voice::None);
}

static void finish(const char* text) {
  if (!active()) return;
  stopVoice();
  bool sent = approvals::setReason(s_id, text && text[0] ? text : nullptr);
  show(s_root, false);
  lv_textarea_set_text(s_ta, "");
  if (sent && text && text[0]) {
    toast(LV_SYMBOL_OK " Reason sent to Claude");
    logger::printf("[approval] reason sent for %s (%u bytes)", s_id, (unsigned)strlen(text));
  }
}

static void sendTyped() {
  static char buf[core::kReasonLen];
  strncpy(buf, lv_textarea_get_text(s_ta), sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  finish(buf);
}

void build(lv_obj_t* scr) {
  s_root = panel(scr);
  lv_obj_set_style_bg_color(s_root, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t* head = lv_obj_create(s_root);
  lv_obj_remove_style_all(head);
  lv_obj_set_size(head, kW, 26);
  lv_obj_set_style_bg_color(head, lv_color_hex(theme::kRed), 0);
  lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
  s_head = label(head, &lv_font_montserrat_16, 0xFFFFFF);
  lv_obj_align(s_head, LV_ALIGN_LEFT_MID, 8, 0);
  s_time = label(head, &lv_font_montserrat_16, 0xFFFFFF);
  lv_obj_align(s_time, LV_ALIGN_RIGHT_MID, -8, 0);

  lv_obj_t* prompt = label(s_root, &lv_font_montserrat_16, theme::kText);
  lv_label_set_text(prompt, "Tell Claude why? (optional)");
  lv_obj_set_pos(prompt, 12, 36);

  s_ta = lv_textarea_create(s_root);
  lv_textarea_set_max_length(s_ta, core::kReasonLen - 1);
  lv_obj_set_size(s_ta, kW - 24, 76);
  lv_obj_set_pos(s_ta, 12, 64);
  lv_obj_set_style_text_font(s_ta, &lv_font_montserrat_14, 0);
  lv_obj_set_style_bg_color(s_ta, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_text_color(s_ta, lv_color_hex(theme::kText), 0);
  lv_obj_set_style_border_color(s_ta, lv_color_hex(theme::kBlue), 0);
  lv_obj_set_style_border_width(s_ta, 2, 0);
  lv_obj_add_state(s_ta, LV_STATE_FOCUSED);

  s_hint = label(s_root, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_set_pos(s_hint, 12, 146);
  lv_obj_set_width(s_hint, kW - 24);
  lv_label_set_long_mode(s_hint, LV_LABEL_LONG_WRAP);
  lv_label_set_text(s_hint, "Enter: send   Enter on empty: speak\nBackspace on empty: deny without a reason");

  lv_obj_t* foot = lv_obj_create(s_root);
  lv_obj_remove_style_all(foot);
  lv_obj_set_size(foot, kW, 34);
  lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -2);
  auto button = [&](const char* text, uint32_t color, lv_align_t align, int x) {
    lv_obj_t* b = lv_obj_create(foot);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, kW / 2 - 6, 30);
    lv_obj_align(b, align, x, 0);
    lv_obj_set_style_radius(b, 6, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* l = label(b, &lv_font_montserrat_14, color);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
  };
  onTap(button("Send", theme::kBlue, LV_ALIGN_LEFT_MID, 4), [](int) { sendTyped(); });
  onTap(button("Skip", theme::kMuted, LV_ALIGN_RIGHT_MID, -4), [](int) { finish(nullptr); });
  setVoice(Voice::None);
  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

void open(const char* id, const char* tool, uint32_t untilMs) {
  if (active()) finish(nullptr);
  strncpy(s_id, id, sizeof(s_id) - 1);
  s_id[sizeof(s_id) - 1] = 0;
  s_until = untilMs;
  char buf[64];
  snprintf(buf, sizeof(buf), LV_SYMBOL_CLOSE " Denied %s", tool);
  lv_label_set_text(s_head, buf);
  lv_textarea_set_text(s_ta, "");
  setVoice(Voice::None);
  show(s_root, true);
}

bool active() { return s_root && visible(s_root); }

void finishNow() {
  if (active()) sendTyped();
}

bool ownsTranscript() { return active() && s_voice == Voice::Transcribing; }

bool ownsOrphan() { return s_orphan; }

void onOrphanDone() {
  s_orphan = false;
  audio::mic::release();
}

void onTranscript(bool ok, const char* text) {
  if (!ownsTranscript()) return;
  audio::mic::release();
  setVoice(Voice::None);
  if (ok && text && text[0]) lv_textarea_set_text(s_ta, text);  // check it, then Enter sends
  else toast(ok ? "Didn't catch that" : "Couldn't transcribe; type it instead");
}

static void startVoice() {
  if (!audio::mic::present() || !relay::configured()) {
    toast("Voice needs the mic and chat server; type it");
    return;
  }
  if (relay::busy()) {
    toast("Chat server busy; type it");
    return;
  }
  if (!audio::mic::start()) {
    toast("Couldn't start the microphone");
    return;
  }
  audio::tone(1200, 60, 40);
  setVoice(Voice::Listening);
}

static void finishVoice() {
  audio::tone(800, 60, 40);
  if (!audio::mic::heardSpeech() || audio::mic::sampleCount() < 16000 / 3) {
    audio::mic::release();
    setVoice(Voice::None);
    toast("Didn't hear anything");
    return;
  }
  if (!relay::transcribe(audio::mic::data(), audio::mic::bytes())) {
    audio::mic::release();
    setVoice(Voice::None);
    toast("Couldn't send the recording");
    return;
  }
  setVoice(Voice::Transcribing);
}

void input(int key, const input::Trackball& tb) {
  if (tb.left) for (int i = 0; i < tb.left; i++) lv_textarea_cursor_left(s_ta);
  if (tb.right) for (int i = 0; i < tb.right; i++) lv_textarea_cursor_right(s_ta);
  if (key <= 0) return;
  if (uint32_t until = approvals::extendReason(s_id)) s_until = until;  // typing keeps it open
  bool empty = lv_textarea_get_text(s_ta)[0] == 0;
  if (key == '\r' || key == '\n') {
    if (s_voice == Voice::Listening) audio::mic::stop();
    else if (s_voice == Voice::Transcribing) return;
    else if (empty) startVoice();
    else sendTyped();
  } else if (key == 0x08) {
    if (s_voice != Voice::None) stopVoice();
    else if (empty) finish(nullptr);
    else lv_textarea_delete_char(s_ta);
  } else if (key >= 0x20 && key < 0x7f && s_voice == Voice::None) {
    lv_textarea_add_char(s_ta, (uint32_t)key);
  }
}

void tick(uint32_t now) {
  if (!active()) return;
  int32_t left = (int32_t)(s_until - now);
  if (left <= 0) {
    // Window closed on the device side too: the deny went without a reason.
    // Whatever was typed is lost; say so rather than pretending it was sent.
    bool typed = lv_textarea_get_text(s_ta)[0] != 0;
    finish(nullptr);
    if (typed) toast("Too late: denied without the reason");
    return;
  }
  char buf[12];
  snprintf(buf, sizeof(buf), "%ld s", (long)((left + 999) / 1000));
  setText(s_time, buf);
  if (s_voice != Voice::None)  // speaking or transcribing counts as typing
    if (uint32_t until = approvals::extendReason(s_id)) s_until = until;
  if (s_voice == Voice::Listening && audio::mic::state() == audio::mic::State::Stopped) finishVoice();
}

}  // namespace ui::reason
