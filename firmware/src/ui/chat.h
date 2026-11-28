// Chat screen (M5b): type a question on the keyboard, the reply streams in
// from the relay on the home server. UI task only.
//   Enter: send   Backspace on empty: back   Trackball up/down: scroll
//   Trackball press: stop the reply   "/new": start a new conversation
//   Enter on an empty line / mic button: ask by voice (M5d)
#pragma once
#include <lvgl.h>

#include <functional>

#include "widgets.h"

namespace ui::chat {

void build(lv_obj_t* scr);
void open(std::function<void()> onExit);
bool active();
void input(int key, const Nav& nav, uint32_t now);

// Drain relay events into the transcript. Call every loop, even when the
// chat screen is hidden, so replies are never lost.
void poll(uint32_t now);

// Stop and discard a voice recording in progress (an approval took over).
void cancelVoice();

// v1.1 tasks: true if this session is a task started from this device (its
// session id is the task id); stopTask asks the server to stop it.
bool isTask(const char* sessionId);
bool stopTask(const char* sessionId);

}  // namespace ui::chat
