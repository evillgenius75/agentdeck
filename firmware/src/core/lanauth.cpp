#include "lanauth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace core {

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

Sha256::Sha256() {
  static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memcpy(h_, init, sizeof(h_));
}

void Sha256::block(const uint8_t* p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
    uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256::update(const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  bytes_ += len;
  while (len) {
    size_t take = 64 - n_ < len ? 64 - n_ : len;
    memcpy(buf_ + n_, p, take);
    n_ += take;
    p += take;
    len -= take;
    if (n_ == 64) {
      block(buf_);
      n_ = 0;
    }
  }
}

void Sha256::finish(uint8_t out[32]) {
  uint64_t bits = bytes_ * 8;
  uint8_t pad = 0x80;
  update(&pad, 1);
  uint8_t zero = 0;
  while (n_ != 56) update(&zero, 1);
  uint8_t len[8];
  for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
  update(len, 8);
  for (int i = 0; i < 8; i++) {
    out[4 * i] = h_[i] >> 24;
    out[4 * i + 1] = h_[i] >> 16;
    out[4 * i + 2] = h_[i] >> 8;
    out[4 * i + 3] = h_[i];
  }
}

static void toHex(const uint8_t* d, size_t n, char* out) {
  static const char* hx = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[2 * i] = hx[d[i] >> 4];
    out[2 * i + 1] = hx[d[i] & 15];
  }
  out[2 * n] = 0;
}

void sha256Hex(const void* data, size_t len, char out[65]) {
  Sha256 s;
  s.update(data, len);
  uint8_t d[32];
  s.finish(d);
  toHex(d, 32, out);
}

void hmacSha256Hex(const char* key, const char* msg, size_t msgLen, char out[65]) {
  uint8_t k[64] = {0};
  size_t kl = strlen(key);
  if (kl > 64) {
    Sha256 s;
    s.update(key, kl);
    s.finish(k);
  } else {
    memcpy(k, key, kl);
  }
  uint8_t ipad[64], opad[64];
  for (int i = 0; i < 64; i++) {
    ipad[i] = k[i] ^ 0x36;
    opad[i] = k[i] ^ 0x5c;
  }
  uint8_t inner[32], outer[32];
  Sha256 a;
  a.update(ipad, 64);
  a.update(msg, msgLen);
  a.finish(inner);
  Sha256 b;
  b.update(opad, 64);
  b.update(inner, 32);
  b.finish(outer);
  toHex(outer, 32, out);
}

bool equalConstTime(const char* a, const char* b, size_t n) {
  uint8_t diff = 0;
  for (size_t i = 0; i < n; i++) diff |= (uint8_t)a[i] ^ (uint8_t)b[i];
  return diff == 0;
}

static bool isHex(const char* s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool parseSignedAuth(const char* h, SignedAuth& out) {
  out = SignedAuth{};
  if (!h || strncmp(h, "AgentDeck ts=", 13) != 0) return false;
  const char* p = h + 13;
  char* end = nullptr;
  unsigned long ts = strtoul(p, &end, 10);
  if (end == p || end - p > 10 || strncmp(end, ",nonce=", 7) != 0) return false;
  p = end + 7;
  if (strlen(p) < kNonceLen + 5 || !isHex(p, kNonceLen) || strncmp(p + kNonceLen, ",sig=", 5) != 0) return false;
  memcpy(out.nonce, p, kNonceLen);
  p += kNonceLen + 5;
  if (strlen(p) != kSigHexLen || !isHex(p, kSigHexLen)) return false;
  memcpy(out.sig, p, kSigHexLen);
  out.ts = (uint32_t)ts;
  return true;
}

bool requestSigningString(const char* method, const char* path, const SignedAuth& a, const char* bodySha,
                          char* out, size_t cap) {
  int n = snprintf(out, cap, "%s\n%s\n%lu\n%s\n%s", method, path, (unsigned long)a.ts, a.nonce, bodySha);
  return n > 0 && (size_t)n < cap;
}

AuthResult verifyRequest(const char* token, const char* header, const char* method, const char* path,
                         const char* bodySha, uint32_t epochNow, SignedAuth* outAuth) {
  SignedAuth a;
  if (!token || !*token || !parseSignedAuth(header, a)) return AuthResult::BadHeader;
  char msg[384], want[65];
  if (!requestSigningString(method, path, a, bodySha, msg, sizeof(msg))) return AuthResult::BadHeader;
  hmacSha256Hex(token, msg, strlen(msg), want);
  if (!equalConstTime(want, a.sig, kSigHexLen)) return AuthResult::BadSig;
  if (epochNow) {
    uint32_t skew = epochNow > a.ts ? epochNow - a.ts : a.ts - epochNow;
    if (skew > kMaxClockSkewS) return AuthResult::Stale;
  }
  if (outAuth) *outAuth = a;
  return AuthResult::Ok;
}

void decisionSig(const char* token, const char* id, const char* decision, const char* pollNonce,
                 const char* createNonce, char out[65]) {
  char msg[192];
  int n = snprintf(msg, sizeof(msg), "decision\n%s\n%s\n%s\n%s", id, decision, pollNonce,
                   createNonce ? createNonce : "");
  if (n < 0 || (size_t)n >= sizeof(msg)) n = sizeof(msg) - 1;
  hmacSha256Hex(token, msg, (size_t)n, out);
}

void createdSig(const char* token, const char* id, const char* createNonce, char out[65]) {
  char msg[96];
  int n = snprintf(msg, sizeof(msg), "created\n%s\n%s", id, createNonce ? createNonce : "");
  if (n < 0 || (size_t)n >= sizeof(msg)) n = sizeof(msg) - 1;
  hmacSha256Hex(token, msg, (size_t)n, out);
}

bool NonceRing::replayed(const char* nonce, uint32_t ts) const {
  if (floor_ && ts <= floor_) return true;  // the evicted entry itself may have this second
  for (auto& r : ring_)
    if (r[0] && strncmp(r, nonce, kNonceLen) == 0) return true;
  return false;
}

void NonceRing::add(const char* nonce, uint32_t ts) {
  if (ring_[next_][0]) raiseFloor(ts_[next_]);  // evicted: older requests can't be checked any more
  memcpy(ring_[next_], nonce, kNonceLen);
  ring_[next_][kNonceLen] = 0;
  ts_[next_] = ts;
  next_ = (next_ + 1) % kNonceRing;
}

}  // namespace core
