#include "watchdog.h"

#include <esp_system.h>
#include <esp_task_wdt.h>

namespace watchdog {

static constexpr uint32_t kTimeoutMs = 8000;  // NFR-6: reboot a hung device within 10 s
static bool s_on = false;

void begin() {
  esp_task_wdt_config_t cfg = {};
  cfg.timeout_ms = kTimeoutMs;
  cfg.idle_core_mask = 1 << 0;  // keep watching core 0's idle task as the framework does
  cfg.trigger_panic = true;     // panic -> reset
  esp_task_wdt_reconfigure(&cfg);
  s_on = esp_task_wdt_add(nullptr) == ESP_OK;
}

void feed() {
  if (s_on) esp_task_wdt_reset();
}

void pause() {
  if (s_on) esp_task_wdt_delete(nullptr);
}

void resume() {
  if (s_on) esp_task_wdt_add(nullptr);
}

const char* resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "other_wdt";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_USB: return "usb";
    case ESP_RST_EXT: return "external";
    default: return "unknown";
  }
}

}  // namespace watchdog
