#include "ota.h"

#include "../net/portal.h"

#include <Arduino.h>
#include <atomic>
#include <MD5Builder.h>
#include <Preferences.h>
#include <esp_ota_ops.h>

#include "../api/server.h"
#include "../net/wifi_manager.h"
#include "state.h"
#include "../storage/logger.h"

// Keep a new image in "pending verify" until loop() decides it is healthy
// (the Arduino core otherwise marks it valid at boot). Overrides a weak C symbol.
extern "C" bool verifyRollbackLater() { return true; }

namespace ota {

static constexpr const char* kNvsNs = "agentdeck-ota";
static constexpr const char* kDecisionLog = "/agentdeck/logs/decisions.jsonl";

static SemaphoreHandle_t s_mutex;
static core::OtaFlow s_flow;
static esp_ota_handle_t s_handle = 0;
static const esp_partition_t* s_target = nullptr;
static MD5Builder s_md5;
static char s_wantMd5[33] = "";
static size_t s_written = 0;
static bool s_writeError = false;
static uint32_t s_lastChunkMs = 0;
static constexpr uint32_t kStallMs = 30000;  // no data this long: abandon the upload
static uint32_t s_restartAt = 0;
static bool s_pending = false;
static char s_rolledBack[core::kOtaVersionLen] = "";
static char s_installed[core::kOtaVersionLen] = "";

// P-5: the UI polls state()/waiting() every pass, while uploadChunk holds the
// mutex across flash writes. Mirror both on every unlock so those reads never wait.
static std::atomic<core::OtaState> s_stateMirror{core::OtaState::Idle};
static std::atomic<bool> s_waitingMirror{false};

struct Lock {
  Lock() { xSemaphoreTake(s_mutex, portMAX_DELAY); }
  ~Lock() {
    s_stateMirror = s_flow.state();
    s_waitingMirror = s_flow.waiting();
    xSemaphoreGive(s_mutex);
  }
};

static void logDecision(const char* version, const char* decision, core::DecidedVia via) {
  char line[160];
  int n = snprintf(line, sizeof(line), "{\"time\":%lu,\"ota\":\"%s\",\"decision\":\"%s\",\"via\":\"%s\"}\n",
                   (unsigned long)app::epochNow(), version, decision,
                   core::viaName(via) ? core::viaName(via) : "timeout");
  if (n > 0) logger::appendRolling(kDecisionLog, line, (size_t)n);
}

void begin() {
  s_mutex = xSemaphoreCreateMutex();
  const esp_partition_t* run = esp_ota_get_running_partition();
  esp_ota_img_states_t st;
  s_pending = run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;

  Preferences p;
  if (p.begin(kNvsNs, false)) {
    String tried = p.getString("try", "");
    if (tried.length() && tried != AGENTDECK_VERSION) {
      // We confirmed an install of `tried`, yet the old image is running: it rolled back.
      snprintf(s_rolledBack, sizeof(s_rolledBack), "%s", tried.c_str());
      p.remove("try");
      logger::printf("[ota] update to %s failed; rolled back to %s", s_rolledBack, AGENTDECK_VERSION);
    }
    p.end();
  }
  logger::printf("[ota] running %s from %s%s", AGENTDECK_VERSION, run ? run->label : "?",
                 s_pending ? " (pending verify)" : "");
}

bool uploadStart(size_t total, const char* version, const char* md5hex, char* err, size_t errLen) {
  if (portal::sessionActive() || portal::starting()) {  // v1.2: don't switch Wi-Fi mode mid-upload
    snprintf(err, errLen, "Wi-Fi sign-in in progress on the device; try again after it.");
    return false;
  }
  Lock l;
  if (!md5hex || strlen(md5hex) != 32) {
    snprintf(err, errLen, "X-Firmware-MD5 header required");
    return false;
  }
  s_target = esp_ota_get_next_update_partition(nullptr);
  if (!s_target) {
    snprintf(err, errLen, "no OTA partition");
    return false;
  }
  if (total == 0 || total > s_target->size) {
    snprintf(err, errLen, "image size %u doesn't fit (max %u)", (unsigned)total, (unsigned)s_target->size);
    return false;
  }
  // Only safe characters: the version ends up in a JSON log line and on screen.
  char ver[core::kOtaVersionLen] = "";
  size_t vn = 0;
  for (const char* c = version ? version : ""; *c && vn + 1 < sizeof(ver); c++)
    if (isalnum((unsigned char)*c) || strchr("._-+", *c)) ver[vn++] = *c;
  ver[vn] = 0;
  if (!s_flow.begin(total, ver)) {
    snprintf(err, errLen, "another update is in progress");
    return false;
  }
  // Sequential writes erase sector by sector, so no long blocking erase here.
  if (esp_ota_begin(s_target, OTA_WITH_SEQUENTIAL_WRITES, &s_handle) != ESP_OK) {
    s_flow.uploaded(false, "esp_ota_begin failed", millis());
    snprintf(err, errLen, "couldn't start writing");
    return false;
  }
  snprintf(s_wantMd5, sizeof(s_wantMd5), "%s", md5hex);
  for (char* c = s_wantMd5; *c; c++) *c = tolower(*c);
  s_md5.begin();
  s_written = 0;
  s_writeError = false;
  s_lastChunkMs = millis();
  logger::printf("[ota] receiving %s (%u bytes) into %s", s_flow.version(), (unsigned)total, s_target->label);
  return true;
}

bool uploadChunk(const uint8_t* data, size_t len) {
  Lock l;
  if (s_flow.state() != core::OtaState::Receiving || s_writeError) return false;
  if (esp_ota_write(s_handle, data, len) != ESP_OK) {
    s_writeError = true;
    return false;
  }
  s_md5.add(data, len);
  s_written += len;
  s_lastChunkMs = millis();
  return true;
}

void uploadFinish() {
  Lock l;
  if (s_flow.state() != core::OtaState::Receiving) return;
  const char* why = nullptr;
  if (s_writeError) why = "flash write failed";
  else if (s_written != s_flow.bytes()) why = "upload incomplete";
  s_md5.calculate();
  if (!why && strcmp(s_md5.toString().c_str(), s_wantMd5) != 0) why = "MD5 mismatch";
  esp_err_t e = esp_ota_end(s_handle);  // validates the image (header, checksum)
  if (!why && e != ESP_OK) why = e == ESP_ERR_OTA_VALIDATE_FAILED ? "not a valid firmware image" : "esp_ota_end failed";
  s_flow.uploaded(why == nullptr, why, millis());
  if (why) logger::printf("[ota] upload of %s rejected: %s", s_flow.version(), why);
  else logger::printf("[ota] %s received and verified; waiting for confirmation on the device", s_flow.version());
}

void uploadAbort(const char* reason) {
  Lock l;
  if (s_flow.state() != core::OtaState::Receiving) return;
  esp_ota_abort(s_handle);
  s_flow.uploaded(false, reason, millis());
  logger::printf("[ota] upload aborted: %s", reason);
}

core::OtaState state() { return s_stateMirror.load(); }

void info(char* version, size_t vlen, size_t* bytes, char* reason, size_t rlen) {
  Lock l;
  if (version) snprintf(version, vlen, "%s", s_flow.version());
  if (bytes) *bytes = s_flow.bytes();
  if (reason) snprintf(reason, rlen, "%s", s_flow.reason());
}

bool waiting() { return s_waitingMirror.load(); }

uint32_t waitingSinceMs() {
  Lock l;
  return s_flow.shownMs();
}

bool confirm(core::DecidedVia via) {
  char version[core::kOtaVersionLen];
  {
    Lock l;
    if (!s_flow.confirm(millis())) return false;
    snprintf(version, sizeof(version), "%s", s_flow.version());
    if (esp_ota_set_boot_partition(s_target) != ESP_OK) {
      s_flow.uploaded(false, "couldn't select the new image", millis());  // no-op unless receiving
      logger::printf("[ota] esp_ota_set_boot_partition failed");
      return false;
    }
  }
  Preferences p;
  if (p.begin(kNvsNs, false)) {
    p.putString("try", version);  // lets the next boot notice a rollback
    p.end();
  }
  logDecision(version, "install", via);
  logger::printf("[ota] installing %s (confirmed via %s); restarting", version, core::viaName(via));
  logger::flush();
  s_restartAt = millis() + 1500;
  if (!s_restartAt) s_restartAt = 1;
  return true;
}

void decline(core::DecidedVia via) {
  char version[core::kOtaVersionLen];
  {
    Lock l;
    if (!s_flow.waiting()) return;
    s_flow.decline();
    snprintf(version, sizeof(version), "%s", s_flow.version());
  }
  logDecision(version, "decline", via);
  logger::printf("[ota] %s declined", version);
}

void loop(uint32_t now) {
  bool timedOut = false;
  char version[core::kOtaVersionLen];
  {
    Lock l;
    bool was = s_flow.waiting();
    s_flow.tick(now);
    timedOut = was && !s_flow.waiting();
    snprintf(version, sizeof(version), "%s", s_flow.version());
  }
  bool stalled = false;
  {
    Lock l;
    stalled = s_flow.state() == core::OtaState::Receiving && (int32_t)(now - s_lastChunkMs) > (int32_t)kStallMs;
  }
  if (stalled) uploadAbort("upload stalled");
  if (timedOut) {
    logDecision(version, "timeout", core::DecidedVia::None);
    logger::printf("[ota] %s not confirmed in time; discarded", version);
  }
  if (s_restartAt && (int32_t)(now - s_restartAt) >= 0) ESP.restart();

  if (s_pending && core::otaHealthy(now, wifi_manager::state() == wifi_manager::State::Connected,
                                    core::OtaSelfCheck{app::loopCount(), app::loopMaxMs(), api::started()})) {
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
      s_pending = false;
      snprintf(s_installed, sizeof(s_installed), "%s", AGENTDECK_VERSION);
      Preferences p;
      if (p.begin(kNvsNs, false)) {
        p.remove("try");
        p.end();
      }
      logger::printf("[ota] %s confirmed healthy; rollback cancelled", AGENTDECK_VERSION);
    }
  }
}

bool pendingVerify() { return s_pending; }

const char* runningPartition() {
  const esp_partition_t* run = esp_ota_get_running_partition();
  return run ? run->label : "?";
}

const char* rolledBackFrom() { return s_rolledBack; }
const char* justInstalled() { return s_installed; }

}  // namespace ota
