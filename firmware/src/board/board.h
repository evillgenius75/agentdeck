// Board power-on, shared bus setup, backlight, battery, and radio/GPS sleep.
#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace board {

// Power the peripheral rail, park every SPI chip-select high, start SPI and I2C.
// Must run before any other peripheral init.
void begin();

// Mutex for the shared SPI bus (display, SD, LoRa). Take it around any SD access
// done outside the UI task.
SemaphoreHandle_t spiMutex();

// Backlight level 0 (off) .. 16 (max), per LilyGO's 16-step driver.
void setBacklight(uint8_t level);
uint8_t backlight();

// Keyboard backlight 0..255.
void setKeyboardBacklight(uint8_t value);

// Battery voltage in millivolts and an approximate charge percentage.
uint32_t batteryMillivolts();
int batteryPercent();

// Put the SX1262 radio and the GPS module in their lowest-power state.
// Returns a short status string for logging.
String sleepRadioAndGps();

}  // namespace board
