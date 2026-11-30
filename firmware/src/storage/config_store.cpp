#include "config_store.h"

#include <Preferences.h>
#include <SD.h>
#include <esp_random.h>

#include <memory>

#include "../app/state.h"
#include "../board/board.h"
#include "logger.h"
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
  std::unique_ptr<core::Config> other(new core::Config());  // boot only: heap, not stack or .bss
  core::Config& sd = *other;
  bool sdOk = readSd(sd);
  bool nvsOk = readNvs(cfg);
  // v1.5.0 (re-audit N-7): secrets (Wi-Fi passwords, pairing token, relay
  // URL/token) come from NVS only. The SD card copy can change preferences
  // (when it is at least as new: editing it on a PC still works), but a card
  // can no longer plant networks, tokens or a relay.
  switch (core::pickConfigCopy(sdOk, sd.gen, nvsOk, cfg.gen)) {
    case 1:
      if (!nvsOk) {
        core::setDefaults(cfg);
        logger::printf("[config] no NVS copy: preferences from SD, secrets from it ignored");
      }
      core::applyPreferences(cfg, sd);
      if (sd.gen > cfg.gen) cfg.gen = sd.gen;
      src = Source::Sd;
      break;
    case 2:
      if (sdOk) logger::printf("[config] SD copy is older (gen %lu < %lu); using NVS", (unsigned long)sd.gen,
                               (unsigned long)cfg.gen);
      src = Source::Nvs;
      break;
    default:
      core::setDefaults(cfg);
      src = Source::Defaults;
  }
  bool sdHasSecrets = sdOk && core::hasSecrets(sd);
  if (sdHasSecrets) logger::printf("[config] removing secrets from the SD copy (kept in NVS)");

  bool dirty = false;
  if (!cfg.token[0]) {
    core::generateToken(cfg.token, hwRand);
    dirty = true;
  }
  // Keep both copies in step: a card edited on a PC updates NVS, a fresh card
  // gets the (secret-free) config written to it, and an old card loses its secrets.
  if (dirty || src != Source::Sd || sdHasSecrets) save(cfg);
  else {
    char buf[2048];
    if (core::serializeConfig(cfg, buf, sizeof(buf), false)) writeNvs(buf);
  }
  return src;
}

static bool s_lastSdOk = true;
bool lastSdOk() { return s_lastSdOk; }

bool save(core::Config& cfg) {
  app::bumpConfigGen();
  cfg.gen++;
  char buf[2048];
  // The SD card gets no secrets (N-7); NVS gets everything.
  if (!core::serializeConfig(cfg, buf, sizeof(buf), true, false)) return false;
  s_lastSdOk = sdcard::status() != sdcard::Status::Ok || writeSd(buf);  // no card: nothing to fail
  if (!s_lastSdOk) logger::printf("[config] SD copy NOT written (NVS copy is newer)");
  if (!core::serializeConfig(cfg, buf, sizeof(buf), false, true)) return false;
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
