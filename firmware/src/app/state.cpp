#include <atomic>
#include "state.h"

#include <esp_heap_caps.h>
#include <new>
#include <time.h>

namespace app {

static core::SessionStore* s_store = nullptr;
static core::ApprovalQueue* s_approvals = nullptr;
static SemaphoreHandle_t s_mutex = nullptr;
static QueueHandle_t s_changes = nullptr;
static core::Config s_config;

void begin() {
  // Session store lives in PSRAM (PRD memory constraint).
  void* mem = heap_caps_malloc(sizeof(core::SessionStore), MALLOC_CAP_SPIRAM);
  if (!mem) mem = malloc(sizeof(core::SessionStore));
  s_store = new (mem) core::SessionStore();
  void* amem = heap_caps_malloc(sizeof(core::ApprovalQueue), MALLOC_CAP_SPIRAM);
  if (!amem) amem = malloc(sizeof(core::ApprovalQueue));
  s_approvals = new (amem) core::ApprovalQueue();
  s_mutex = xSemaphoreCreateMutex();
  s_changes = xQueueCreate(32, sizeof(Change));
}

core::SessionStore& storeUnsafe() { return *s_store; }
core::ApprovalQueue& approvalsUnsafe() { return *s_approvals; }
SemaphoreHandle_t storeMutex() { return s_mutex; }

void notify(Change c) { xQueueSend(s_changes, &c, 0); }

bool waitChange(Change* out, uint32_t timeoutMs) {
  return xQueueReceive(s_changes, out, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
}

core::Config& config() { return s_config; }
static std::atomic<uint32_t> s_configGen{1};
uint32_t configGen() { return s_configGen.load(); }
void bumpConfigGen() { s_configGen++; }
static std::atomic<uint32_t> s_loops{0}, s_loopMax{0};
void noteLoop(uint32_t ms) {
  s_loops++;
  if (ms > s_loopMax.load()) s_loopMax = ms;
}
uint32_t loopCount() { return s_loops.load(); }
uint32_t loopMaxMs() { return s_loopMax.load(); }

uint32_t epochNow() {
  time_t t = time(nullptr);
  // Before NTP sync the RTC starts near 1970.
  return t > 1700000000 ? (uint32_t)t : 0;
}

static volatile uint32_t s_muteUntil = 0;
static volatile bool s_muted = false;

void muteFor(uint32_t ms) {
  s_muteUntil = millis() + ms;
  s_muted = true;
}

void unmute() { s_muted = false; }

bool muted() {
  if (s_muted && (int32_t)(millis() - s_muteUntil) >= 0) s_muted = false;
  return s_muted;
}

}  // namespace app
