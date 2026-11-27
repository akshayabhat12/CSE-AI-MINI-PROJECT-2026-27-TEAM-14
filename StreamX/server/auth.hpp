// Accounts and login (security). Header-only, no external crypto library.
//  - Passwords are never stored: PBKDF2-HMAC-SHA256 with a random salt per user and many iterations.
//  - A login creates a random 256-bit token kept in memory; the browser gets it in an HttpOnly cookie.
//  - Failed logins are throttled per username.
// NOTE: over plain HTTP the password travels unencrypted. For real use put the server behind HTTPS (a reverse proxy).
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "util.hpp"

namespace auth {

// ------------------------------------------------------------------ SHA-256 / HMAC / PBKDF2
class Sha256 {
 public:
  Sha256() { reset(); }
  void reset() {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, iv, sizeof h_); len_ = 0; fill_ = 0;
  }
  void update(const uint8_t* p, size_t n) {
    len_ += n;
    while (n) {
      size_t k = std::min(n, (size_t)64 - fill_);
      std::memcpy(buf_ + fill_, p, k); fill_ += k; p += k; n -= k;
      if (fill_ == 64) { block(buf_); fill_ = 0; }
    }
  }
  std::array<uint8_t, 32> finish() {
    uint64_t bits = len_ * 8;
    uint8_t pad = 0x80; update(&pad, 1);
    uint8_t z = 0; while (fill_ != 56) update(&z, 1);
    uint8_t lb[8]; for (int i = 0; i < 8; ++i) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
    update(lb, 8);
    std::array<uint8_t, 32> out;
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) out[i * 4 + j] = (uint8_t)(h_[i] >> (24 - 8 * j));
    return out;
  }
 private:
  static uint32_t rr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void block(const uint8_t* p) {
    static const uint32_t K[64] = {
      0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
      0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
      0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
      0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rr(w[i - 15], 7) ^ rr(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = rr(w[i - 2], 17) ^ rr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t t1 = h + (rr(e, 6) ^ rr(e, 11) ^ rr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
      uint32_t t2 = (rr(a, 2) ^ rr(a, 13) ^ rr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  }
  uint32_t h_[8]; uint8_t buf_[64]; uint64_t len_; size_t fill_;
};

inline std::array<uint8_t, 32> sha256(const std::string& s) {
  Sha256 h; h.update((const uint8_t*)s.data(), s.size()); return h.finish();
}
inline std::string to_hex(const uint8_t* p, size_t n) {
  static const char* d = "0123456789abcdef"; std::string s;
  for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
  return s;
}
inline std::string from_hex(const std::string& h) {
  std::string out;
  auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0; };
  for (size_t i = 0; i + 1 < h.size(); i += 2) out += (char)(v(h[i]) * 16 + v(h[i + 1]));
  return out;
}

inline std::array<uint8_t, 32> hmac_sha256(const std::string& key, const std::string& msg) {
  uint8_t k[64] = {0};
  if (key.size() > 64) { auto d = sha256(key); std::memcpy(k, d.data(), 32); } else std::memcpy(k, key.data(), key.size());
  uint8_t ipad[64], opad[64];
  for (int i = 0; i < 64; ++i) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
  Sha256 in; in.update(ipad, 64); in.update((const uint8_t*)msg.data(), msg.size()); auto ih = in.finish();
  Sha256 out; out.update(opad, 64); out.update(ih.data(), 32); return out.finish();
}

// PBKDF2-HMAC-SHA256, one 32-byte output block.
inline std::string pbkdf2_hex(const std::string& password, const std::string& salt, int iterations) {
  auto u = hmac_sha256(password, salt + std::string("\0\0\0\1", 4));
  std::array<uint8_t, 32> t = u;
  for (int i = 1; i < iterations; ++i) {
    u = hmac_sha256(password, std::string((const char*)u.data(), 32));
    for (int j = 0; j < 32; ++j) t[j] ^= u[j];
  }
  return to_hex(t.data(), 32);
}

inline std::string random_bytes(size_t n) {
  std::string s(n, '\0');
  FILE* f = std::fopen("/dev/urandom", "rb");
  size_t got = f ? std::fread(&s[0], 1, n, f) : 0;
  if (f) std::fclose(f);
  if (got != n) throw std::runtime_error("no secure random source");
  return s;
}
inline std::string random_hex(size_t n) { std::string b = random_bytes(n); return to_hex((const uint8_t*)b.data(), b.size()); }

inline bool ct_equal(const std::string& a, const std::string& b) {   // constant-time compare
  unsigned diff = a.size() == b.size() ? 0 : 1;
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) diff |= (unsigned char)(a[i] ^ b[i]);
  return diff == 0;
}

// ------------------------------------------------------------------ accounts, sessions, throttle
struct User {
  int id = 0;
  std::string username, salt_hex, hash_hex, role = "viewer", plan = "silver";
  int iterations = 100000;
};

struct SessionInfo {
  int uid = 0;
  std::string username, role, plan;
  Clock::time_point expires;
};

class SessionStore {
 public:
  explicit SessionStore(int ttl_s = 12 * 3600) : ttl_(ttl_s) {}
  std::string create(const User& u) {
    std::string tok = random_hex(32);
    std::lock_guard<std::mutex> lk(m_);
    if (m_map_.size() > 5000) purge();
    m_map_[tok] = SessionInfo{u.id, u.username, u.role, u.plan, Clock::now() + std::chrono::seconds(ttl_)};
    return tok;
  }
  std::optional<SessionInfo> find(const std::string& tok) const {
    if (tok.size() != 64) return std::nullopt;
    std::lock_guard<std::mutex> lk(m_);
    auto it = m_map_.find(tok);
    if (it == m_map_.end()) return std::nullopt;
    if (Clock::now() > it->second.expires) { m_map_.erase(it); return std::nullopt; }
    return it->second;
  }
  void remove(const std::string& tok) { std::lock_guard<std::mutex> lk(m_); m_map_.erase(tok); }
  void set_plan(int uid, const std::string& plan) {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& kv : m_map_) if (kv.second.uid == uid) kv.second.plan = plan;
  }
  int ttl_s() const { return ttl_; }
 private:
  void purge() { auto now = Clock::now(); for (auto it = m_map_.begin(); it != m_map_.end();) it = now > it->second.expires ? m_map_.erase(it) : std::next(it); }
  int ttl_;
  mutable std::mutex m_;
  mutable std::unordered_map<std::string, SessionInfo> m_map_;
};

// 5 failed attempts for one username lock further attempts for 60 s.
class LoginThrottle {
 public:
  bool blocked(const std::string& key) {
    std::lock_guard<std::mutex> lk(m_);
    auto it = f_.find(key);
    if (it == f_.end()) return false;
    if (Clock::now() > it->second.until) { if (Clock::now() > it->second.until + std::chrono::seconds(300)) f_.erase(it); else if (it->second.count >= 5) { it->second.count = 0; } return false; }
    return it->second.count >= 5;
  }
  void fail(const std::string& key) {
    std::lock_guard<std::mutex> lk(m_);
    if (f_.size() > 10000) f_.clear();
    auto& e = f_[key]; ++e.count; e.until = Clock::now() + std::chrono::seconds(60);
  }
  void ok(const std::string& key) { std::lock_guard<std::mutex> lk(m_); f_.erase(key); }
 private:
  struct E { int count = 0; Clock::time_point until{}; };
  std::mutex m_;
  std::unordered_map<std::string, E> f_;
};

inline bool username_ok(const std::string& s) {
  if (s.size() < 3 || s.size() > 32) return false;
  for (unsigned char c : s) if (!(std::isalnum(c) || c == '_' || c == '.' || c == '-')) return false;
  return true;
}
inline bool password_ok(const std::string& s) { return s.size() >= 8 && s.size() <= 128; }

}  // namespace auth
