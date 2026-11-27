#include "chat.h"

#include <Arduino.h>

#include "../app/state.h"
#include "../audio/audio.h"
#include "../audio/mic.h"
#include "../net/relay_client.h"
#include "../storage/logger.h"
#include "ui.h"

namespace ui::chat {

static constexpr int kInputH = 30;
static constexpr size_t kMaxTranscriptChars = 12 * 1024;  // oldest messages dropped first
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
  lv_obj_set_size(s_input, kW - 70, kInputH - 4);
  lv_obj_align(s_input, LV_ALIGN_LEFT_MID, 3, 0);
  lv_obj_set_style_text_font(s_input, &lv_font_montserrat_14, 0);
  lv_obj_set_style_bg_color(s_input, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_text_color(s_input, lv_color_hex(theme::kText), 0);
  lv_obj_set_style_border_width(s_input, 0, 0);
  lv_obj_set_style_pad_ver(s_input, 4, 0);
  lv_obj_add_state(s_input, LV_STATE_FOCUSED);

  // Mic button (M5d): tap to start/stop a voice question.
  s_mic = lv_obj_create(bar);
  lv_obj_remove_style_all(s_mic);
  lv_obj_set_size(s_mic, 30, kInputH - 4);
  lv_obj_align(s_mic, LV_ALIGN_RIGHT_MID, -34, 0);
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
  lv_obj_align(s_spinner, LV_ALIGN_RIGHT_MID, -6, 0);
  lv_obj_set_style_arc_width(s_spinner, 3, LV_PART_MAIN);
  lv_obj_set_style_arc_width(s_spinner, 3, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(s_spinner, lv_color_hex(0x30363D), LV_PART_MAIN);
  lv_obj_set_style_arc_color(s_spinner, lv_color_hex(theme::kBlue), LV_PART_INDICATOR);
  lv_obj_add_flag(s_spinner, LV_OBJ_FLAG_HIDDEN);

  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

static size_t transcriptChars() {
  size_t n = 0;
  uint32_t count = lv_obj_get_child_count(s_log);
  for (uint32_t i = 0; i < count; i++) n += strlen(lv_label_get_text(lv_obj_get_child(s_log, i)));
  return n;
}

static void trim() {
  while (lv_obj_get_child_count(s_log) > 1 && transcriptChars() > kMaxTranscriptChars) {
    lv_obj_t* oldest = lv_obj_get_child(s_log, 0);
    if (oldest == s_current) break;
    lv_obj_delete(oldest);
  }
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
  trim();
  s_needScroll = true;
  return l;
}

static void setBusy(bool busy) { show(s_spinner, busy); }

static void showHelp() {
  const char* url = app::config().relayUrl;
  if (!url[0]) {
    addMessage(Kind::Info, "No chat server set. Settings > Chat server, or send it over USB.");
    return;
  }
  char buf[300];
  snprintf(buf, sizeof(buf),
           "Ask %s anything.\nEnter: send   Enter on empty / mic: speak\nBackspace on empty: back   Ball press: stop\n/new: new conversation",
           url);
  addMessage(Kind::Info, buf);
}

void open(std::function<void()> onExit) {
  s_onExit = std::move(onExit);
  show(s_root, true);
  if (lv_obj_get_child_count(s_log) == 0) showHelp();
  setBusy(relay::busy());
  s_needScroll = true;
}

bool active() { return s_root && visible(s_root); }

static void leave() {
  cancelVoice();
  show(s_root, false);
  auto cb = std::move(s_onExit);
  s_onExit = nullptr;
  if (cb) cb();
}

static void setVoice(Voice v) {
  s_voice = v;
  uint32_t col = v == Voice::Listening ? theme::kRed : v == Voice::Transcribing ? theme::kAmber : theme::kMuted;
  lv_obj_set_style_text_color(s_micIcon, lv_color_hex(col), 0);
  if (v == Voice::None) lv_textarea_set_placeholder_text(s_input, "Ask the server...");
  if (v == Voice::Transcribing) lv_textarea_set_placeholder_text(s_input, "Transcribing...");
  setBusy(v == Voice::Transcribing || relay::busy());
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
  if (!relay::transcribe(audio::mic::samples(), n)) {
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
  audio::mic::stop();
  while (audio::mic::state() == audio::mic::State::Recording) delay(5);  // ends within one 20 ms frame
  audio::mic::release();
  setVoice(Voice::None);
  logger::printf("[voice] recording cancelled");
}

static void sendInput() {
  const char* text = lv_textarea_get_text(s_input);
  if (!text[0]) return;
  if (!strcmp(text, "/new")) {
    relay::newConversation();
    lv_obj_clean(s_log);
    s_current = nullptr;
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
  s_current = nullptr;
  lv_textarea_set_text(s_input, "");
  setBusy(true);
  s_userScrollMs = 0;
}

void input(int key, const Nav& nav, uint32_t now) {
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
    else leave();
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
        break;
      case relay::EventKind::Text:
        if (e.text && e.text[0]) {
          if (!s_current) s_current = addMessage(Kind::Assistant, "");
          lv_label_ins_text(s_current, LV_LABEL_POS_LAST, e.text);
          trim();
          s_needScroll = true;
        }
        break;
      case relay::EventKind::Tool: {
        char buf[220];
        snprintf(buf, sizeof(buf), LV_SYMBOL_RIGHT " %s", e.text ? e.text : "");
        addMessage(Kind::Tool, buf);
        s_current = nullptr;  // text after a tool call starts a new paragraph
        break;
      }
      case relay::EventKind::Done:
        s_current = nullptr;
        setBusy(false);
        if (!active()) toast(LV_SYMBOL_OK " Chat reply ready (press T)");
        break;
      case relay::EventKind::Error:
        s_current = nullptr;
        if (s_voice == Voice::Transcribing) {
          audio::mic::release();
          setVoice(Voice::None);
        }
        setBusy(false);
        addMessage(Kind::Error, e.text ? e.text : "error");
        break;
      case relay::EventKind::Transcript:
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
