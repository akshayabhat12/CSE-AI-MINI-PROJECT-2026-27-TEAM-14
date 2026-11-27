// Peer (distributed) chunk cache: several StreamX pods share ONE logical cache.
//
// Every chunk key (e.g. /hls/demo1/720p/seg_003.ts) has exactly one "owner" pod, chosen by a consistent-hash ring.
// A pod that misses locally asks the owner over HTTP before it goes to disk. So a chunk is read from disk (and held
// in RAM) about once for the whole cluster instead of once per pod.
//
// Safety rules (all enforced in server.cpp / here):
//   * the owner NEVER asks anyone else (the internal endpoint only looks at its own cache and disk) -> no loops;
//   * short deadline for the whole peer call, then fall back to the local disk -> a slow/dead peer cannot stall viewers;
//   * per-peer circuit breaker: after 3 failures in a row the peer is skipped for 5 s;
//   * the internal endpoint needs the shared secret in header X-Peer-Key.
// OS/CN topics: hashing, sockets with deadlines (non-blocking connect + poll), HTTP/1.1 by hand.
#pragma once
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace peer {

// FNV-1a followed by a splitmix64 finaliser: cheap, and spreads similar strings ("seg_001", "seg_002") evenly.
inline uint64_t hash64(const std::string& s) {
  uint64_t h = 1469598103934665603ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  h += 0x9e3779b97f4a7c15ULL;
  h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
  h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
  return h ^ (h >> 31);
}

// Consistent-hash ring. Each node is put on the ring `vnodes` times; a key belongs to the first point clockwise.
// Adding/removing one node out of N moves only about 1/N of the keys (a plain `hash % N` would move almost all of them).
// The ring depends only on the node NAMES, so every pod that is given the same list builds the identical ring.
class Ring {
 public:
  Ring(const std::vector<std::string>& nodes, int vnodes = 160) : n_((int)nodes.size()) {
    for (int i = 0; i < n_; ++i)
      for (int v = 0; v < vnodes; ++v) pts_.push_back({hash64(nodes[i] + "#" + std::to_string(v)), i});
    std::sort(pts_.begin(), pts_.end());
  }
  int size() const { return n_; }
  int owner(const std::string& key) const {
    if (pts_.empty()) return -1;
    uint64_t h = hash64(key);
    auto it = std::lower_bound(pts_.begin(), pts_.end(), std::make_pair(h, -1));
    if (it == pts_.end()) it = pts_.begin();   // wrap around the ring
    return it->second;
  }
 private:
  int n_;
  std::vector<std::pair<uint64_t, int>> pts_;
};

inline long long steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Per-peer circuit breaker. Closed = use the peer. After 3 failures in a row it opens for `open_ms` (calls are skipped, viewers
// go straight to local disk). When the time is over one trial call is allowed; a success closes it, a failure re-opens it.
struct Breaker {
  std::atomic<int> fails{0};
  std::atomic<long long> open_until{0};
  int threshold = 3;
  long long open_ms = 5000;
  bool allow() const { return steady_ms() >= open_until.load(); }
  void ok() { fails = 0; }
  void fail() { if (++fails >= threshold) open_until = steady_ms() + open_ms; }
};

struct FetchResult {
  int status = 0;          // 0 = network error/timeout; otherwise the HTTP status of the peer
  std::string xcache;      // the owner's X-Cache header (HIT = it had the chunk in RAM, MISS = it read its disk)
  std::vector<char> body;
};

// One HTTP/1.1 GET with a hard deadline for the whole call (resolve is the only step that cannot be bounded by poll).
inline FetchResult http_get(const std::string& host, int port, const std::string& path, const std::string& key,
                            int timeout_ms, size_t max_body = 64u << 20) {
  FetchResult r;
  const long long deadline = steady_ms() + timeout_ms;
  auto left = [&] { return (int)std::max<long long>(0, deadline - steady_ms()); };

  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return r;
  int fd = ::socket(res->ai_family, SOCK_STREAM, 0);
  if (fd < 0) { freeaddrinfo(res); return r; }
  struct Guard { int fd; ~Guard() { ::close(fd); } } guard{fd};
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
  int one = 1; ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
  freeaddrinfo(res);
  if (rc < 0) {
    if (errno != EINPROGRESS) return r;
    pollfd p{fd, POLLOUT, 0};
    if (::poll(&p, 1, left()) <= 0) return r;
    int err = 0; socklen_t el = sizeof err;
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0 || err) return r;
  }
  std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nX-Peer-Key: " + key + "\r\nConnection: close\r\n\r\n";
  size_t off = 0;
  while (off < req.size()) {
    ssize_t k = ::send(fd, req.data() + off, req.size() - off, MSG_NOSIGNAL);
    if (k > 0) { off += (size_t)k; continue; }
    if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { pollfd p{fd, POLLOUT, 0}; if (::poll(&p, 1, left()) <= 0) return r; continue; }
    return r;
  }
  std::string head;            // header block; whatever body bytes came with it go to r.body
  size_t content_length = 0; bool have_head = false;
  char buf[65536];
  for (;;) {
    if (have_head && r.body.size() >= content_length) break;
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, left()) <= 0) { r.status = 0; r.body.clear(); return r; }
    ssize_t k = ::recv(fd, buf, sizeof buf, 0);
    if (k == 0) break;                                   // peer closed
    if (k < 0) { if (errno == EAGAIN || errno == EINTR) continue; r.status = 0; r.body.clear(); return r; }
    if (!have_head) {
      head.append(buf, (size_t)k);
      size_t e = head.find("\r\n\r\n");
      if (e == std::string::npos) { if (head.size() > 8192) return FetchResult{}; continue; }
      have_head = true;
      std::string hb = head.substr(0, e);
      r.body.assign(head.begin() + (long)e + 4, head.end());
      // status line + the two headers we care about (case-insensitive)
      if (hb.size() < 12 || hb.compare(0, 5, "HTTP/") != 0) return FetchResult{};
      r.status = std::atoi(hb.c_str() + hb.find(' ') + 1);
      std::string low = hb; for (auto& c : low) c = (char)std::tolower((unsigned char)c);
      auto val = [&](const std::string& name) -> std::string {
        size_t q = low.find("\r\n" + name + ":"); if (q == std::string::npos) return "";
        size_t s = q + 3 + name.size(), t = hb.find("\r\n", s);
        std::string v = hb.substr(s, t == std::string::npos ? std::string::npos : t - s);
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        return v;
      };
      std::string cl = val("content-length");
      if (cl.empty()) return FetchResult{};
      content_length = (size_t)std::strtoull(cl.c_str(), nullptr, 10);
      if (content_length > max_body) return FetchResult{};
      r.xcache = val("x-cache");
    } else {
      r.body.insert(r.body.end(), buf, buf + k);
    }
    if (have_head && r.body.size() > content_length) r.body.resize(content_length);
  }
  if (!have_head || r.body.size() != content_length) return FetchResult{};   // truncated -> treat as an error
  return r;
}

}  // namespace peer
