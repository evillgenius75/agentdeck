#include "storage_task.h"

#include <Arduino.h>

#include "chatlog.h"
#include "logger.h"
#include "sdcard.h"

namespace storage_task {

static constexpr uint32_t kFlushEveryMs = 3000;
static constexpr uint32_t kFirstRetryMs = 60 * 1000;
static constexpr uint32_t kMaxRetryMs = 10 * 60 * 1000;

static void task(void*) {
  uint32_t retryEvery = kFirstRetryMs, nextRetry = 0;
  bool lost = false;  // the card failed since boot: keep trying to get it back
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(kFlushEveryMs));
    sdcard::Status st = sdcard::status();
    if (st == sdcard::Status::Ok) {
      logger::flush();
      chatlog::flush();
      if (lost && sdcard::status() == sdcard::Status::Ok) {
        lost = false;
        retryEvery = kFirstRetryMs;
      }
      continue;
    }
    if (st == sdcard::Status::Failed && !lost) {
      lost = true;
      nextRetry = millis() + retryEvery;
      logger::printf("[sd] card error; writes paused, retrying in %lu s", (unsigned long)(retryEvery / 1000));
    }
    if (lost && (int32_t)(millis() - nextRetry) >= 0) {
      sdcard::Status m = sdcard::mount();
      logger::printf("[sd] remount: %s", sdcard::statusText(m));
      if (m != sdcard::Status::Ok) {
        retryEvery = retryEvery * 2 > kMaxRetryMs ? kMaxRetryMs : retryEvery * 2;
        nextRetry = millis() + retryEvery;
      }
    }
  }
}

void begin() { xTaskCreatePinnedToCore(task, "storage", 6144, nullptr, 1, nullptr, 0); }

}  // namespace storage_task
