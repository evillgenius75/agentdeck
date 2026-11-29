// Load/save the device config: /agentdeck/config.json on SD, mirrored to NVS
// so the device boots without a card (FR-8.1).
#pragma once
#include "../core/config.h"

namespace config_store {

enum class Source { Sd, Nvs, Defaults };

// Load into cfg. Generates and saves a token if none exists (FR-8.3).
Source load(core::Config& cfg);

// Save to SD (if mounted) and NVS. Returns true if at least NVS succeeded.
// Bumps cfg.gen, then writes both copies. Returns the NVS result; lastSdOk()
// says whether the SD copy was written too (M-3).
bool save(core::Config& cfg);
bool lastSdOk();

const char* sourceName(Source s);

// Factory reset: delete the config from SD and NVS. The next boot starts
// from defaults (new token, no networks).
void erase();

}  // namespace config_store
