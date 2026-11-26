// Setup wizard (PRD FR-4.7): scan, choose Wi-Fi, type the password on the
// keyboard, connect, then show the pairing token and URL. UI task only.
#pragma once
#include <lvgl.h>

#include <functional>

#include "widgets.h"

namespace ui::wizard {

void build(lv_obj_t* scr);

// onExit runs when the wizard closes (finished or cancelled).
void open(std::function<void()> onExit);
bool active();
void input(int key, const Nav& nav, uint32_t now);
void render(uint32_t now);

}  // namespace ui::wizard
