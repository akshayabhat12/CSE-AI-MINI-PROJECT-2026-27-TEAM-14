// WebSocket (RFC 6455) - E2 Computer Networks. Pure functions and a small incremental frame parser: no sockets here,
// so everything can be unit-tested (tests/test_ws.cpp). The server turns an HTTP connection into a WebSocket after
// the Upgrade handshake; TLS (wss://) is terminated by the reverse proxy in front of the server (see deploy/).
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string>

#include "http.hpp"
#include "util.hpp"

namespace ws {

// ---- SHA-1 (only used for the handshake accept key, which RFC 6455 requires; not a security function here)
inline std::array<uint8_t, 20> sha1(const std::string& s) {
  uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE, h3 = 0x10325476, h4 = 0xC3D2E1F0;
  std::string m = s;
  uint64_t bits = (uint64_t)s.size() * 8;
  m.push_back((char)0x80);
  while (m.size() % 64 != 56) m.push_back(0);
  for (int i = 7; i >= 0; --i) m.push_back((char)((bits >> (i * 8)) & 0xFF));
  auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
  for (size_t off = 0; off < m.size(); off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
      w[i] = ((uint32_t)(uint8_t)m[off + i * 4] << 24) | ((uint32_t)(uint8_t)m[off + i * 4 + 1] << 16) |
             ((uint32_t)(uint8_t)m[off + i * 4 + 2] << 8) | (uint32_t)(uint8_t)m[off + i * 4 + 3];
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
      else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
      else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
      else { f = b ^ c ^ d; k = 0xCA62C1D6; }
      uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
  }
  std::array<uint8_t, 20> out{};
  uint32_t hs[5] = {h0, h1, h2, h3, h4};
  for (int i = 0; i < 5; ++i) for (int j = 0; j < 4; ++j) out[i * 4 + j] = (uint8_t)(hs[i] >> (24 - 8 * j));
  return out;
}

inline std::string base64(const uint8_t* p, size_t n) {
  static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? (uint32_t)p[i + 2] : 0);
    o.push_back(T[(v >> 18) & 63]); o.push_back(T[(v >> 12) & 63]);
    o.push_back(i + 1 < n ? T[(v >> 6) & 63] : '='); o.push_back(i + 2 < n ? T[v & 63] : '=');
  }
  return o;
}

// Sec-WebSocket-Accept = base64(sha1(key + GUID))
inline std::string accept_key(const std::string& client_key) {
  auto d = sha1(client_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
  return base64(d.data(), d.size());
}

// A valid client handshake: GET + "Upgrade: websocket" + "Connection: ...upgrade..." + version 13 + a 16-byte key (24 base64 chars).
inline bool is_upgrade(const http::Request& rq) {
  if (rq.method != "GET") return false;
  if (lower(rq.header("upgrade")) != "websocket") return false;
  if (lower(rq.header("connection")).find("upgrade") == std::string::npos) return false;
  if (rq.header("sec-websocket-version") != "13") return false;
  return rq.header("sec-websocket-key").size() == 24;
}

inline std::string handshake_response(const std::string& client_key) {
  return "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
         accept_key(client_key) + "\r\nCache-Control: no-store\r\n\r\n";
}

// Browsers always send Origin on a WebSocket handshake. Because login is a cookie, a page on another site could otherwise open a
// socket with the visitor's cookie (cross-site WebSocket hijacking). Same-origin = the Origin's host[:port] equals the Host header.
// No Origin header = not a browser (curl, the load tester): allowed, since it cannot ride on somebody else's cookie.
inline bool origin_ok(const http::Request& rq) {
  std::string o = rq.header("origin");
  if (o.empty()) return true;
  size_t p = o.find("://");
  std::string auth = p == std::string::npos ? o : o.substr(p + 3);
  return !auth.empty() && lower(auth) == lower(rq.header("host"));
}

enum Opcode : uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

// One frame, server -> client (never masked).
inline std::string encode(uint8_t opcode, const char* p, size_t n, bool fin = true) {
  std::string f;
  f.reserve(n + 10);
  f.push_back((char)((fin ? 0x80 : 0) | (opcode & 0x0F)));
  if (n < 126) f.push_back((char)n);
  else if (n <= 0xFFFF) { f.push_back(126); f.push_back((char)(n >> 8)); f.push_back((char)n); }
  else { f.push_back(127); for (int i = 7; i >= 0; --i) f.push_back((char)(((uint64_t)n >> (i * 8)) & 0xFF)); }
  f.append(p, n);
  return f;
}
inline std::string encode(uint8_t opcode, const std::string& s) { return encode(opcode, s.data(), s.size()); }
inline std::string encode_close(uint16_t code, const std::string& reason = "") {
  std::string pl; pl.push_back((char)(code >> 8)); pl.push_back((char)code); pl += reason.substr(0, 100);
  return encode(Close, pl);
}

// Incremental parser for client -> server frames. Feed bytes, then call next() until it stops returning Message.
// Joins fragmented messages. Enforces what RFC 6455 requires of a server: client frames must be masked, control frames
// are short and not fragmented, reserved bits are zero, and a message larger than `max_message` is refused (1009).
class Parser {
 public:
  explicit Parser(size_t max_message = 1 << 20) : max_(max_message) {}
  struct Message { uint8_t opcode = 0; std::string payload; };
  enum class Result { NeedMore, Message, Error };

  void feed(const char* p, size_t n) { buf_.append(p, n); }
  size_t buffered() const { return buf_.size(); }
  uint16_t error_code() const { return err_; }   // valid after Result::Error: 1002 protocol error, 1007 bad text, 1009 too big

  Result next(Message& out) {
    for (;;) {
      if (buf_.size() < 2) return Result::NeedMore;
      const uint8_t b0 = (uint8_t)buf_[0], b1 = (uint8_t)buf_[1];
      const bool fin = b0 & 0x80, masked = b1 & 0x80;
      const uint8_t op = b0 & 0x0F;
      if (b0 & 0x70) return fail(1002);                                     // reserved bits (no extensions are negotiated)
      if (!masked) return fail(1002);                                       // client frames MUST be masked
      uint64_t len = b1 & 0x7F;
      size_t hdr = 2;
      if (len == 126) { if (buf_.size() < 4) return Result::NeedMore; len = ((uint64_t)(uint8_t)buf_[2] << 8) | (uint8_t)buf_[3]; hdr = 4; }
      else if (len == 127) {
        if (buf_.size() < 10) return Result::NeedMore;
        len = 0; for (int i = 0; i < 8; ++i) len = (len << 8) | (uint8_t)buf_[2 + i];
        if (len >> 63) return fail(1002);
        hdr = 10;
      }
      const bool control = op & 0x08;
      if (control && (len > 125 || !fin)) return fail(1002);
      if (!control && op > Binary) return fail(1002);                       // unknown data opcode
      if (control && op > Pong) return fail(1002);
      if (len > max_ || msg_.size() + len > max_) return fail(1009);       // checked BEFORE waiting for the payload
      if (buf_.size() < hdr + 4 + len) return Result::NeedMore;
      uint8_t key[4]; std::memcpy(key, buf_.data() + hdr, 4);
      std::string pl(buf_.data() + hdr + 4, (size_t)len);
      for (size_t i = 0; i < pl.size(); ++i) pl[i] = (char)((uint8_t)pl[i] ^ key[i & 3]);
      buf_.erase(0, hdr + 4 + (size_t)len);
      if (control) { out.opcode = op; out.payload = std::move(pl); return Result::Message; }
      if (op == Continuation) { if (!in_msg_) return fail(1002); }
      else { if (in_msg_) return fail(1002); in_msg_ = true; msg_op_ = op; msg_.clear(); }
      msg_ += pl;
      if (fin) { in_msg_ = false; out.opcode = msg_op_; out.payload = std::move(msg_); msg_.clear(); return Result::Message; }
    }
  }

 private:
  Result fail(uint16_t code) { err_ = code; return Result::Error; }
  std::string buf_, msg_;
  size_t max_;
  bool in_msg_ = false;
  uint8_t msg_op_ = 0;
  uint16_t err_ = 0;
};

// Client -> server frame builder (masked). Used by the tests and tools; browsers do this themselves.
inline std::string encode_masked(uint8_t opcode, const std::string& payload, const uint8_t key[4], bool fin = true) {
  std::string f;
  f.push_back((char)((fin ? 0x80 : 0) | opcode));
  size_t n = payload.size();
  if (n < 126) f.push_back((char)(0x80 | n));
  else if (n <= 0xFFFF) { f.push_back((char)(0x80 | 126)); f.push_back((char)(n >> 8)); f.push_back((char)n); }
  else { f.push_back((char)(0x80 | 127)); for (int i = 7; i >= 0; --i) f.push_back((char)(((uint64_t)n >> (i * 8)) & 0xFF)); }
  f.append((const char*)key, 4);
  for (size_t i = 0; i < n; ++i) f.push_back((char)((uint8_t)payload[i] ^ key[i & 3]));
  return f;
}

}  // namespace ws
