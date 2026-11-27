// M6 / NFR-6: hardware task watchdog on the main loop (UI) task. If the loop
// stops for 8 s the chip resets and boots back to a usable state.
#pragma once

namespace watchdog {

void begin();   // end of setup(): 8 s timeout, panic (reset), watch this task
void feed();    // every loop()
void pause();   // around a call that legitimately blocks the loop for long
void resume();  // (SD format); keep these rare

// Why the chip last reset, as a short name ("power_on", "task_wdt", ...).
const char* resetReason();

}  // namespace watchdog
