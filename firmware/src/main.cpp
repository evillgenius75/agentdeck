// AgentDeck M0: board bring-up test.
// Shows a test pattern, steps the backlight, logs every key and trackball
// move, plays a tone, checks the SD card, prints battery, sleeps GPS/LoRa.
#include <Arduino.h>

#include "audio/audio.h"
#include "board/board.h"
#include "board/display.h"
#include "input/input.h"
#include "storage/sdcard.h"

static TDeckDisplay tft;

static void drawTestPattern(const char* sdLine, bool sdOk) {
  tft.fillScreen(TFT_BLACK);
  const uint16_t bars[] = {TFT_RED, TFT_GREEN, TFT_BLUE, TFT_CYAN, TFT_MAGENTA, TFT_YELLOW, TFT_WHITE, TFT_DARKGREY};
  const int n = sizeof(bars) / sizeof(bars[0]);
  int w = tft.width() / n;
  for (int i = 0; i < n; i++) tft.fillRect(i * w, 0, w, 60, bars[i]);
  // Labels under the bars so colour order can be checked by eye.
  const char* names[] = {"R", "G", "B", "C", "M", "Y", "W", "Gy"};
  tft.setTextDatum(textdatum_t::top_center);
  tft.setFont(&fonts::Font2);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  for (int i = 0; i < n; i++) tft.drawString(names[i], i * w + w / 2, 62);

  tft.setTextDatum(textdatum_t::middle_center);
  tft.setFont(&fonts::FreeSansBold18pt7b);
  tft.drawString("AgentDeck M0", tft.width() / 2, 112);

  tft.setFont(&fonts::Font2);
  tft.setTextDatum(textdatum_t::top_left);
  tft.setTextColor(sdOk ? TFT_GREEN : TFT_RED, TFT_BLACK);
  tft.drawString(sdLine, 8, 140);
  tft.drawRect(0, 0, tft.width(), tft.height(), TFT_WHITE);
}

static sdcard::Status s_sd;
static uint32_t s_formatArmedMs = 0;

static String sdSummary(bool* ok) {
  *ok = false;
  if (s_sd == sdcard::Status::Ok) {
    *ok = sdcard::selfTest();
    return String("SD ") + (uint32_t)sdcard::sizeMB() + " MB, self-test " + (*ok ? "passed" : "FAILED");
  }
  return String("SD error: ") + sdcard::statusText(s_sd) + " - using defaults";
}

static bool sdFormattable() {
  return s_sd == sdcard::Status::NotFat32 || s_sd == sdcard::Status::MountFailed;
}

static void drawStatusLine(const String& s) {
  tft.setFont(&fonts::Font2);
  tft.setTextDatum(textdatum_t::top_left);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.fillRect(1, 200, tft.width() - 2, 38, TFT_BLACK);
  tft.drawString(s, 8, 204);
}

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);
  Serial.printf("\n[m0] AgentDeck %s\n", AGENTDECK_VERSION);

  board::begin();

  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);
  board::setBacklight(16);
  Serial.printf("[m0] display %dx%d, PSRAM %u KB free\n", (int)tft.width(), (int)tft.height(), (unsigned)(ESP.getFreePsram() / 1024));

  s_sd = sdcard::mount();
  bool sdOk;
  String sdLine = sdSummary(&sdOk);
  Serial.printf("[m0] %s\n", sdLine.c_str());
  drawTestPattern(sdLine.c_str(), sdOk);
  if (sdFormattable()) {
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    tft.drawString("Press F twice to format as FAT32 (ERASES card)", 8, 160);
  }

  input::begin();
  Serial.printf("[m0] keyboard %s\n", input::keyboardPresent() ? "present" : "NOT FOUND");
  board::setKeyboardBacklight(80);

  Serial.printf("[m0] %s\n", board::sleepRadioAndGps().c_str());
  Serial.printf("[m0] battery %u mV (%d%%)\n", (unsigned)board::batteryMillivolts(), board::batteryPercent());

  audio::begin();
  audio::tone(880, 120);
  audio::pause(60);
  audio::tone(1320, 160);
  Serial.println("[m0] played test tone");

  // Backlight sweep down and back up so brightness control can be seen.
  for (int lvl = 16; lvl >= 2; lvl -= 2) { board::setBacklight(lvl); delay(120); }
  for (int lvl = 2; lvl <= 16; lvl += 2) { board::setBacklight(lvl); delay(120); }
  Serial.println("[m0] backlight sweep done; press keys / roll trackball");
  drawStatusLine("Press keys, roll trackball. Enter = tone, b = backlight");
}

void loop() {
  static uint32_t lastBattery = 0;
  static uint8_t bl = 16;

  int k = input::readKey();
  if (k > 0) {
    String name;
    if (k == 0x0D) name = "ENTER";
    else if (k == 0x08) name = "BACKSPACE";
    else if (k == ' ') name = "SPACE";
    else if (k >= 0x20 && k < 0x7f) name = String((char)k);
    else name = String("0x") + String(k, HEX);
    Serial.printf("[key] %s (0x%02x)\n", name.c_str(), k);
    drawStatusLine("key: " + name);
    if (k == 0x0D) audio::tone(1000, 150);
    if ((k == 'f' || k == 'F') && sdFormattable()) {
      if (s_formatArmedMs && millis() - s_formatArmedMs < 5000) {
        s_formatArmedMs = 0;
        drawStatusLine("Formatting SD as FAT32... (up to ~2 min)");
        Serial.println("[m0] formatting SD as FAT32");
        uint32_t t0 = millis();
        s_sd = sdcard::formatFat32();
        bool ok;
        String line = sdSummary(&ok);
        Serial.printf("[m0] format took %lus: %s\n", (unsigned long)((millis() - t0) / 1000), line.c_str());
        drawTestPattern(line.c_str(), ok);
        drawStatusLine(ok ? "SD formatted OK" : "SD format failed - see serial");
        audio::tone(ok ? 1320 : 300, 200);
      } else {
        s_formatArmedMs = millis();
        drawStatusLine("Press F again within 5 s to ERASE and format the SD card");
        Serial.println("[m0] format armed");
      }
    } else if (k != 'f' && k != 'F') {
      s_formatArmedMs = 0;  // any other key cancels
    }
    if (k == 'b') { bl = bl <= 2 ? 16 : bl - 2; board::setBacklight(bl); Serial.printf("[m0] backlight %u\n", bl); }
  }

  auto tb = input::readTrackball();
  if (tb.up || tb.down || tb.left || tb.right || tb.pressed) {
    String s = "trackball";
    if (tb.up) s += " up:" + String(tb.up);
    if (tb.down) s += " down:" + String(tb.down);
    if (tb.left) s += " left:" + String(tb.left);
    if (tb.right) s += " right:" + String(tb.right);
    if (tb.pressed) s += " PRESS";
    Serial.printf("[tb] %s\n", s.c_str());
    drawStatusLine(s);
  }

  if (millis() - lastBattery > 10000) {
    lastBattery = millis();
    Serial.printf("[bat] %u mV (%d%%)\n", (unsigned)board::batteryMillivolts(), board::batteryPercent());
  }
  delay(10);
}
