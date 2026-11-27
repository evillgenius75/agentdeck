// T-Deck / T-Deck Plus pin map.
// Source: github.com/Xinyuan-LilyGO/T-Deck @ 9aac147a313975ad063594b3fe11e28a96d94936
//   examples/UnitTest/utilities.h, lib/TFT_eSPI/User_Setups/Setup210_LilyGo_T_Deck.h,
//   examples/Keyboard_T_Deck_Master, examples/SimpleTone, examples/GPSShield.
#pragma once

// Peripheral power rail. Must be HIGH before using any peripheral.
#define BOARD_POWERON       10

// Shared SPI bus: display, SD card, LoRa radio.
#define BOARD_SPI_SCK       40
#define BOARD_SPI_MISO      38
#define BOARD_SPI_MOSI      41
#define BOARD_TFT_CS        12
#define BOARD_SDCARD_CS     39
#define RADIO_CS_PIN        9

// Display (ST7789, 240x320 portrait native, rotation 1 for landscape).
#define BOARD_TFT_DC        11
#define BOARD_TFT_BACKLIGHT 42   // 16-level pulse-count backlight driver

// I2C: keyboard co-processor (ESP32-C3 @ 0x55) and touch.
#define BOARD_I2C_SDA       18
#define BOARD_I2C_SCL       8
#define BOARD_KEYBOARD_INT  46
#define BOARD_TOUCH_INT     16
#define KB_I2C_ADDR         0x55
#define KB_CMD_BRIGHTNESS   0x01
#define KB_CMD_DEFAULT_BRIGHTNESS 0x02

// Trackball: each edge on a direction pin is one tick. Press is GPIO0 (BOOT).
#define BOARD_TBOX_RIGHT    2   // G02
#define BOARD_TBOX_UP       3   // G01
#define BOARD_TBOX_LEFT     1   // G04
#define BOARD_TBOX_DOWN     15  // G03
#define BOARD_BOOT_PIN      0

// Speaker amplifier (I2S).
#define BOARD_I2S_BCK       7
#define BOARD_I2S_WS        5
#define BOARD_I2S_DOUT      6

// ES7210 microphone ADC (M5d): I2C config on the shared bus, own I2S lines.
// From examples/UnitTest/utilities.h at the commit above.
#define BOARD_ES7210_MCLK   48
#define BOARD_ES7210_LRCK   21
#define BOARD_ES7210_SCK    47
#define BOARD_ES7210_DIN    14

// Battery voltage through a 1:2 divider.
#define BOARD_BAT_ADC       4

// GPS (L76K @ 9600 or u-blox M10 @ 38400).
#define BOARD_GPS_TX_PIN    43
#define BOARD_GPS_RX_PIN    44

// SX1262 LoRa radio.
#define RADIO_BUSY_PIN      13
#define RADIO_RST_PIN       17
#define RADIO_DIO1_PIN      45
