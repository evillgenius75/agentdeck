#include "mic.h"

#include <Arduino.h>
#include <ESP_I2S.h>
#include <Wire.h>
#include <es7210.h>
#include <esp_heap_caps.h>

#include "../board/pins.h"
#include "../core/adpcm.h"
#include "../board/watchdog.h"
#include "../storage/logger.h"

namespace audio::mic {

static constexpr uint32_t kRate = 16000;
static constexpr size_t kFrame = kRate / 50;  // 20 ms
static constexpr size_t kMaxSamples = kRate * core::Endpointer::kMaxMs / 1000;
// ADPCM buffer for kMaxSamples: whole 256-byte blocks of 505 samples (~240 KB).
static constexpr size_t kBufBytes =
    (kMaxSamples + core::AdpcmEncoder::kSamplesPerBlock - 1) / core::AdpcmEncoder::kSamplesPerBlock *
    core::AdpcmEncoder::kBlockBytes;
// ES7210 outputs MIC1 on the left slot and MIC2 on the right (no TDM). MIC1
// is the one that hears you (mic_test: speech 66 vs 6 on MIC2).
static constexpr int kChannel = 0;

static I2SClass s_i2s;
static bool s_present = false;
static bool s_codecOn = false;
static uint8_t* s_buf = nullptr;  // PSRAM ADPCM, only while recording/held
static core::AdpcmEncoder s_enc;
static volatile size_t s_bytes = 0;
static volatile State s_state = State::Off;
static volatile bool s_stopReq = false;
static volatile size_t s_count = 0;
static volatile uint16_t s_level = 0;
static volatile uint32_t s_elapsed = 0;
static volatile bool s_heard = false;
static volatile core::Endpointer::Stop s_reason = core::Endpointer::Stop::None;
static TaskHandle_t s_task = nullptr;

static bool codec(bool on) {
  // Init and gains as in LilyGO T-Deck @ 9aac147 examples/UnitTest/UnitTest.ino.
  esp_err_t r = ESP_OK;
  if (on) {
    audio_hal_codec_config_t cfg = {};
    cfg.adc_input = AUDIO_HAL_ADC_INPUT_ALL;
    cfg.codec_mode = AUDIO_HAL_CODEC_MODE_ENCODE;
    cfg.i2s_iface.mode = AUDIO_HAL_MODE_SLAVE;
    cfg.i2s_iface.fmt = AUDIO_HAL_I2S_NORMAL;
    cfg.i2s_iface.samples = AUDIO_HAL_16K_SAMPLES;
    cfg.i2s_iface.bits = AUDIO_HAL_BIT_LENGTH_16BITS;
    r |= es7210_adc_init(&Wire, &cfg);
    r |= es7210_adc_config_i2s(cfg.codec_mode, &cfg.i2s_iface);
    // LilyGO's UnitTest uses 6 dB, but speech then measured only ~66 RMS on
    // MIC1 (silence ~6). 30 dB (+24 dB, ~16x) puts speech near 1000, well
    // above core::Endpointer's threshold, and gives Whisper a cleaner signal.
    r |= es7210_adc_set_gain((es7210_input_mics_t)(ES7210_INPUT_MIC1 | ES7210_INPUT_MIC2), GAIN_30DB);
    r |= es7210_adc_ctrl_state(cfg.codec_mode, AUDIO_HAL_CTRL_START);
  } else {
    r |= es7210_adc_ctrl_state(AUDIO_HAL_CODEC_MODE_ENCODE, AUDIO_HAL_CTRL_STOP);
  }
  s_codecOn = on;
  return r == ESP_OK;
}

static bool i2sOn() {
  s_i2s.setPins(BOARD_ES7210_SCK, BOARD_ES7210_LRCK, -1, BOARD_ES7210_DIN, BOARD_ES7210_MCLK);
  s_i2s.setTimeout(100);
  return s_i2s.begin(I2S_MODE_STD, kRate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
}

static void task(void*) {
  static int16_t frame[kFrame * 2];  // stereo
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    core::Endpointer ep;
    static int16_t mono[kFrame];
    s_count = 0;
    s_enc.begin(s_buf, kBufBytes);
    s_reason = core::Endpointer::Stop::None;
    while (!s_stopReq) {
      size_t got = s_i2s.readBytes((char*)frame, sizeof(frame));
      size_t n = got / 4;  // stereo frames
      if (!n) continue;
      size_t room = kMaxSamples - s_count;
      if (n > room) n = room;
      for (size_t i = 0; i < n; i++) mono[i] = frame[i * 2 + kChannel];
      s_enc.add(mono, n);
      s_count += n;
      auto st = ep.feed(mono, n, (uint32_t)(n * 1000 / kRate));
      s_level = ep.level();
      s_elapsed = ep.elapsedMs();
      s_heard = ep.heardSpeech();
      if (st != core::Endpointer::Stop::None || s_count >= kMaxSamples) {
        s_reason = st == core::Endpointer::Stop::None ? core::Endpointer::Stop::MaxLength : st;
        break;
      }
    }
    s_i2s.end();
    s_bytes = s_enc.finish();
    s_level = 0;
    s_state = State::Stopped;
  }
}

static bool s_discard = false;  // free the buffer once the recording stops

bool begin() {
  Wire.beginTransmission(ES7210_ADDR);
  if (Wire.endTransmission() != 0) {
    logger::printf("[mic] ES7210 not found; voice input disabled");
    return false;
  }
  if (!codec(true)) logger::printf("[mic] ES7210 init reported an error");
  codec(false);  // powered down until a recording starts
  xTaskCreatePinnedToCore(task, "mic", 4096, nullptr, 4, &s_task, 0);
  s_present = true;
  s_state = State::Idle;
  logger::printf("[mic] ES7210 at 0x%02X", ES7210_ADDR);
  return true;
}

bool present() { return s_present; }

bool start() {
  if (!s_present || s_state != State::Idle || s_discard) return false;
  s_buf = (uint8_t*)heap_caps_malloc(kBufBytes, MALLOC_CAP_SPIRAM);
  if (!s_buf) {
    logger::printf("[mic] no PSRAM for the recording buffer");
    return false;
  }
  if (!codec(true) || !i2sOn()) {
    logger::printf("[mic] start failed");
    codec(false);
    heap_caps_free(s_buf);
    s_buf = nullptr;
    return false;
  }
  s_bytes = 0;
  s_stopReq = false;
  s_elapsed = 0;
  s_heard = false;
  s_state = State::Recording;
  xTaskNotifyGive(s_task);
  return true;
}

void stop() {
  if (s_state == State::Recording) s_stopReq = true;
}

State state() { return s_state; }
core::Endpointer::Stop stopReason() { return s_reason; }
bool heardSpeech() { return s_heard; }
uint16_t level() { return s_level; }
uint32_t elapsedMs() { return s_elapsed; }
const uint8_t* data() { return s_buf; }
size_t bytes() { return s_state == State::Stopped ? s_bytes : 0; }
size_t sampleCount() { return s_state == State::Stopped ? s_count : 0; }

void release() {
  if (s_state != State::Stopped) return;
  heap_caps_free(s_buf);
  s_buf = nullptr;
  s_state = State::Idle;
}

void discard() {
  if (s_state == State::Recording) {
    s_stopReq = true;
    s_discard = true;
  } else {
    release();
  }
}

void poll() {
  if (s_discard && s_state == State::Stopped) {
    s_discard = false;
    release();
  }
  if (s_codecOn && s_state != State::Recording) codec(false);
}

bool testLevels(uint32_t ms, uint16_t& left, uint16_t& right) {
  if (!s_present || s_state != State::Idle) return false;
  if (!codec(true) || !i2sOn()) {
    codec(false);
    return false;
  }
  static int16_t frame[kFrame * 2];
  uint64_t sl = 0, sr = 0, n = 0;
  uint32_t until = millis() + ms;
  bool first = true;
  while ((int32_t)(millis() - until) < 0) {
    watchdog::feed();  // runs on the loop task for up to 10 s
    size_t got = s_i2s.readBytes((char*)frame, sizeof(frame)) / 4;
    if (first) {  // skip the first frame while the ADC settles
      first = false;
      continue;
    }
    for (size_t i = 0; i < got; i++) {
      sl += (int64_t)frame[i * 2] * frame[i * 2];
      sr += (int64_t)frame[i * 2 + 1] * frame[i * 2 + 1];
    }
    n += got;
  }
  s_i2s.end();
  codec(false);
  left = n ? (uint16_t)sqrt((double)sl / n) : 0;
  right = n ? (uint16_t)sqrt((double)sr / n) : 0;
  return true;
}

}  // namespace audio::mic
