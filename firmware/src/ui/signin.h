// Wi-Fi sign-in screen (v1.2, FR-1.7): explains that the network has a
// sign-in page, starts the T-Deck's pass-through network, and shows a QR code
// so a phone can join it and sign in. UI task only.
//   Enter: start / check again   Backspace: stop and go back
#pragma once
#include <lvgl.h>

#include <functional>

#include "widgets.h"

namespace ui::signin {

void build(lv_obj_t* scr);
void open(std::function<void()> onExit);
bool active();
void input(int key, const Nav& nav, uint32_t now);
void render(uint32_t now);  // every loop: countdown, auto-close once signed in

}  // namespace ui::signin
