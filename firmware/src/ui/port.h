// LVGL <-> LovyanGFX glue. Call only from the UI task.
#pragma once
#include "../board/display.h"

namespace ui::port {

// Initialise LVGL, register the display and its tick source.
void begin(TDeckDisplay& tft);

// Run LVGL timers; returns ms until LVGL next wants to run.
uint32_t handle();

}  // namespace ui::port
