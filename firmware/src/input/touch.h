// GT911 capacitive touch (M5c). Loop/UI task only (shares I2C with the
// keyboard, which is read on the same task).
#pragma once
#include <stdint.h>

namespace input::touch {

// Probe the GT911 on the shared I2C bus. Logs and returns false if absent;
// the device then works without touch.
bool begin();
bool present();

// Current state in screen coordinates (320x240 landscape). Returns true while
// a finger is down. Cheap enough to call every LVGL input read (~30 ms).
bool read(int16_t& x, int16_t& y);

}  // namespace input::touch
