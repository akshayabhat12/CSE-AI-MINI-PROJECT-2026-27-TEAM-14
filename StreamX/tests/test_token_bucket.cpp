#include <thread>

#include "minitest.hpp"
#include "token_bucket.hpp"
#include "trace.hpp"

TEST(unlimited_returns_immediately) {
  TokenBucket b;
  auto t0 = Clock::now();
  for (int i = 0; i < 1000; ++i) b.consume(16384, false);
  CHECK(secs(Clock::now() - t0) < 0.1);
}
TEST(limits_throughput_to_the_set_rate) {
  TokenBucket b(32768);
  b.set_rate_kbps(800);                         // 100 KB/s
  auto t0 = Clock::now();
  for (int i = 0; i < 13; ++i) b.consume(16384, false);   // 208 KB, 32 KB come from the burst
  double s = secs(Clock::now() - t0);
  CHECK(s > 1.4 && s < 2.4);                    // ideal: (212992-32768)/100000 = 1.8 s
}
TEST(gold_gets_more_than_silver_when_both_wait) {
  TokenBucket b(32768);
  b.set_rate_kbps(1600);                        // 200 KB/s shared
  std::atomic<size_t> gold{0}, silver{0};
  std::atomic<bool> stop{false};
  auto run = [&](bool g, std::atomic<size_t>& ctr) {
    while (!stop) { b.consume(16384, g); ctr += 16384; }
  };
  std::thread tg(run, true, std::ref(gold)), ts(run, false, std::ref(silver));
  std::this_thread::sleep_for(std::chrono::seconds(3));
  stop = true; tg.join(); ts.join();
  CHECK(gold > silver);                         // weighted 3:1 in favour of Gold
  CHECK(silver > 0);                            // ...but Silver is never starved
}
TEST(trace_thread_changes_the_rate) {
  TokenBucket b;
  TraceThread tr(b, {{0.0, 1000}, {0.2, 2000}}, false);
  tr.start();
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  CHECK_EQ(b.rate_kbps(), 1000.0);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK_EQ(b.rate_kbps(), 2000.0);
  tr.stop();
}
TEST(trace_file_parsing) {
  std::string p = "/tmp/streamx_trace_test.csv";
  { std::ofstream f(p); f << "# comment\ntime_s,kbps\n0,6000\n20,1200\nbad line\n"; }
  auto pts = load_trace(p);
  CHECK_EQ(pts.size(), (size_t)2);
  CHECK_EQ(pts[1].kbps, 1200.0);
  CHECK(load_trace("/nonexistent/file.csv").empty());
}
MINITEST_MAIN
