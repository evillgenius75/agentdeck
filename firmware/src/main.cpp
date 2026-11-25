// AgentDeck M1: network and API skeleton with a plain status screen.
// (The LVGL UI replaces the screen in M2.)
#include <Arduino.h>

#include "api/server.h"
#include "app/console.h"
#include "app/state.h"
#include "audio/audio.h"
#include "board/board.h"
#include "board/display.h"
#include "input/input.h"
#include "net/wifi_manager.h"
#include "storage/config_store.h"
#include "storage/sdcard.h"

static TDeckDisplay tft;
static config_store::Source s_cfgSource;
static uint32_t s_formatArmedMs = 0;

static bool sdFormattable() {
  auto s = sdcard::status();
  return s == sdcard::Status::NotFat32 || s == sdcard::Status::MountFailed;
}

static void row(int y, const char* label, const String& value, uint16_t color = TFT_WHITE) {
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString(label, 8, y);
  tft.setTextColor(color, TFT_BLACK);
  tft.fillRect(90, y, tft.width() - 90, 16, TFT_BLACK);
  tft.drawString(value, 90, y);
}

static void drawScreen() {
  auto& cfg = app::config();
  tft.startWrite();
  tft.setFont(&fonts::FreeSansBold12pt7b);
  tft.setTextDatum(textdatum_t::top_left);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("AgentDeck", 8, 6);
  tft.setFont(&fonts::Font2);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString(AGENTDECK_VERSION, 130, 12);

  auto ws = wifi_manager::state();
  uint16_t wc = ws == wifi_manager::State::Connected ? TFT_GREEN : (ws == wifi_manager::State::NoNetworks ? TFT_RED : TFT_YELLOW);
  String wifi = wifi_manager::stateName(ws);
  if (ws == wifi_manager::State::Connected) wifi += " " + wifi_manager::ssid() + " (" + wifi_manager::rssi() + " dBm)";
  row(40, "Wi-Fi", wifi, wc);
  row(58, "URL", String("http://") + cfg.hostname + ".local:" + api::kPort);
  row(76, "IP", ws == wifi_manager::State::Connected ? wifi_manager::ip() : String("-"));
  row(94, "Token", cfg.token, TFT_CYAN);
  row(112, "Config", config_store::sourceName(s_cfgSource));
  auto sd = sdcard::status();
  row(130, "SD", sdcard::statusText(sd), sd == sdcard::Status::Ok ? TFT_GREEN : TFT_RED);
  size_t n = app::withStore([](core::SessionStore& s) { return s.count(); });
  row(148, "Sessions", String((unsigned)n));
  row(166, "Requests", String(api::requestCount()) + "  (auth fail " + api::authFailures() + ")");
  row(184, "Battery", String(board::batteryPercent()) + "%");
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  char clock[32];
  if (app::epochNow()) strftime(clock, sizeof(clock), "%Y-%m-%d %H:%M:%S", &lt);
  else snprintf(clock, sizeof(clock), "not synced");
  row(202, "Time", clock);
  if (ws == wifi_manager::State::NoNetworks) {
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    tft.drawString("Add Wi-Fi: python3 tools/provision.py", 8, 222);
  } else if (sdFormattable()) {
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    tft.drawString("SD not FAT32: press F twice to format", 8, 222);
  } else {
    tft.fillRect(0, 222, tft.width(), 18, TFT_BLACK);
  }
  tft.endWrite();
}

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);
  Serial.printf("\n[boot] AgentDeck %s\n", AGENTDECK_VERSION);

  board::begin();
  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);

  app::begin();
  auto sd = sdcard::mount();
  Serial.printf("[boot] SD: %s\n", sdcard::statusText(sd));
  s_cfgSource = config_store::load(app::config());
  board::setBacklight(app::config().brightness);
  Serial.printf("[boot] config from %s, hostname %s, %u network(s)\n", config_store::sourceName(s_cfgSource),
                app::config().hostname, (unsigned)app::config().wifiCount);

  input::begin();
  board::sleepRadioAndGps();
  audio::begin();

  wifi_manager::begin();
  api::begin();
  drawScreen();
}

void loop() {
  static uint32_t lastDraw = 0;
  static uint32_t lastTick = 0;
  wifi_manager::loop();
  console::loop();

  uint32_t now = millis();
  bool redraw = false;
  app::Change c;
  while (app::waitChange(&c, 0)) redraw = true;
  if (now - lastTick > 1000) {
    lastTick = now;
    if (app::withStore([&](core::SessionStore& s) { return s.tick(app::nowMs()); })) redraw = true;
  }
  if (redraw || now - lastDraw > 1000) {
    lastDraw = now;
    drawScreen();
  }

  int k = input::readKey();
  if ((k == 'f' || k == 'F') && sdFormattable()) {
    if (s_formatArmedMs && now - s_formatArmedMs < 5000) {
      s_formatArmedMs = 0;
      Serial.println("[sd] formatting as FAT32");
      sdcard::formatFat32();
      config_store::save(app::config());
      audio::tone(sdcard::status() == sdcard::Status::Ok ? 1320 : 300, 200);
    } else {
      s_formatArmedMs = now;
      audio::tone(600, 60);
    }
  } else if (k > 0) {
    s_formatArmedMs = 0;
  }
  delay(5);
}
