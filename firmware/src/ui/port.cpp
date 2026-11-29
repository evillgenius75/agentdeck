#include "port.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <lvgl.h>

#include "../board/board.h"

#include "../storage/logger.h"

namespace ui::port {

static TDeckDisplay* s_tft = nullptr;
static constexpr int kW = 320, kH = 240, kBufLines = 24;

static void flush(lv_display_t* disp, const lv_area_t* a, uint8_t* px) {
  int32_t w = lv_area_get_width(a), h = lv_area_get_height(a);
  // The SD card shares the bus; LovyanGFX's own lock doesn't cover Arduino SD.
  xSemaphoreTake(board::spiMutex(), portMAX_DELAY);
  s_tft->startWrite();
  s_tft->setAddrWindow(a->x1, a->y1, w, h);
  s_tft->writePixels(reinterpret_cast<lgfx::rgb565_t*>(px), w * h);
  s_tft->endWrite();
  xSemaphoreGive(board::spiMutex());
  lv_display_flush_ready(disp);
}

static uint32_t tick() { return millis(); }

void begin(TDeckDisplay& tft) {
  s_tft = &tft;
  lv_init();
  lv_tick_set_cb(tick);
  lv_display_t* disp = lv_display_create(kW, kH);
  // M-7: one buffer. flush() is synchronous, so a second one bought nothing
  // and cost 15 KB of internal RAM. Fall back to fewer lines if short on RAM.
  void* b1 = nullptr;
  size_t bytes = 0;
  for (int lines = kBufLines; lines >= 4 && !b1; lines /= 2) {
    bytes = kW * lines * 2;
    b1 = heap_caps_malloc(bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  }
  if (!b1) {
    logger::printf("[ui] no RAM for the display buffer");
    return;
  }
  if (bytes != (size_t)kW * kBufLines * 2) logger::printf("[ui] display buffer reduced to %u bytes", (unsigned)bytes);
  lv_display_set_buffers(disp, b1, nullptr, bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_set_flush_cb(disp, flush);
}

uint32_t handle() { return lv_timer_handler(); }

}  // namespace ui::port
