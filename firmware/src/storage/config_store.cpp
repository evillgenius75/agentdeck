#include "config_store.h"

#include <Preferences.h>
#include <SD.h>
#include <esp_random.h>

#include "../board/board.h"
#include "sdcard.h"

namespace config_store {

static const char* kDir = "/agentdeck";
static const char* kPath = "/agentdeck/config.json";
static const char* kNvsNs = "agentdeck";
static const char* kNvsKey = "config";

static uint32_t hwRand() { return esp_random(); }

struct BusLock {
  BusLock() { xSemaphoreTake(board::spiMutex(), portMAX_DELAY); }
  ~BusLock() { xSemaphoreGive(board::spiMutex()); }
};

static bool readSd(core::Config& cfg) {
  if (sdcard::status() != sdcard::Status::Ok) return false;
  String json;
  {
    BusLock lock;
    File f = SD.open(kPath, FILE_READ);
    if (!f) return false;
    if (f.size() > 8192) {
      f.close();
      return false;
    }
    json = f.readString();
    f.close();
  }
  return core::parseConfig(json.c_str(), json.length(), cfg);
}

static bool readNvs(core::Config& cfg) {
  Preferences p;
  if (!p.begin(kNvsNs, true)) return false;
  String json = p.getString(kNvsKey, "");
  p.end();
  if (json.isEmpty()) return false;
  return core::parseConfig(json.c_str(), json.length(), cfg);
}

static bool writeNvs(const char* json) {
  Preferences p;
  if (!p.begin(kNvsNs, false)) return false;
  bool ok = p.putString(kNvsKey, json) > 0;
  p.end();
  return ok;
}

static bool writeSd(const char* json) {
  if (sdcard::status() != sdcard::Status::Ok) return false;
  BusLock lock;
  if (!SD.exists(kDir)) SD.mkdir(kDir);
  // Write to a temp file and rename so a power cut can't leave a half file.
  String tmp = String(kPath) + ".tmp";
  File f = SD.open(tmp, FILE_WRITE);
  if (!f) return false;
  size_t n = f.print(json);
  f.close();
  if (n != strlen(json)) return false;
  SD.remove(kPath);
  return SD.rename(tmp, kPath);
}

Source load(core::Config& cfg) {
  Source src;
  if (readSd(cfg)) src = Source::Sd;
  else if (readNvs(cfg)) src = Source::Nvs;
  else {
    core::setDefaults(cfg);
    src = Source::Defaults;
  }

  bool dirty = false;
  if (!cfg.token[0]) {
    core::generateToken(cfg.token, hwRand);
    dirty = true;
  }
  // Keep both copies in step: a card edited on a PC updates NVS, and a fresh
  // card gets the NVS config written to it.
  if (dirty || src != Source::Sd) save(cfg);
  else {
    char buf[2048];
    if (core::serializeConfig(cfg, buf, sizeof(buf), false)) writeNvs(buf);
  }
  return src;
}

bool save(const core::Config& cfg) {
  char buf[2048];
  if (!core::serializeConfig(cfg, buf, sizeof(buf), true)) return false;
  writeSd(buf);
  return writeNvs(buf);
}

const char* sourceName(Source s) {
  switch (s) {
    case Source::Sd: return "SD";
    case Source::Nvs: return "NVS";
    case Source::Defaults: return "defaults";
  }
  return "?";
}

void erase() {
  {
    Preferences p;
    if (p.begin(kNvsNs, false)) {
      p.remove(kNvsKey);
      p.end();
    }
  }
  if (sdcard::status() == sdcard::Status::Ok) {
    BusLock lock;
    SD.remove(kPath);
  }
}

}  // namespace config_store
