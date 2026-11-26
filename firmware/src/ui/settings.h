// Settings screen (PRD FR-4.6). Changes apply immediately and are saved to
// SD + NVS a couple of seconds after the last change (and on leaving).
// UI task only.
#pragma once
#include <lvgl.h>

#include <functional>

#include "widgets.h"

namespace ui::settings {

void build(lv_obj_t* scr, const char* configSource);

// onExit runs when the user leaves settings.
void open(std::function<void()> onExit);
bool active();
void input(int key, const Nav& nav, uint32_t now);
void render(uint32_t now);

// Apply the configured time zone to the C library (also used at boot).
void applyTimezone();

}  // namespace ui::settings
