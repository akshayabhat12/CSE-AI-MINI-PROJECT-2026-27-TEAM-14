#include <thread>

#include "minitest.hpp"
#include "scheduler.hpp"

static Job mk(Tier t, int id) { Job j; j.tier = t; j.client_id = id; return j; }

TEST(gold_before_silver) {
  Scheduler s(16, 60000, 100, Policy::GoldSilver);
  CHECK(s.submit(mk(Tier::Silver, 1)));
  CHECK(s.submit(mk(Tier::Silver, 2)));
  CHECK(s.submit(mk(Tier::Gold, 3)));
  CHECK(s.submit(mk(Tier::Gold, 4)));
  CHECK_EQ(s.next()->client_id, 3);
  CHECK_EQ(s.next()->client_id, 4);
  CHECK_EQ(s.next()->client_id, 1);
  CHECK_EQ(s.next()->client_id, 2);
}
TEST(silver_served_after_gold_streak) {
  Scheduler s(32, 60000, 3, Policy::GoldSilver);   // after 3 gold in a row, serve 1 silver
  CHECK(s.submit(mk(Tier::Silver, 100)));
  for (int i = 1; i <= 6; ++i) CHECK(s.submit(mk(Tier::Gold, i)));
  std::vector<int> order;
  for (int i = 0; i < 7; ++i) order.push_back(s.next()->client_id);
  std::vector<int> expect{1, 2, 3, 100, 4, 5, 6};
  CHECK(order == expect);
}
TEST(old_silver_is_aged_to_the_front) {
  Scheduler s(32, 30, 100, Policy::GoldSilver);    // aging limit 30 ms
  CHECK(s.submit(mk(Tier::Silver, 100)));
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  CHECK(s.submit(mk(Tier::Gold, 1)));
  CHECK_EQ(s.next()->client_id, 100);               // silver waited too long
  CHECK_EQ(s.next()->client_id, 1);
}
TEST(overload_does_not_starve_gold_fast_picks) {
  // Both queues are long and every Silver request is already "old". Gold must still get the big share (3 of 4 picks).
  Scheduler s(200, 20, 3, Policy::GoldSilver);
  for (int i = 0; i < 40; ++i) { CHECK(s.submit(mk(Tier::Silver, 1000 + i))); CHECK(s.submit(mk(Tier::Gold, i))); }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  int gold = 0;
  for (int i = 0; i < 40; ++i) if (s.next()->client_id < 1000) ++gold;
  CHECK(gold >= 28 && gold <= 32);                     // ~ 3:1, and silver still gets about a quarter
}
TEST(overload_does_not_starve_gold_slow_picks) {
  // Picks come slower than the aging limit (slow clients): the old rule made Silver win EVERY pick. Now it alternates at most.
  Scheduler s(200, 20, 3, Policy::GoldSilver);
  for (int i = 0; i < 40; ++i) { CHECK(s.submit(mk(Tier::Silver, 1000 + i))); CHECK(s.submit(mk(Tier::Gold, i))); }
  int gold = 0, silver = 0;
  for (int i = 0; i < 20; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    if (s.next()->client_id < 1000) ++gold; else ++silver;
  }
  CHECK(gold >= 9);                                   // Gold gets at least about half
  CHECK(silver >= 5);                                 // and Silver is not starved either
}
TEST(gold_never_waits_longer_than_silver_when_gold_is_the_majority) {
  // 4 Gold requests are already waiting, a YOUNGER Silver request arrives. The reserved Silver share (streak 1) must not let it
  // jump over Gold requests that have waited longer than it has.
  Scheduler s(32, 60000, 1, Policy::GoldSilver);
  for (int i = 1; i <= 4; ++i) CHECK(s.submit(mk(Tier::Gold, i)));
  CHECK(s.submit(mk(Tier::Silver, 100)));
  for (int i = 1; i <= 4; ++i) CHECK_EQ(s.next()->client_id, i);
  CHECK_EQ(s.next()->client_id, 100);
}
TEST(silver_is_served_as_soon_as_it_is_the_oldest_request) {
  // Not starved: new Gold requests keep coming, but once Silver is older than the oldest Gold it gets its share.
  Scheduler s(32, 60000, 1, Policy::GoldSilver);
  CHECK(s.submit(mk(Tier::Gold, 1)));
  CHECK(s.submit(mk(Tier::Gold, 2)));
  CHECK(s.submit(mk(Tier::Silver, 100)));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  for (int i = 3; i <= 5; ++i) CHECK(s.submit(mk(Tier::Gold, i)));
  std::vector<int> order;
  for (int i = 0; i < 6; ++i) order.push_back(s.next()->client_id);
  std::vector<int> expect{1, 2, 100, 3, 4, 5};
  CHECK(order == expect);
}
TEST(aged_silver_does_not_jump_a_gold_request_that_waited_longer) {
  Scheduler s(32, 30, 100, Policy::GoldSilver);    // aging limit 30 ms, no streak share
  CHECK(s.submit(mk(Tier::Gold, 1)));              // oldest of all
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  CHECK(s.submit(mk(Tier::Silver, 100)));
  std::this_thread::sleep_for(std::chrono::milliseconds(60));   // Silver is now "aged", but Gold is older still
  CHECK_EQ(s.next()->client_id, 1);
  CHECK_EQ(s.next()->client_id, 100);
}
TEST(fifo_policy_ignores_tier) {
  Scheduler s(16, 60000, 3, Policy::Fifo);
  CHECK(s.submit(mk(Tier::Silver, 1)));
  CHECK(s.submit(mk(Tier::Gold, 2)));
  CHECK(s.submit(mk(Tier::Silver, 3)));
  CHECK_EQ(s.next()->client_id, 1); CHECK_EQ(s.next()->client_id, 2); CHECK_EQ(s.next()->client_id, 3);
}
TEST(rejects_when_full_and_recovers) {
  Scheduler s(2, 1000, 3, Policy::GoldSilver);
  CHECK(s.submit(mk(Tier::Gold, 1)));
  CHECK(s.submit(mk(Tier::Silver, 2)));
  Job extra = mk(Tier::Gold, 3);
  CHECK(!s.submit(std::move(extra)));               // queue full -> caller answers 503
  CHECK_EQ(extra.client_id, 3);                     // job was not consumed
  s.next();
  CHECK(s.submit(mk(Tier::Gold, 4)));               // a slot was freed
  CHECK_EQ(s.gold_size() + s.silver_size(), (size_t)2);
}
TEST(stop_drains_then_returns_nullopt) {
  Scheduler s(8, 1000, 3, Policy::GoldSilver);
  CHECK(s.submit(mk(Tier::Gold, 1)));
  s.stop();
  CHECK(!s.submit(mk(Tier::Gold, 2)));              // no new work after stop
  CHECK(s.next().has_value());                      // but queued work is still delivered
  CHECK(!s.next().has_value());
}
TEST(blocked_worker_wakes_up_on_submit) {
  Scheduler s(8, 1000, 3, Policy::GoldSilver);
  int got = 0;
  std::thread w([&] { auto j = s.next(); got = j ? j->client_id : -1; });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(s.submit(mk(Tier::Silver, 42)));
  w.join();
  CHECK_EQ(got, 42);
}
MINITEST_MAIN
