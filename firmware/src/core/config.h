// Device configuration model and JSON (de)serialisation (PRD FR-8). Pure C++.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

constexpr size_t kMaxNetworks = 5;  // v1.2: home, phone, hotel, airport, club
constexpr size_t kSsidLen = 33;     // 32 + NUL
constexpr size_t kPskLen = 64;      // 63 + NUL
constexpr size_t kTokenLen = 25;    // 24 + NUL (FR-8.3)
constexpr size_t kHostnameLen = 32;
constexpr size_t kTimezoneLen = 64;
constexpr size_t kRelayUrlLen = 128;   // chat relay (M5b)
constexpr size_t kRelayTokenLen = 65;  // up to 64 chars + NUL
constexpr size_t kModelLen = 41;       // v1.4: model alias or id + NUL

enum class Volume : uint8_t { Off, Low, Medium, High };

struct WifiNetwork {
  char ssid[kSsidLen];
  char psk[kPskLen];
  uint32_t lastSuccess;  // monotonically increasing counter; 0 = never
};

struct Config {
  WifiNetwork wifi[kMaxNetworks];
  uint8_t wifiCount;
  char token[kTokenLen];
  char hostname[kHostnameLen];
  char timezone[kTimezoneLen];  // POSIX TZ string, e.g. "CST6CDT,M3.2.0,M11.1.0"
  Volume volume;
  int16_t quietStartMin;  // minutes after midnight, -1 = disabled
  int16_t quietEndMin;
  uint8_t brightness;     // 1..16
  uint16_t screenTimeoutS;
  bool legacyStatusEnabled;
  char relayUrl[kRelayUrlLen];      // e.g. "https://server.tailnet.ts.net", "" = chat off
  char relayToken[kRelayTokenLen];
  bool hubEnabled;  // v1.1: keep a stream open to the relay hub (needs relayUrl)
  char chatModel[kModelLen];  // v1.4: model for chat ("" = the CLI's default)
  char taskModel[kModelLen];  // v1.4: model last used for a task
  uint32_t gen;               // M-3: bumped on every save; the newer of the SD and NVS copies wins
};

// Chat relay settings are accepted only if the URL is http(s) and the token
// is printable ASCII without spaces. Both may be empty (chat disabled).
bool validRelayUrl(const char* url);
// v1.4: a model alias or id: lowercase letters, digits, '.', '-' (or empty).
bool validModel(const char* m);
bool validRelayToken(const char* token);

void setDefaults(Config& c);

// Parse JSON into c (starting from defaults). Unknown fields are ignored and
// invalid values fall back to defaults. Returns false only if the JSON itself
// is malformed.
bool parseConfig(const char* json, size_t len, Config& c);

// M-3: which stored copy to load: 1 = SD, 2 = NVS, 0 = neither. The higher
// gen wins, so a failed SD write can't bring back an older config (or a
// revoked token); a tie goes to SD, so editing the card on a PC still works.
int pickConfigCopy(bool sdOk, uint32_t sdGen, bool nvsOk, uint32_t nvsGen);

// Serialise to JSON. Returns bytes written (0 if buf is too small).
// `withSecrets` false (the SD card copy, v1.5.0 re-audit N-7): no Wi-Fi
// passwords, pairing token or relay URL/token; secrets live in NVS only.
size_t serializeConfig(const Config& c, char* buf, size_t cap, bool pretty = true, bool withSecrets = true);

// v1.5.0 (N-7): copy only the non-secret preferences from `src` (an SD card
// copy) into `dst` (the NVS config). Wi-Fi, tokens and relay stay as they are.
void applyPreferences(Config& dst, const Config& src);
// True if `c` carries any secret (a card written by firmware before 1.5.0).
bool hasSecrets(const Config& c);

// Add or update a network (matched by SSID). Returns false if the list is full.
bool upsertNetwork(Config& c, const char* ssid, const char* psk);

// Mark a network as the most recently successful one.
void markNetworkSuccess(Config& c, uint8_t index);

// Indices of saved networks ordered by most recent success (FR-1.1).
size_t networkOrder(const Config& c, uint8_t* out);

// Fill token with 24 characters from [A-Za-z0-9] using rand32().
void generateToken(char* token, uint32_t (*rand32)());

// "HH:MM" -> minutes, or -1 if invalid.
int16_t parseClock(const char* s);

}  // namespace core
