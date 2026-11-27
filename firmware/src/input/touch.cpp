#include "touch.h"

#include <Arduino.h>
#include <TouchDrvGoodix.hpp>
#include <Wire.h>

#include "../board/pins.h"
#include "../storage/logger.h"

namespace input::touch {

static TouchDrvGT911 s_gt;
static bool s_present = false;

bool begin() {
  // Setup from LilyGO T-Deck @ 9aac147 examples/UnitTest/UnitTest.ino:
  //   setPins(-1, BOARD_TOUCH_INT); begin(Wire); setMaxCoordinates(320, 240);
  //   setSwapXY(true); setMirrorXY(false, true)  (display rotation 1).
  // SensorLib 0.5 needs the address: the GT911 latches 0x5D or 0x14 at power-up.
  s_gt.setPins(-1, BOARD_TOUCH_INT);
  for (uint8_t addr : {GT911_SLAVE_ADDRESS_L, GT911_SLAVE_ADDRESS_H}) {
    if (s_gt.begin(Wire, addr)  /* Wire is already started by board::begin() */) {
      s_present = true;
      s_gt.setMaxCoordinates(320, 240);
      s_gt.setSwapXY(true);
      s_gt.setMirrorXY(false, true);
      logger::printf("[touch] GT911 at 0x%02X", addr);
      return true;
    }
  }
  logger::printf("[touch] GT911 not found; touch disabled");
  return false;
}

bool present() { return s_present; }

bool read(int16_t& x, int16_t& y) {
  if (!s_present) return false;
  const TouchPoints& tp = s_gt.getTouchPoints();
  if (!tp.hasPoints()) return false;
  const TouchPoint& p = tp.getPoint(0);
  x = (int16_t)p.x;
  y = (int16_t)p.y;
  return true;
}

}  // namespace input::touch
