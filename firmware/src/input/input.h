// Keyboard (I2C co-processor) and trackball drivers.
#pragma once
#include <Arduino.h>

namespace input {

enum class Dir : uint8_t { None, Up, Down, Left, Right };

void begin();

// Returns the next key as ASCII (0x0D Enter, 0x08 Backspace), or 0 if none.
// Returns -1 if the keyboard did not answer on I2C.
int readKey();

// Accumulated trackball ticks since the last call, per direction.
struct Trackball {
  int16_t up, down, left, right;
  bool pressed;  // a press edge happened since the last call
};
Trackball readTrackball();

bool keyboardPresent();

}  // namespace input
