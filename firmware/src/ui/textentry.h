// Full-screen single-line text entry using the T-Deck keyboard (wizard
// passwords, settings values; later the chat prompt). UI task only.
//   Enter: done   Backspace: delete (on an empty field: cancel)
//   Trackball left/right: move cursor   Trackball press: show/hide password
#pragma once
#include <lvgl.h>
#include <stddef.h>

#include <functional>

#include "../input/input.h"

namespace ui::textentry {

using Done = std::function<void(bool ok, const char* text)>;

void build(lv_obj_t* scr);

// title: big heading; prompt: smaller explanation line.
void open(const char* title, const char* prompt, const char* initial, bool password, size_t maxLen, Done done);
bool active();
void close();

// Feed input while active().
void input(int key, const input::Trackball& tb);

}  // namespace ui::textentry
