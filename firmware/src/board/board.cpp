#include "board.h"

#include <RadioLib.h>
#include <SPI.h>
#include <Wire.h>

#include "pins.h"

namespace board {

static SemaphoreHandle_t s_spiMutex = nullptr;
static uint8_t s_backlight = 0;

void begin() {
  pinMode(BOARD_POWERON, OUTPUT);
  digitalWrite(BOARD_POWERON, HIGH);

  // Every device on the shared bus must be deselected before any of them is
  // initialised, or a floating CS can lock the bus.
  pinMode(BOARD_SDCARD_CS, OUTPUT);
  pinMode(RADIO_CS_PIN, OUTPUT);
  pinMode(BOARD_TFT_CS, OUTPUT);
  digitalWrite(BOARD_SDCARD_CS, HIGH);
  digitalWrite(RADIO_CS_PIN, HIGH);
  digitalWrite(BOARD_TFT_CS, HIGH);

  pinMode(BOARD_SPI_MISO, INPUT_PULLUP);
  SPI.begin(BOARD_SPI_SCK, BOARD_SPI_MISO, BOARD_SPI_MOSI);

  s_spiMutex = xSemaphoreCreateMutex();

  // The keyboard co-processor needs time to boot after the rail comes up.
  delay(500);
  Wire.begin(BOARD_I2C_SDA, BOARD_I2C_SCL);

  pinMode(BOARD_TFT_BACKLIGHT, OUTPUT);
  digitalWrite(BOARD_TFT_BACKLIGHT, LOW);

  // Core 3.x configures the ADC channel on first read with 11 dB attenuation
  // (0-3.1 V), which suits the 1:2 battery divider.
  analogReadResolution(12);
}

SemaphoreHandle_t spiMutex() { return s_spiMutex; }

// Port of LilyGO's setBrightness(): the driver chip steps down one level per
// low pulse and wraps, starting from max after power-up.
void setBacklight(uint8_t value) {
  const uint8_t steps = 16;
  if (value > steps) value = steps;
  if (value == 0) {
    digitalWrite(BOARD_TFT_BACKLIGHT, LOW);
    delay(3);
    s_backlight = 0;
    return;
  }
  if (s_backlight == 0) {
    digitalWrite(BOARD_TFT_BACKLIGHT, HIGH);
    s_backlight = steps;
    delayMicroseconds(30);
  }
  int from = steps - s_backlight;
  int to = steps - value;
  int num = (steps + to - from) % steps;
  for (int i = 0; i < num; i++) {
    digitalWrite(BOARD_TFT_BACKLIGHT, LOW);
    digitalWrite(BOARD_TFT_BACKLIGHT, HIGH);
  }
  s_backlight = value;
}

uint8_t backlight() { return s_backlight; }

void setKeyboardBacklight(uint8_t value) {
  Wire.beginTransmission(KB_I2C_ADDR);
  Wire.write(KB_CMD_BRIGHTNESS);
  Wire.write(value);
  Wire.endTransmission();
}

uint32_t batteryMillivolts() {
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) sum += analogReadMilliVolts(BOARD_BAT_ADC);
  return (sum / 8) * 2;  // 1:2 divider
}

int batteryPercent() {
  // Rough Li-ion curve: 3.30 V empty, 4.15 V full. Above ~4.3 V we are on USB
  // with no battery or charging; report 100.
  int mv = (int)batteryMillivolts();
  int pct = (mv - 3300) * 100 / (4150 - 3300);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return pct;
}

static void sendNmea(HardwareSerial& port, const char* body) {
  uint8_t cs = 0;
  for (const char* p = body; *p; ++p) cs ^= (uint8_t)*p;
  char buf[96];
  snprintf(buf, sizeof(buf), "$%s*%02X\r\n", body, cs);
  port.print(buf);
  port.flush();
}

static void sendUbx(HardwareSerial& port, uint8_t cls, uint8_t id, const uint8_t* payload, uint16_t len) {
  uint8_t ckA = 0, ckB = 0;
  uint8_t hdr[4] = {cls, id, (uint8_t)(len & 0xff), (uint8_t)(len >> 8)};
  port.write(0xB5);
  port.write(0x62);
  for (uint8_t b : hdr) { port.write(b); ckA += b; ckB += ckA; }
  for (uint16_t i = 0; i < len; i++) { port.write(payload[i]); ckA += payload[i]; ckB += ckA; }
  port.write(ckA);
  port.write(ckB);
  port.flush();
}

String sleepRadioAndGps() {
  String out;

  // SX1262: RadioLib's sleep() puts it in cold sleep (~160 nA).
  SX1262 radio = new Module(RADIO_CS_PIN, RADIO_DIO1_PIN, RADIO_RST_PIN, RADIO_BUSY_PIN, SPI);
  xSemaphoreTake(s_spiMutex, portMAX_DELAY);
  int st = radio.begin();
  if (st == RADIOLIB_ERR_NONE) st = radio.sleep();
  xSemaphoreGive(s_spiMutex);
  digitalWrite(RADIO_CS_PIN, HIGH);
  out += (st == RADIOLIB_ERR_NONE) ? "lora:sleep " : ("lora:err" + String(st) + " ");

  // GPS: the Plus ships with either an L76K (CASIC, 9600) or a u-blox M10
  // (38400). Send each its standby command; the other module ignores it.
  HardwareSerial& gps = Serial1;
  gps.begin(9600, SERIAL_8N1, BOARD_GPS_RX_PIN, BOARD_GPS_TX_PIN);
  delay(50);
  bool sawData = gps.available() > 0;
  sendNmea(gps, "PCAS12,65535");  // L76K standby for max duration
  // u-blox UBX-RXM-PMREQ: infinite backup, wake on UART RX.
  const uint8_t pmreq[16] = {0x00, 0, 0, 0,  0, 0, 0, 0,  0x02, 0, 0, 0,  0x08, 0, 0, 0};
  sendUbx(gps, 0x02, 0x41, pmreq, sizeof(pmreq));
  gps.updateBaudRate(38400);
  sendUbx(gps, 0x02, 0x41, pmreq, sizeof(pmreq));
  gps.end();
  out += sawData ? "gps:standby-sent" : "gps:standby-sent(no-nmea-seen)";
  return out;
}

}  // namespace board
