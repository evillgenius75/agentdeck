// v1.4.4 (audit S-3 / SEC-1): signed requests and decisions on the LAN.
// Pure C++ (own SHA-256/HMAC), so the native tests check it against the
// Python hook's vectors.
//
// Request:  Authorization: AgentDeck ts=<unix>,nonce=<16 hex>,sig=<64 hex>
//           sig = HMAC-SHA256(token, METHOD\npath\nts\nnonce\nsha256hex(body))
// Decision: X-AgentDeck-Sig: HMAC-SHA256(token, "decision\n"+id+"\n"+decision+"\n"+nonce)
// The token itself never crosses the network.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

constexpr size_t kNonceLen = 16;       // hex chars
constexpr size_t kSigHexLen = 64;
constexpr uint32_t kMaxClockSkewS = 120;
constexpr size_t kNonceRing = 64;

class Sha256 {
 public:
  Sha256();
  void update(const void* data, size_t len);
  void finish(uint8_t out[32]);

 private:
  void block(const uint8_t* p);
  uint32_t h_[8];
  uint8_t buf_[64];
  uint64_t bytes_ = 0;
  size_t n_ = 0;
};

void sha256Hex(const void* data, size_t len, char out[65]);
// HMAC-SHA256 of `msg` with `key`, as 64 lowercase hex chars + NUL.
void hmacSha256Hex(const char* key, const char* msg, size_t msgLen, char out[65]);
bool equalConstTime(const char* a, const char* b, size_t n);

struct SignedAuth {
  uint32_t ts;
  char nonce[kNonceLen + 1];
  char sig[kSigHexLen + 1];
};

// Parses "AgentDeck ts=..,nonce=..,sig=..". False for anything else
// (including the old "Bearer" scheme).
bool parseSignedAuth(const char* header, SignedAuth& out);

// The string the request signature covers. Returns false if it doesn't fit.
bool requestSigningString(const char* method, const char* path, const SignedAuth& a, const char* bodySha256Hex,
                          char* out, size_t cap);

// Checks a request: signature (needs the body's SHA-256), then the clock
// (only when epochNow != 0, i.e. NTP synced). Doesn't touch the nonce ring.
enum class AuthResult : uint8_t { Ok, BadHeader, BadSig, Stale, Replay };
AuthResult verifyRequest(const char* token, const char* header, const char* method, const char* path,
                         const char* bodySha256Hex, uint32_t epochNow, SignedAuth* outAuth);

// The decision signature (64 hex + NUL).
void decisionSig(const char* token, const char* id, const char* decision, const char* nonce, char out[65]);

// Rejects a nonce seen recently. Only valid (signed) requests are added, so
// an attacker can't flush it.
class NonceRing {
 public:
  bool seen(const char* nonce) const;
  void add(const char* nonce);

 private:
  char ring_[kNonceRing][kNonceLen + 1] = {};
  size_t next_ = 0;
};

}  // namespace core
