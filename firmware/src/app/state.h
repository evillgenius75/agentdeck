// Shared application state: the session store behind a mutex, plus a change
// queue the UI task waits on (PRD threading rules).
#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

#include "../core/approvals.h"
#include "../core/config.h"
#include "../core/session_store.h"

namespace app {

enum class Change : uint8_t { Sessions, Network, Config, Approvals, Chat };

void begin();

// Run fn with exclusive access to the store. Keep fn short.
template <typename Fn>
auto withStore(Fn fn) -> decltype(fn(*(core::SessionStore*)nullptr));

// Run fn with exclusive access to sessions and approvals (same mutex).
template <typename Fn>
auto withAll(Fn fn) -> decltype(fn(*(core::SessionStore*)nullptr, *(core::ApprovalQueue*)nullptr));

core::SessionStore& storeUnsafe();
core::ApprovalQueue& approvalsUnsafe();
SemaphoreHandle_t storeMutex();

// Post a change notification (non-blocking; drops if the queue is full,
// since the UI re-reads everything anyway).
void notify(Change c);
// Wait for the next change, up to timeoutMs. Returns false on timeout.
bool waitChange(Change* out, uint32_t timeoutMs);

// Device config (loaded once at boot; mutated only from the main task).
core::Config& config();
// M-5: bumped whenever the config is saved, so background tasks can cache
// what they derive from it (e.g. the hub's parsed URL).
uint32_t configGen();
// M-6 / P-6: loop() timing, for /health and the OTA self-check.
void noteLoop(uint32_t ms);
uint32_t loopCount();
uint32_t loopMaxMs();
void bumpConfigGen();

// Monotonic time for the core module.
inline uint32_t nowMs() { return millis(); }
// Unix time in seconds, or 0 if NTP hasn't synced yet.
uint32_t epochNow();

// Alert mute (FR-7.2 "M"): silences tones until the given monotonic time.
void muteFor(uint32_t ms);
void unmute();
bool muted();

template <typename Fn>
auto withStore(Fn fn) -> decltype(fn(*(core::SessionStore*)nullptr)) {
  struct Lock {
    Lock() { xSemaphoreTake(storeMutex(), portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(storeMutex()); }
  } lock;
  return fn(storeUnsafe());
}

template <typename Fn>
auto withAll(Fn fn) -> decltype(fn(*(core::SessionStore*)nullptr, *(core::ApprovalQueue*)nullptr)) {
  struct Lock {
    Lock() { xSemaphoreTake(storeMutex(), portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(storeMutex()); }
  } lock;
  return fn(storeUnsafe(), approvalsUnsafe());
}

}  // namespace app
