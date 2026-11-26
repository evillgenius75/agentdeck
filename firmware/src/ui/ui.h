// LVGL screens and input handling (PRD FR-4, FR-7). Everything here runs on
// the UI task (the Arduino loop task, core 1), the only LVGL caller.
#pragma once
#include "../board/display.h"
#include "../core/alerts.h"

namespace ui {

// configSource: where the config was loaded from, shown on the info screen.
void begin(TDeckDisplay& tft, const char* configSource);

// Call continuously from the UI task. Waits at most a few ms.
void loop();

// Short banner at the bottom of the screen, auto-dismissed after 3 s.
void toast(const char* text);

// Raise an alert as if a session had entered that state (serial "alert" cmd).
void previewAlert(core::Alert a);

}  // namespace ui
