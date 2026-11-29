// Deny with a reason (v1.1): after you deny an approval, a short panel lets you
// tell Claude why, by typing or by voice, so it can change course instead of
// stopping. The deny itself has already happened; this only attaches a
// message, and closing the panel (Backspace on empty, Skip, timeout, or a new
// approval) sends the deny without one. Nothing here can allow. UI task only.
//   Enter: send   Enter on an empty line: speak (Enter again to stop)
//   Backspace on empty: skip
#pragma once
#include <lvgl.h>
#include <stdint.h>

#include "../input/input.h"

namespace ui::reason {

void build(lv_obj_t* scr);  // build before the approval modal, so approvals cover it

// Open for approval `id` (just denied) until `untilMs` (app::nowMs clock).
void open(const char* id, const char* tool, uint32_t untilMs);
bool active();
void input(int key, const input::Trackball& tb);
void tick(uint32_t now);

// A new approval took the screen: send what's typed so far (or nothing).
void finishNow();

// From chat::poll when this panel owns the transcription in flight.
void onTranscript(bool ok, const char* text);
bool ownsTranscript();
// M-1: a closed panel's transcription is still in flight; its Transcript or
// Error event must free the mic buffer (onOrphanDone) and nothing else.
bool ownsOrphan();
void onOrphanDone();

}  // namespace ui::reason
