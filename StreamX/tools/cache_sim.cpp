// Replays the SAME request trace through LRU, LFU and ARC at equal capacity and prints the hit ratio.
// No network, no threads: fully repeatable. Build: part of CMake (target cache_sim).
//   ./build/cache_sim [--cache-kb 4096] [--requests 200000] [--seed 1]
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "lru_cache.hpp"

struct Req { std::string key; size_t bytes; };

// Workload 1: Zipf popularity (a few hot chunks, a long tail).
static std::vector<Req> zipf(size_t n, int items, double s, std::mt19937& rng) {
  std::vector<double> w(items);
  for (int i = 0; i < items; ++i) w[i] = 1.0 / std::pow(i + 1, s);
  std::discrete_distribution<int> d(w.begin(), w.end());
  std::vector<Req> r;
  for (size_t i = 0; i < n; ++i) { int k = d(rng); r.push_back({"/hls/z/seg_" + std::to_string(k), (size_t)(40000 + (k % 7) * 15000)}); }
  return r;
}
// Workload 2: hot Zipf traffic mixed with one-time sequential scans (viewers watching a long unpopular video).
static std::vector<Req> zipf_scan(size_t n, int items, std::mt19937& rng) {
  auto base = zipf(n, items, 1.0, rng);
  std::vector<Req> r; int scan = 0;
  for (size_t i = 0; i < base.size(); ++i) {
    r.push_back(base[i]);
    if (i % 3 == 0) r.push_back({"/hls/scan/seg_" + std::to_string(scan++), 60000});
  }
  return r;
}
// Workload 3: viewers start at random chunks of random titles and watch sequentially (realistic streaming).
static std::vector<Req> viewers(size_t n, std::mt19937& rng) {
  std::vector<Req> r;
  std::vector<double> w(20); for (int i = 0; i < 20; ++i) w[i] = 1.0 / (i + 1);
  std::discrete_distribution<int> title(w.begin(), w.end());
  std::vector<std::pair<int,int>> cur(30, {-1, 0});           // 30 concurrent viewers: (title, next chunk)
  std::uniform_int_distribution<int> who(0, 29), start(0, 40);
  while (r.size() < n) {
    auto& v = cur[who(rng)];
    if (v.first < 0 || v.second >= 120) v = {title(rng), start(rng)};
    r.push_back({"/hls/t" + std::to_string(v.first) + "/seg_" + std::to_string(v.second), (size_t)(50000 + (v.second % 5) * 20000)});
    ++v.second;
  }
  return r;
}
// Workload 4: Zipf whose hot set moves every quarter of the trace (a new video goes viral) - LFU keeps stale favourites.
static std::vector<Req> shifting(size_t n, int items, std::mt19937& rng) {
  std::vector<Req> r;
  for (int phase = 0; phase < 4; ++phase) {
    auto part = zipf(n / 4, items, 1.0, rng);
    for (auto& q : part) { q.key = "/hls/p" + std::to_string(phase) + q.key; r.push_back(q); }
  }
  return r;
}

static double run(CachePolicy p, size_t cap, const std::vector<Req>& trace, uint64_t* evict, double* pshare) {
  LruCache c(cap, 1, p);   // 1 shard: the policy itself is measured, not the sharding
  for (auto& q : trace)
    if (!c.get(q.key)) c.put(q.key, std::make_shared<Bytes>(q.bytes, 'x'));
  *evict = c.evictions(); *pshare = p == CachePolicy::Arc ? c.arc_p_share() : 0.0;
  return (double)c.hits() / (double)(c.hits() + c.misses());
}

int main(int argc, char** argv) {
  size_t cap_kb = 4096, n = 200000; unsigned seed = 1;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--cache-kb")) cap_kb = std::atol(argv[i + 1]);
    else if (!strcmp(argv[i], "--requests")) n = std::atol(argv[i + 1]);
    else if (!strcmp(argv[i], "--seed")) seed = std::atoi(argv[i + 1]);
  }
  std::mt19937 rng(seed);
  struct W { const char* name; std::vector<Req> t; } ws[] = {
    {"zipf (hot + tail)", zipf(n, 800, 0.9, rng)},
    {"zipf + scans", zipf_scan(n / 2, 800, rng)},
    {"viewers (sequential)", viewers(n, rng)},
    {"shifting hot set", shifting(n, 800, rng)},
  };
  std::printf("cache = %zu KB, requests ~ %zu, seed %u\n\n%-24s %8s %8s %8s   %s\n", cap_kb, n, seed, "workload", "LRU", "LFU", "ARC", "ARC p (share of cache for 'recent')");
  for (auto& w : ws) {
    uint64_t e; double ps, dummy;
    double l = run(CachePolicy::Lru, cap_kb * 1024, w.t, &e, &dummy), f = run(CachePolicy::Lfu, cap_kb * 1024, w.t, &e, &dummy),
           a = run(CachePolicy::Arc, cap_kb * 1024, w.t, &e, &ps);
    std::printf("%-24s %7.1f%% %7.1f%% %7.1f%%   %.2f\n", w.name, l * 100, f * 100, a * 100, ps);
  }
}
