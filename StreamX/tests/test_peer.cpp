// Peer cache tests: (1) the consistent-hash ring as a pure function, (2) several REAL servers in one process talking over
// localhost sockets: one disk read per chunk for the whole cluster, fallback when the owner is dead, secret, no loops.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>

#include "minitest.hpp"
#include "peer.hpp"
#include "server.hpp"

namespace fs = std::filesystem;

// ---------------------------------------------------------------- ring (pure)
static std::vector<std::string> names(int n) { std::vector<std::string> v; for (int i = 0; i < n; ++i) v.push_back("pod-" + std::to_string(i) + ".streamx:8080"); return v; }
static std::string key(int i) { return "/hls/v" + std::to_string(i % 7) + "/720p/seg_" + std::to_string(i); }

TEST(ring_is_balanced) {
  peer::Ring r(names(3));
  int cnt[3] = {0, 0, 0};
  const int N = 30000;
  for (int i = 0; i < N; ++i) ++cnt[r.owner(key(i))];
  for (int c : cnt) { CHECK(c > N * 0.25); CHECK(c < N * 0.42); }   // ideal is 1/3 each
}

TEST(ring_same_names_same_owners) {   // every pod builds its own ring: they MUST agree
  peer::Ring a(names(4)), b(names(4));
  for (int i = 0; i < 5000; ++i) CHECK_EQ(a.owner(key(i)), b.owner(key(i)));
}

TEST(ring_minimal_movement) {
  const int N = 20000;
  peer::Ring r4(names(4)), r5(names(5));   // add one pod
  int moved = 0;
  for (int i = 0; i < N; ++i) {
    int a = r4.owner(key(i)), b = r5.owner(key(i));
    if (a != b) { ++moved; CHECK_EQ(b, 4); }   // a key may only move TO the new pod, never between old pods
  }
  CHECK(moved > N * 0.10); CHECK(moved < N * 0.30);   // about 1/5
  int mod_moved = 0;                                   // the naive scheme: hash % N moves almost everything
  for (int i = 0; i < N; ++i) if (peer::hash64(key(i)) % 4 != peer::hash64(key(i)) % 5) ++mod_moved;
  CHECK(mod_moved > N * 0.6);
}

TEST(ring_empty_and_single) {
  peer::Ring e(std::vector<std::string>{});
  CHECK_EQ(e.owner("x"), -1);
  peer::Ring one(names(1));
  CHECK_EQ(one.owner("anything"), 0);
}

// ---------------------------------------------------------------- real servers
struct Resp { int status = 0; std::map<std::string, std::string> h; std::string body; };

static Resp http_req(int port, const std::string& raw) {
  Resp r;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(fd, (sockaddr*)&a, sizeof a) < 0) { close(fd); return r; }
  timeval tv{20, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  send(fd, raw.data(), raw.size(), MSG_NOSIGNAL);
  std::string buf; char tmp[65536]; size_t he;
  while ((he = buf.find("\r\n\r\n")) == std::string::npos) { ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) { close(fd); return r; } buf.append(tmp, n); }
  std::string head = buf.substr(0, he);
  r.status = std::atoi(head.substr(9, 3).c_str());
  for (auto& line : split(head, '\n')) { size_t c = line.find(':'); if (c != std::string::npos) r.h[lower(trim(line.substr(0, c)))] = trim(line.substr(c + 1)); }
  size_t len = r.h.count("content-length") ? std::stoul(r.h["content-length"]) : 0;
  buf.erase(0, he + 4);
  while (buf.size() < len) { ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) break; buf.append(tmp, n); }
  r.body = buf; close(fd);
  return r;
}
static std::string GET(const std::string& path, const std::string& extra = "") {
  return "GET " + path + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" + extra + "\r\n";
}
static int free_port() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
  bind(fd, (sockaddr*)&a, sizeof a);
  socklen_t l = sizeof a; getsockname(fd, (sockaddr*)&a, &l);
  int p = ntohs(a.sin_port); close(fd); return p;
}

static const int kSegs = 120;   // enough chunks that the dead pod owns >= 8 of them in every run (ports, and so the ring, are random)
static std::string seg_path(int i) { char b[64]; std::snprintf(b, sizeof b, "/hls/t1/240p/seg_%03d.ts", i); return b; }
static std::string seg_body(int i) { return std::string(50000, (char)('a' + i % 26)); }

static std::string make_root(const std::string& name) {
  std::string root = "/tmp/" + name;
  fs::remove_all(root);
  fs::create_directories(root + "/web"); fs::create_directories(root + "/media/hls/t1/240p");
  std::ofstream(root + "/web/index.html") << "x";
  for (int i = 0; i < kSegs; ++i) std::ofstream(root + seg_path(i).insert(0, "/media"), std::ios::binary) << seg_body(i);
  return root;
}

struct Cluster {
  std::vector<int> ports;
  std::vector<std::string> addrs;
  std::vector<std::unique_ptr<Server>> srv;
  std::string secret = "test-secret";
  Cluster(int n, const std::string& tag, int timeout_ms = 300, bool keep_local = false) {
    std::string root = make_root("streamx_peer_" + tag);
    for (int i = 0; i < n; ++i) { ports.push_back(free_port()); addrs.push_back("127.0.0.1:" + std::to_string(ports[i])); }
    for (int i = 0; i < n; ++i) {
      Config c; c.port = ports[i]; c.root = root; c.workers = 4; c.cache_mb = 8; c.db = "/tmp/streamx_peer_" + tag + std::to_string(i) + ".db";
      std::remove(c.db.c_str());
      c.peers = addrs; c.self = addrs[i]; c.peer_secret = secret; c.peer_timeout_ms = timeout_ms; c.peer_keep_local = keep_local;
      srv.push_back(std::make_unique<Server>(c));
      std::string err; if (!srv[i]->start(err)) { std::cerr << "start failed: " << err << "\n"; ++minitest::failures(); }
    }
  }
  int owner_of(const std::string& path) const { return peer::Ring(addrs).owner(path); }
  uint64_t disk_reads() const { uint64_t t = 0; for (auto& s : srv) if (s) t += s->stats().disk_reads; return t; }
};

TEST(one_disk_read_per_chunk_for_the_whole_cluster) {
  Cluster cl(3, "a");
  int peer_requests = 0;
  for (int i = 0; i < kSegs; ++i) {
    int o = cl.owner_of(seg_path(i));
    for (int pod = 0; pod < 3; ++pod) {           // the same chunk asked at every pod, twice
      for (int rep = 0; rep < 2; ++rep) {
        Resp r = http_req(cl.ports[pod], GET(seg_path(i)));
        CHECK_EQ(r.status, 200);
        CHECK(r.body == seg_body(i));             // bytes are intact after the pod-to-pod hop
        std::string xc = r.h["x-cache"];
        if (pod == o) CHECK(xc == "MISS" || xc == "HIT");
        else { CHECK(xc == "PEER-MISS" || xc == "PEER-HIT"); ++peer_requests; }
      }
    }
  }
  CHECK_EQ(cl.disk_reads(), (uint64_t)kSegs);     // every chunk asked twice by different pods, but each chunk was read from disk exactly once
  uint64_t served = 0, errors = 0, hits = 0, disk = 0;
  for (auto& s : cl.srv) { served += s->stats().peer_served; errors += s->stats().peer_errors; hits += s->stats().peer_hits; disk += s->stats().peer_disk; }
  CHECK_EQ(served, (uint64_t)peer_requests);
  CHECK_EQ(errors, (uint64_t)0);
  CHECK_EQ(hits + disk, (uint64_t)peer_requests);
}

TEST(owner_down_falls_back_to_local_disk_and_breaker_opens) {
  Cluster cl(3, "b", 300);
  int dead = 0;
  cl.srv[dead].reset();                            // the owner pod dies
  int asker = 1, found = 0;
  uint64_t before = cl.disk_reads();
  for (int i = 0; i < kSegs && found < 8; ++i) {
    if (cl.owner_of(seg_path(i)) != dead) continue;
    ++found;
    Resp r = http_req(cl.ports[asker], GET(seg_path(i)));
    CHECK_EQ(r.status, 200);                       // viewers do not notice
    CHECK(r.body == seg_body(i));
    CHECK_EQ(r.h["x-cache"], std::string("MISS"));
  }
  CHECK(found >= 8);
  CHECK_EQ(cl.disk_reads() - before, (uint64_t)found);   // served from the asker's own disk
  CHECK(cl.srv[asker]->stats().peer_errors >= 1);
  CHECK(cl.srv[asker]->stats().peer_errors <= 3);        // breaker opens after 3 failures in a row ...
  CHECK(cl.srv[asker]->stats().peer_skipped >= 1);       // ... and later chunks skip the dead pod without waiting
}

TEST(internal_endpoint_needs_the_secret) {
  Cluster cl(2, "c");
  std::string p = "/internal" + seg_path(3);
  CHECK_EQ(http_req(cl.ports[0], GET(p)).status, 403);                                   // no key
  CHECK_EQ(http_req(cl.ports[0], GET(p, "X-Peer-Key: wrong\r\n")).status, 403);          // wrong key
  Resp ok = http_req(cl.ports[0], GET(p, "X-Peer-Key: test-secret\r\n"));
  CHECK_EQ(ok.status, 200);
  CHECK(ok.body == seg_body(3));
  CHECK_EQ(http_req(cl.ports[0], GET("/internal/hls/../x", "X-Peer-Key: test-secret\r\n")).status, 400);
  CHECK_EQ(http_req(cl.ports[0], GET("/internal/hls/t1/240p/seg_999.ts", "X-Peer-Key: test-secret\r\n")).status, 404);
}

TEST(owner_never_asks_other_pods_no_loops) {
  Cluster cl(3, "d");
  cl.srv[1].reset(); cl.srv[2].reset();            // nobody else is alive
  // The internal endpoint answers from local cache/disk only: it returns 200 at once and makes no peer call at all.
  Resp r = http_req(cl.ports[0], GET("/internal" + seg_path(5), "X-Peer-Key: test-secret\r\n"));
  CHECK_EQ(r.status, 200);
  CHECK(r.body == seg_body(5));
  CHECK_EQ(cl.srv[0]->stats().peer_errors.load(), (uint64_t)0);
}

TEST(internal_endpoint_is_off_without_peers) {
  std::string root = make_root("streamx_peer_e");
  Config c; c.port = 0; c.root = root; c.db = "/tmp/streamx_peer_e.db"; c.workers = 2; std::remove(c.db.c_str());
  Server s(c); std::string err; CHECK(s.start(err));
  CHECK_EQ(http_req(s.port(), GET("/internal" + seg_path(0), "X-Peer-Key: x\r\n")).status, 404);
  CHECK_EQ(http_req(s.port(), GET(seg_path(0))).status, 200);          // normal serving is unchanged
}

TEST(keep_local_makes_repeats_local) {
  Cluster cl(2, "f", 300, true);
  int i = 0; while (cl.owner_of(seg_path(i)) != 0) ++i;   // a chunk owned by pod 0
  CHECK_EQ(http_req(cl.ports[1], GET(seg_path(i))).h["x-cache"], std::string("PEER-MISS"));
  CHECK_EQ(http_req(cl.ports[1], GET(seg_path(i))).h["x-cache"], std::string("HIT"));   // now in pod 1's own cache
}

TEST(refuses_unsafe_or_wrong_config) {
  std::string root = make_root("streamx_peer_g");
  int p = free_port();
  std::string a = "127.0.0.1:" + std::to_string(p);
  { Config c; c.port = p; c.root = root; c.db = "/tmp/streamx_peer_g1.db"; std::remove(c.db.c_str());
    c.peers = {a}; c.self = a;   // no secret
    Server s(c); std::string err; CHECK(!s.start(err)); CHECK(err.find("secret") != std::string::npos); }
  { Config c; c.port = p; c.root = root; c.db = "/tmp/streamx_peer_g2.db"; std::remove(c.db.c_str());
    c.peers = {a}; c.self = "somewhere:1"; c.peer_secret = "k";   // self not in list
    Server s(c); std::string err; CHECK(!s.start(err)); CHECK(err.find("--self") != std::string::npos); }
  { Config c; c.port = p; c.root = root; c.db = "/tmp/streamx_peer_g3.db"; std::remove(c.db.c_str());
    c.peers = {"nohostport"}; c.self = "nohostport"; c.peer_secret = "k";   // malformed
    Server s(c); std::string err; CHECK(!s.start(err)); }
}

MINITEST_MAIN
