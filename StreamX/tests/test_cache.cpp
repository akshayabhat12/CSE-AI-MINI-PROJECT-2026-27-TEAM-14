#include <thread>

#include "lru_cache.hpp"
#include "minitest.hpp"

static BytesPtr blob(size_t n, char c = 'x') { return std::make_shared<Bytes>(n, c); }

TEST(hit_and_miss_counters) {
  LruCache c(1000, 1);
  CHECK(c.get("a") == nullptr);
  c.put("a", blob(10));
  CHECK(c.get("a") != nullptr);
  CHECK_EQ(c.hits(), (uint64_t)1); CHECK_EQ(c.misses(), (uint64_t)1);
}
TEST(evicts_least_recently_used) {
  LruCache c(300, 1);                       // room for 3 x 100 bytes
  c.put("a", blob(100)); c.put("b", blob(100)); c.put("c", blob(100));
  CHECK(c.get("a") != nullptr);             // touch a -> b is now the oldest
  c.put("d", blob(100));                    // evicts b
  CHECK(c.get("b") == nullptr);
  CHECK(c.get("a") != nullptr); CHECK(c.get("c") != nullptr); CHECK(c.get("d") != nullptr);
  CHECK_EQ(c.evictions(), (uint64_t)1);
  CHECK(c.bytes() <= 300);
}
TEST(replace_updates_size) {
  LruCache c(1000, 1);
  c.put("a", blob(100)); c.put("a", blob(40));
  CHECK_EQ(c.bytes(), (size_t)40); CHECK_EQ(c.items(), (size_t)1);
}
TEST(too_big_or_disabled_is_not_cached) {
  LruCache big(100, 1); big.put("a", blob(200)); CHECK(big.get("a") == nullptr);
  LruCache off(0, 1);   off.put("a", blob(1));   CHECK(off.get("a") == nullptr);
}
TEST(evicted_data_stays_valid_for_readers) {
  LruCache c(100, 1);
  c.put("a", blob(100, 'z'));
  BytesPtr held = c.get("a");
  c.put("b", blob(100));                    // evicts a while a reader still holds it
  CHECK(c.get("a") == nullptr);
  CHECK(held && held->size() == 100 && (*held)[0] == 'z');
}
TEST(concurrent_use_keeps_invariants) {
  LruCache c(64 * 1024, 8);
  std::vector<std::thread> th;
  for (int t = 0; t < 8; ++t) th.emplace_back([&, t] {
    for (int i = 0; i < 3000; ++i) {
      std::string k = "k" + std::to_string((i * 7 + t) % 97);
      if (!c.get(k)) c.put(k, blob(1000 + (i % 5) * 100));
    }
  });
  for (auto& x : th) x.join();
  CHECK(c.bytes() <= c.capacity());
  CHECK_EQ(c.hits() + c.misses(), (uint64_t)8 * 3000);
}
TEST(lfu_evicts_least_frequently_used) {
  LruCache c(300, 1, CachePolicy::Lfu);     // room for 3 x 100 bytes
  c.put("a", blob(100)); c.put("b", blob(100)); c.put("c", blob(100));
  c.get("a"); c.get("a"); c.get("c");        // use counts: a=3, b=1, c=2
  c.put("d", blob(100));                     // evicts b (lowest count), not the oldest entry a
  CHECK(c.get("b") == nullptr);
  CHECK(c.get("a") != nullptr); CHECK(c.get("c") != nullptr); CHECK(c.get("d") != nullptr);
  CHECK_EQ(c.evictions(), (uint64_t)1);
}
TEST(lfu_keeps_the_new_entry) {
  LruCache c(200, 1, CachePolicy::Lfu);
  c.put("a", blob(100)); c.put("b", blob(100));
  for (int i = 0; i < 5; ++i) { c.get("a"); c.get("b"); }
  c.put("n", blob(100));                     // all others have a high count, but n must stay
  CHECK(c.get("n") != nullptr);
  CHECK(c.bytes() <= 200);
}
TEST(lru_and_lfu_differ_on_scan) {
  // hot chunk "h" is used a lot, then a one-time scan of other chunks passes through the cache
  auto run = [](CachePolicy p) {
    LruCache c(300, 1, p);
    c.put("h", blob(100));
    for (int i = 0; i < 10; ++i) c.get("h");
    for (int i = 0; i < 6; ++i) c.put("s" + std::to_string(i), blob(100));
    return c.get("h") != nullptr;
  };
  CHECK(!run(CachePolicy::Lru));             // LRU forgets the hot chunk
  CHECK(run(CachePolicy::Lfu));              // LFU keeps it
}
TEST(erase_prefix_removes_one_video) {
  LruCache c(10000, 4);
  c.put("/hls/a/240p/seg_000.ts", blob(100)); c.put("/hls/a/720p/seg_001.ts", blob(100)); c.put("/hls/ab/240p/seg_000.ts", blob(100));
  CHECK_EQ(c.erase_prefix("/hls/a/"), (size_t)2);           // "/hls/ab/" is another video and must stay
  CHECK(c.get("/hls/a/240p/seg_000.ts") == nullptr);
  CHECK(c.get("/hls/ab/240p/seg_000.ts") != nullptr);
  CHECK_EQ(c.bytes(), (size_t)100);
}
TEST(arc_basic_hit_miss_and_capacity) {
  LruCache c(300, 1, CachePolicy::Arc);
  CHECK(c.get("a") == nullptr);
  for (int i = 0; i < 10; ++i) c.put("k" + std::to_string(i), blob(100));
  CHECK(c.bytes() <= 300); CHECK_EQ(c.items(), (size_t)3);
  CHECK(c.get("k9") != nullptr);
}
TEST(arc_resists_scan_like_lfu) {
  auto run = [](CachePolicy p) {
    LruCache c(300, 1, p);
    c.put("h", blob(100));
    for (int i = 0; i < 10; ++i) c.get("h");          // h moves to T2 (frequent)
    for (int i = 0; i < 6; ++i) c.put("s" + std::to_string(i), blob(100));
    return c.get("h") != nullptr;
  };
  CHECK(!run(CachePolicy::Lru));
  CHECK(run(CachePolicy::Arc));                         // one-time scan only churns T1
}
TEST(arc_ghost_hit_adapts_p) {
  LruCache c(300, 1, CachePolicy::Arc);
  c.put("a", blob(100)); c.put("b", blob(100));
  c.get("a"); c.get("b");                               // a, b -> T2 (200 bytes)
  c.put("c", blob(100));                                // T1 = c
  c.put("d", blob(100));                                // full: c is evicted from T1 -> ghost in B1
  CHECK(c.get("c") == nullptr);
  double before = c.arc_p_share();
  c.put("c", blob(100));                                // B1 ghost hit -> p grows, c goes to T2
  CHECK_EQ(c.ghost_hits(), (uint64_t)1);
  CHECK(c.arc_p_share() > before);
  CHECK(c.get("c") != nullptr);
  CHECK(c.bytes() <= 300);
}
TEST(arc_erase_prefix_and_replace) {
  LruCache c(10000, 2, CachePolicy::Arc);
  c.put("/hls/a/x", blob(100)); c.put("/hls/ab/x", blob(100)); c.put("/hls/a/y", blob(50));
  c.put("/hls/a/y", blob(80));
  CHECK_EQ(c.erase_prefix("/hls/a/"), (size_t)2);
  CHECK(c.get("/hls/ab/x") != nullptr); CHECK_EQ(c.bytes(), (size_t)100);
}
TEST(arc_concurrent_keeps_invariants) {
  LruCache c(64 * 1024, 8, CachePolicy::Arc);
  std::vector<std::thread> th;
  for (int t = 0; t < 8; ++t) th.emplace_back([&, t] {
    for (int i = 0; i < 3000; ++i) {
      std::string k = "k" + std::to_string((i * 7 + t) % 97);
      if (!c.get(k)) c.put(k, blob(1000 + (i % 5) * 100));
    }
  });
  for (auto& x : th) x.join();
  CHECK(c.bytes() <= c.capacity());
  CHECK_EQ(c.hits() + c.misses(), (uint64_t)8 * 3000);
}
MINITEST_MAIN
