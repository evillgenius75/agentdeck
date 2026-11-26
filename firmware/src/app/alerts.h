// Alert sounds (PRD FR-5.1, FR-5.4, FR-5.5): WAV clips from the SD card with
// built-in tone fallbacks, honouring volume, mute and quiet hours.
#pragma once
#include "../core/alerts.h"
#include "../core/config.h"

namespace alerts {

// Load /agentdeck/tones/<name>.wav (16 kHz, mono, 16-bit PCM, <= 4 s) into
// PSRAM for each alert. Missing or invalid files fall back to built-in tones.
void begin();

// True if sound is currently allowed (volume not off, not muted, not in quiet hours).
bool soundAllowed();

// Speaker level (0..100) for a volume setting.
uint8_t volumePercent(core::Volume v);
bool inQuietHours();

// Play the alert's sound if allowed. Returns true if something was queued.
bool play(core::Alert a);

// "wav" or "built-in" for the given alert (for logs / the info screen).
const char* source(core::Alert a);

}  // namespace alerts
