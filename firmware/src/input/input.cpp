#include "input.h"

#include <Wire.h>

#include "../board/pins.h"

namespace input {

// Shared with ISRs; guarded by s_mux (which also acts as a memory barrier).
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int16_t s_up, s_down, s_left, s_right;
static bool s_pressed;
static uint32_t s_lastPressMs;
static bool s_kbPresent = false;

// Each direction pin toggles once per detent, so count every edge.
static void IRAM_ATTR onUp() { portENTER_CRITICAL_ISR(&s_mux); s_up++; portEXIT_CRITICAL_ISR(&s_mux); }
static void IRAM_ATTR onDown() { portENTER_CRITICAL_ISR(&s_mux); s_down++; portEXIT_CRITICAL_ISR(&s_mux); }
static void IRAM_ATTR onLeft() { portENTER_CRITICAL_ISR(&s_mux); s_left++; portEXIT_CRITICAL_ISR(&s_mux); }
static void IRAM_ATTR onRight() { portENTER_CRITICAL_ISR(&s_mux); s_right++; portEXIT_CRITICAL_ISR(&s_mux); }
static void IRAM_ATTR onPress() {
  uint32_t now = millis();
  portENTER_CRITICAL_ISR(&s_mux);
  if (now - s_lastPressMs > 150) {  // debounce
    s_pressed = true;
    s_lastPressMs = now;
  }
  portEXIT_CRITICAL_ISR(&s_mux);
}

void begin() {
  pinMode(BOARD_TBOX_UP, INPUT_PULLUP);
  pinMode(BOARD_TBOX_DOWN, INPUT_PULLUP);
  pinMode(BOARD_TBOX_LEFT, INPUT_PULLUP);
  pinMode(BOARD_TBOX_RIGHT, INPUT_PULLUP);
  pinMode(BOARD_BOOT_PIN, INPUT_PULLUP);
  attachInterrupt(BOARD_TBOX_UP, onUp, CHANGE);
  attachInterrupt(BOARD_TBOX_DOWN, onDown, CHANGE);
  attachInterrupt(BOARD_TBOX_LEFT, onLeft, CHANGE);
  attachInterrupt(BOARD_TBOX_RIGHT, onRight, CHANGE);
  attachInterrupt(BOARD_BOOT_PIN, onPress, FALLING);

  Wire.requestFrom(KB_I2C_ADDR, 1);
  s_kbPresent = Wire.read() != -1;
}

bool keyboardPresent() { return s_kbPresent; }

int readKey() {
  if (Wire.requestFrom(KB_I2C_ADDR, 1) != 1) return -1;
  int v = Wire.read();
  if (v < 0) return -1;
  return v;
}

Trackball readTrackball() {
  portENTER_CRITICAL(&s_mux);
  Trackball t{s_up, s_down, s_left, s_right, s_pressed};
  s_up = 0;
  s_down = 0;
  s_left = 0;
  s_right = 0;
  s_pressed = false;
  portEXIT_CRITICAL(&s_mux);
  return t;
}

}  // namespace input
