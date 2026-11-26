#include "audio.h"

#include <ESP_I2S.h>
#include <math.h>

#include "../board/pins.h"

namespace audio {

struct Note {
  uint16_t freq;  // 0 = silence
  uint16_t ms;
  uint8_t volume;
  const int16_t* pcm;  // non-null: play this clip instead of a tone
  uint32_t samples;
};

static I2SClass s_i2s;
static QueueHandle_t s_queue;

static void playClipNow(const Note& n) {
  const size_t chunk = 256;
  int16_t buf[chunk];
  // Same loudness scale as tones: volume 100 ~ 12000/32767 of full scale.
  int32_t gain = 12000 * n.volume / 100;  // applied as sample * gain / 32767
  for (uint32_t i = 0; i < n.samples;) {
    size_t c = min<uint32_t>(chunk, n.samples - i);
    for (size_t j = 0; j < c; j++, i++) buf[j] = (int16_t)((int32_t)n.pcm[i] * gain / 32767);
    s_i2s.write((uint8_t*)buf, c * sizeof(int16_t));
  }
}

static void playNote(const Note& n) {
  if (n.pcm) {
    playClipNow(n);
    return;
  }
  const size_t chunk = 256;
  int16_t buf[chunk];
  uint32_t total = (uint32_t)kSampleRate * n.ms / 1000;
  // Peak amplitude, scaled down; the onboard amp is loud.
  float amp = n.freq ? 12000.0f * n.volume / 100.0f : 0.0f;
  float phase = 0, step = 2.0f * (float)M_PI * n.freq / kSampleRate;
  uint32_t fade = kSampleRate / 200;  // 5 ms ramps to avoid clicks
  for (uint32_t i = 0; i < total;) {
    size_t c = min<uint32_t>(chunk, total - i);
    for (size_t j = 0; j < c; j++, i++) {
      float env = 1.0f;
      if (i < fade) env = (float)i / fade;
      else if (total - i < fade) env = (float)(total - i) / fade;
      buf[j] = (int16_t)(amp * env * sinf(phase));
      phase += step;
      if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
    }
    s_i2s.write((uint8_t*)buf, c * sizeof(int16_t));
  }
}

static void task(void*) {
  Note n;
  for (;;) {
    if (xQueueReceive(s_queue, &n, portMAX_DELAY) == pdTRUE) {
      playNote(n);
      // Flush with a little silence once the queue drains so the amp doesn't
      // hold the last DMA buffer.
      if (uxQueueMessagesWaiting(s_queue) == 0) playNote({0, 20, 0, nullptr, 0});
    }
  }
}

void begin() {
  s_i2s.setPins(BOARD_I2S_BCK, BOARD_I2S_WS, BOARD_I2S_DOUT);
  s_i2s.begin(I2S_MODE_STD, kSampleRate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
  s_queue = xQueueCreate(16, sizeof(Note));
  xTaskCreatePinnedToCore(task, "audio", 4096, nullptr, 3, nullptr, 0);
}

bool tone(uint16_t freqHz, uint16_t durationMs, uint8_t volume) {
  Note n{freqHz, durationMs, volume, nullptr, 0};
  return xQueueSend(s_queue, &n, 0) == pdTRUE;
}

bool playClip(const int16_t* pcm, uint32_t samples, uint8_t volume) {
  Note n{0, 0, volume, pcm, samples};
  return xQueueSend(s_queue, &n, 0) == pdTRUE;
}

bool pause(uint16_t durationMs) { return tone(0, durationMs, 0); }

}  // namespace audio
