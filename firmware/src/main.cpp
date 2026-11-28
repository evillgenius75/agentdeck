// AgentDeck M4: session UI, alerts and keyboard approvals.
// Arduino's loop task (core 1) is the UI task and the only LVGL caller; the
// HTTP server runs on core 0 (PRD threading rules).
#include <Arduino.h>

#include "api/server.h"
#include "app/alerts.h"
#include "app/console.h"
#include "app/state.h"
#include "audio/audio.h"
#include "board/board.h"
#include "board/display.h"
#include "input/input.h"
#include "input/touch.h"
#include "audio/mic.h"
#include "net/hub_client.h"
#include "net/portal.h"
#include "net/relay_client.h"
#include "net/wifi_manager.h"
#include "storage/config_store.h"
#include "storage/logger.h"
#include "storage/sdcard.h"
#include "storage/chatlog.h"
#include "board/tls_alloc.h"
#include "board/watchdog.h"
#include "app/ota.h"
#include "ui/ui.h"

static TDeckDisplay tft;

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);
  Serial.printf("\n[boot] AgentDeck %s\n", AGENTDECK_VERSION);

  board::begin();
  board::useExternalTlsMemory();  // M5e: before any TLS or Wi-Fi
  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);

  app::begin();
  auto sd = sdcard::mount();
  logger::begin();
  chatlog::begin();
  ota::begin();
  logger::printf("[boot] AgentDeck %s, SD: %s", AGENTDECK_VERSION, sdcard::statusText(sd));
  auto src = config_store::load(app::config());
  logger::printf("[boot] config from %s, hostname %s, %u network(s)\n", config_store::sourceName(src),
                app::config().hostname, (unsigned)app::config().wifiCount);

  input::begin();
  input::touch::begin();
  board::sleepRadioAndGps();
  audio::begin();
  audio::mic::begin();
  alerts::begin();

  ui::begin(tft, config_store::sourceName(src));
  board::setBacklight(app::config().brightness);

  wifi_manager::begin();
  relay::begin();
  hub::begin();  // v1.1: cards and approvals via the relay on any network
  portal::begin();  // v1.2: notice Wi-Fi sign-in pages
  api::begin();
  logger::printf("[boot] ready in %lu ms, heap %u, last reset: %s\n", millis() - t0, (unsigned)ESP.getFreeHeap(),
                 watchdog::resetReason());
  watchdog::begin();  // NFR-6: from here on the loop must keep running
}

void loop() {
  watchdog::feed();
#ifdef AGENTDECK_SELFTEST_FAIL
  // Rollback test image only (env tdeck-badimage): crash before it can be
  // confirmed healthy, so the bootloader must return to the previous image.
  if (millis() > 10000) abort();
#endif
  ota::loop(millis());
  wifi_manager::loop();
  console::loop();
  api::loop();  // answer finished approval long-polls
  ui::loop();   // waits up to 5 ms on the change queue
}
