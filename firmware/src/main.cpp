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
#include "storage/storage_task.h"
#include "board/tls_alloc.h"
#include "board/watchdog.h"
#include "app/ota.h"
#include "ui/ui.h"

static TDeckDisplay tft;

void setup() {
  Serial.begin(115200);
  // P-6: with the USB port open but nobody reading, each log line could block
  // the caller (often the UI loop) for the CDC timeout; measured 1.5-2 s at
  // connect. Drop serial output instead; the SD log keeps everything.
  Serial.setTxTimeoutMs(10);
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
  storage_task::begin();  // P-1: SD writes off the UI task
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

// M-6: the UI task carries LVGL, ArduinoJson documents, FatFs and config
// buffers; 8 KB (the default) left little margin. /health reports the rest.
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

void loop() {
  uint32_t loopStart = millis();
  watchdog::feed();
#ifdef AGENTDECK_SELFTEST_FAIL
  // Rollback test image only (env tdeck-badimage): crash before it can be
  // confirmed healthy, so the bootloader must return to the previous image.
  if (millis() > 10000) abort();
#endif
  uint32_t t[5];
  ota::loop(millis());
  t[0] = millis();
  wifi_manager::loop();
  t[1] = millis();
  console::loop();
  t[2] = millis();
  api::loop();  // answer finished approval long-polls
  t[3] = millis();
  ui::loop();   // waits up to 5 ms on the change queue
  t[4] = millis();
  uint32_t ms = t[4] - loopStart;
  app::noteLoop(ms);
  if (ms >= 500)  // P-6: say which part of a slow pass took the time
    logger::printf("[loop] slow pass %lu ms: ota %lu, wifi %lu, console %lu, api %lu, ui %lu", (unsigned long)ms,
                   (unsigned long)(t[0] - loopStart), (unsigned long)(t[1] - t[0]), (unsigned long)(t[2] - t[1]),
                   (unsigned long)(t[3] - t[2]), (unsigned long)(t[4] - t[3]));
}
