// Plan usage limits screen (v1.4, FR-15): a bar per window with when it
// resets, and where/when the numbers came from. Opened by tapping the ring in
// the status bar or U on Home. UI task only.   Backspace / press: back
#pragma once
#include <lvgl.h>

#include <functional>

#include "widgets.h"

namespace ui::usage {

void build(lv_obj_t* scr);
void open(std::function<void()> onExit);
bool active();
void input(int key, const Nav& nav, uint32_t now);
void render(uint32_t now);

// "3:10 PM" today, "Tue 5:00 PM" this week, "" if unknown or the clock isn't set.
void resetText(uint32_t epoch, char* buf, size_t cap);

}  // namespace ui::usage
