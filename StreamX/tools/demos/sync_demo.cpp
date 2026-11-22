// Synchronization demo (E1 - Operating Systems). Shows WHY the locks in the server are needed.
//   Part 1: 8 threads add to one shared counter  -> unsynchronized vs mutex vs atomic
//   Part 2: bounded producer/consumer buffer built with the SAME primitives as the scheduler
//           (mutex + condition variable + counting semaphore); checks nothing is lost or duplicated.
// Run it normally, then again under ThreadSanitizer (cmake -DSANITIZE=thread): TSan flags Part 1 "unsafe".
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <semaphore>
#include <thread>
#include <vector>

static const int kThreads = 8, kIters = 200000;

template <class F> static double run_threads(F body) {
  auto t0 = std::chrono::steady_clock::now();
  std::vector<std::thread> th;
  for (int t = 0; t < kThreads; ++t) th.emplace_back(body);
  for (auto& x : th) x.join();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static void part1() {
  const long expected = (long)kThreads * kIters;
  std::printf("PART 1: %d threads x %d increments, expected total = %ld\n", kThreads, kIters, expected);

  // The race window (between reading and writing the counter) is widened on purpose with a yield every
  // 512 steps, so the bug shows up on ANY machine, even with one CPU core. The code shape is the same in
  // the unsafe and mutex versions: only the lock differs.
  volatile long unsafe = 0;                       // data race on purpose (volatile only stops the compiler from hiding it)
  double ms = run_threads([&] { for (int i = 0; i < kIters; ++i) { long tmp = unsafe; if ((i & 511) == 0) std::this_thread::yield(); unsafe = tmp + 1; } });
  std::printf("  no lock : total = %-9ld lost = %-9ld (%.1f ms)   <-- wrong: lost updates (race condition)\n", (long)unsafe, expected - (long)unsafe, ms);

  long guarded = 0; std::mutex m;
  ms = run_threads([&] { for (int i = 0; i < kIters; ++i) { std::lock_guard<std::mutex> lk(m); long tmp = guarded; if ((i & 511) == 0) std::this_thread::yield(); guarded = tmp + 1; } });
  std::printf("  mutex   : total = %-9ld lost = %-9ld (%.1f ms)   <-- correct\n", guarded, expected - guarded, ms);

  std::atomic<long> at{0};
  ms = run_threads([&] { for (int i = 0; i < kIters; ++i) at.fetch_add(1); });
  std::printf("  atomic  : total = %-9ld lost = %-9ld (%.1f ms)   <-- correct\n\n", at.load(), expected - at.load(), ms);
}

// Bounded buffer: producers wait when full (semaphore), consumers wait when empty (condition variable).
class BoundedBuffer {
 public:
  explicit BoundedBuffer(int cap) : free_(cap), cap_(cap) {}
  void put(int v) {
    free_.acquire();                               // blocks while the buffer is full
    { std::lock_guard<std::mutex> lk(m_); q_.push_back(v); if ((int)q_.size() > max_seen_) max_seen_ = (int)q_.size(); }
    cv_.notify_one();
  }
  bool get(int& v) {
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait(lk, [&] { return !q_.empty() || done_; });
    if (q_.empty()) return false;
    v = q_.front(); q_.pop_front();
    lk.unlock();
    free_.release();
    return true;
  }
  void finish() { { std::lock_guard<std::mutex> lk(m_); done_ = true; } cv_.notify_all(); }
  int max_seen() { std::lock_guard<std::mutex> lk(m_); return max_seen_; }
  int cap() const { return cap_; }
 private:
  std::mutex m_; std::condition_variable cv_; std::deque<int> q_;
  std::counting_semaphore<> free_; int cap_, max_seen_ = 0; bool done_ = false;
};

static void part2() {
  const int producers = 4, consumers = 3, per = 50000, cap = 16;
  std::printf("PART 2: bounded buffer (capacity %d): %d producers x %d items, %d consumers\n", cap, producers, per, consumers);
  BoundedBuffer b(cap);
  std::atomic<long> sum_in{0}, sum_out{0}, count_out{0};
  std::vector<std::thread> pt, ct;
  for (int p = 0; p < producers; ++p) pt.emplace_back([&, p] { for (int i = 1; i <= per; ++i) { int v = p * per + i; sum_in += v; b.put(v); } });
  for (int c = 0; c < consumers; ++c) ct.emplace_back([&] { int v; while (b.get(v)) { sum_out += v; ++count_out; } });
  for (auto& t : pt) t.join();
  b.finish();
  for (auto& t : ct) t.join();
  long want = (long)producers * per;
  std::printf("  items produced = %ld, consumed = %ld  %s\n", want, count_out.load(), want == count_out ? "OK (none lost or duplicated)" : "MISMATCH");
  std::printf("  checksum in = %ld, out = %ld  %s\n", sum_in.load(), sum_out.load(), sum_in == sum_out ? "OK" : "MISMATCH");
  std::printf("  max items ever in the buffer = %d (capacity %d)  %s\n", b.max_seen(), b.cap(), b.max_seen() <= b.cap() ? "OK (never overflowed)" : "OVERFLOW");
}

int main() { part1(); part2(); return 0; }
