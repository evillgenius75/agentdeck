#include "alerts.h"

#include <Arduino.h>
#include <SD.h>
#include <esp_heap_caps.h>
#include <time.h>

#include "../audio/audio.h"
#include "../board/board.h"
#include "../core/wav.h"
#include "../storage/logger.h"
#include "../storage/sdcard.h"
#include "state.h"

namespace alerts {

using core::Alert;

static constexpr size_t kMaxClipBytes = 4 * audio::kSampleRate * 2;  // 4 s

struct Clip {
  int16_t* pcm = nullptr;
  uint32_t samples = 0;
};
static Clip s_clips[5];  // indexed by Alert

static void loadClip(Alert a) {
  char path[48];
  snprintf(path, sizeof(path), "/agentdeck/tones/%s.wav", core::alertName(a));
  xSemaphoreTake(board::spiMutex(), portMAX_DELAY);
  File f = SD.open(path, FILE_READ);
  size_t size = f ? f.size() : 0;
  uint8_t* buf = nullptr;
  if (f && size > 44 && size <= kMaxClipBytes + 1024) {
    buf = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (buf && f.read(buf, size) != size) {
      free(buf);
      buf = nullptr;
    }
  }
  if (f) f.close();
  xSemaphoreGive(board::spiMutex());
  if (!f) return;  // no file: built-in tone, nothing to log

  core::WavInfo w;
  if (buf && core::parseWav(buf, size, &w) && w.sampleRate == audio::kSampleRate && w.channels == 1 &&
      w.bitsPerSample == 16) {
    // Move the samples to the front so they are 2-byte aligned.
    memmove(buf, buf + w.dataOffset, w.dataBytes);
    s_clips[(int)a].pcm = (int16_t*)buf;
    s_clips[(int)a].samples = w.dataBytes / 2;
    logger::printf("[alerts] %s: %s (%u ms)\n", core::alertName(a), path,
                  (unsigned)(w.dataBytes / 2 * 1000 / audio::kSampleRate));
    return;
  }
  free(buf);
  logger::printf("[alerts] %s: %s ignored (need 16 kHz mono 16-bit PCM, <= 4 s); using built-in tone\n",
                core::alertName(a), path);
}

void begin() {
  if (sdcard::status() != sdcard::Status::Ok) return;
  for (Alert a : {Alert::Done, Alert::Error, Alert::Waiting, Alert::Approval}) loadClip(a);
}

uint8_t volumePercent(core::Volume v) {
  switch (v) {
    case core::Volume::Low: return 25;
    case core::Volume::Medium: return 55;
    case core::Volume::High: return 100;
    default: return 0;
  }
}

static uint8_t volumePct() { return volumePercent(app::config().volume); }

bool inQuietHours() {
  if (!app::epochNow()) return false;  // unknown time: never silence
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  auto& c = app::config();
  return core::inQuietHours(c.quietStartMin, c.quietEndMin, lt.tm_hour * 60 + lt.tm_min);
}

bool soundAllowed() { return volumePct() > 0 && !app::muted() && !inQuietHours(); }

const char* source(Alert a) { return s_clips[(int)a].pcm ? "wav" : "built-in"; }

bool play(Alert a) {
  if (a == Alert::None || !soundAllowed()) return false;
  uint8_t v = volumePct();
  const Clip& c = s_clips[(int)a];
  if (c.pcm) return audio::playClip(c.pcm, c.samples, v);
  switch (a) {
    case Alert::Waiting:  // two short beeps
      audio::tone(880, 120, v);
      audio::pause(90);
      audio::tone(880, 120, v);
      break;
    case Alert::Approval:  // three rising beeps
      audio::tone(660, 110, v);
      audio::pause(60);
      audio::tone(880, 110, v);
      audio::pause(60);
      audio::tone(1175, 160, v);
      break;
    case Alert::Done:  // one soft chime
      audio::tone(1047, 80, v * 6 / 10);
      audio::tone(1568, 260, v * 4 / 10);
      break;
    case Alert::Error:  // one low tone
      audio::tone(220, 450, v);
      break;
    default:
      break;
  }
  return true;
}

}  // namespace alerts
