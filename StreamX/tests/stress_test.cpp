// Concurrency stress test: many producers, many workers, shared cache. Run it under
// ThreadSanitizer (cmake -DSANITIZE=thread) - it must report nothing.
#include <atomic>
#include <random>
#include <thread>

#include "lru_cache.hpp"
#include "minitest.hpp"
#include "scheduler.hpp"

TEST(scheduler_and_cache_under_load) {
  Scheduler sched(64, 50, 3, Policy::GoldSilver);
  LruCache cache(256 * 1024, 4);
  std::atomic<long> submitted{0}, rejected{0}, served{0}, gold_served{0}, silver_served{0};
  const int producers = 8, workers = 4, per_producer = 4000;

  std::vector<std::thread> wt;
  for (int w = 0; w < workers; ++w) wt.emplace_back([&] {
    while (auto j = sched.next()) {
      std::string key = "k" + std::to_string(j->seg % 50);
      if (!cache.get(key)) cache.put(key, std::make_shared<Bytes>(2000 + j->seg % 7 * 500, 'x'));
      ++served;
      (j->tier == Tier::Gold ? gold_served : silver_served)++;
      j->done.set_value(true);
    }
  });
  std::vector<std::thread> pt;
  for (int p = 0; p < producers; ++p) pt.emplace_back([&, p] {
    std::mt19937 rng(p);
    for (int i = 0; i < per_producer; ++i) {
      Job j; j.tier = (rng() % 2) ? Tier::Gold : Tier::Silver; j.seg = (int)(rng() % 1000);
      if (sched.submit(std::move(j))) ++submitted; else { ++rejected; std::this_thread::yield(); }
    }
  });
  for (auto& t : pt) t.join();
  sched.stop();
  for (auto& t : wt) t.join();

  CHECK_EQ(submitted.load() + rejected.load(), (long)producers * per_producer);
  CHECK_EQ(served.load(), submitted.load());                       // every accepted job served exactly once
  CHECK_EQ(gold_served.load() + silver_served.load(), served.load());
  CHECK_EQ(sched.gold_size() + sched.silver_size(), (size_t)0);    // queues drained
  CHECK(cache.bytes() <= cache.capacity());
  CHECK_EQ(cache.hits() + cache.misses(), (uint64_t)served.load());
  CHECK(silver_served.load() > 0);                                 // Silver is never starved
  std::cout << "  submitted=" << submitted << " rejected=" << rejected << " gold=" << gold_served << " silver=" << silver_served
            << " hit_ratio=" << (double)cache.hits() / (cache.hits() + cache.misses()) << "\n";
}
MINITEST_MAIN
