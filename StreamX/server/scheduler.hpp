// Gold/Silver request scheduler (E1 - Operating Systems).
// Producer-consumer queue: connection threads call submit(), worker threads call next().
// Synchronization: one mutex + condition variable for the queues, one counting semaphore that
// counts free queue slots (bounded pending requests).
#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>

#include "util.hpp"

enum class Tier { Gold, Silver };
enum class Policy { GoldSilver, Fifo };

struct Job {
  Tier tier = Tier::Silver;
  int client_id = 0;
  int fd = -1;
  std::string session;
  std::string path;       // e.g. /hls/demo1/720p/seg_003.ts
  std::string rendition;  // e.g. 720p
  int seg = 0;
  bool keep_alive = true;
  Clock::time_point enq{};
  std::promise<bool> done;  // worker sets true when the response was sent completely
  std::function<void()> run;      // if set, the worker just runs this (a live WebSocket send slice) instead of serving a chunk
  std::function<void(bool)> cb;   // if set, the worker calls this (instead of `done`) when the response was sent: event-driven server, nobody blocks waiting
};

class Scheduler {
 public:
  Scheduler(int max_pending, int aging_ms, int max_gold_streak, Policy policy)
      : slots_(max_pending), aging_(std::chrono::milliseconds(aging_ms)),
        max_streak_(max_gold_streak), policy_(policy) {}

  // Returns false (and leaves `j` untouched) if the queue is full or the scheduler is stopped.
  bool submit(Job&& j) {
    if (!slots_.try_acquire()) return false;
    {
      std::lock_guard<std::mutex> lk(m_);
      if (stop_) { slots_.release(); return false; }
      j.enq = Clock::now();
      if (policy_ == Policy::Fifo || j.tier == Tier::Gold) gold_.push_back(std::move(j));
      else silver_.push_back(std::move(j));
    }
    cv_.notify_one();
    return true;
  }

  // Blocks until a job is available. Returns nullopt only after stop() and when queues are empty.
  std::optional<Job> next() {
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait(lk, [&] { return stop_ || !gold_.empty() || !silver_.empty(); });
    if (gold_.empty() && silver_.empty()) return std::nullopt;
    // Anti-starvation for Silver. IMPORTANT: "the oldest Silver request waited > aging" alone is not enough as a rule. Under overload
    // every Silver request waits longer than `aging`, so the rule would always fire and Silver would take EVERY worker while Gold
    // starves (priority inversion). So an aged Silver request may jump the queue only if (a) no Silver was served during the
    // last `aging` period and (b) the previous pick was not an aged pick either. Silver's regular share comes from gold_streak.
    //
    // Gold must never wait LONGER than Silver. Both anti-starvation slots (the regular gold_streak share and the aged pick) therefore
    // also require that the oldest Silver request arrived no later than the oldest Gold request (`silver_head_older`). Without this,
    // when most clients are Gold, the few Silver requests used their reserved share to jump over a long Gold queue and Silver
    // waited LESS than Gold (measured: Gold 6.5 s vs Silver 4.6 s with 9 Gold + 3 Silver clients). With it, Silver is still never
    // starved: it is served as soon as it is the oldest request in the system. When Gold is the minority nothing changes, because
    // the Silver queue is then always the older one.
    auto now = Clock::now();
    bool silver_head_older = silver_.empty() || gold_.empty() || silver_.front().enq <= gold_.front().enq;
    bool silver_old = !silver_.empty() && !last_was_aged_ && (now - silver_.front().enq) > aging_ && (now - last_silver_) > aging_;
    bool take_silver = !silver_.empty() &&
                       (gold_.empty() || ((silver_old || gold_streak_ >= max_streak_) && silver_head_older));
    Job j;
    last_was_aged_ = take_silver && silver_old && !gold_.empty();
    if (take_silver) {
      j = std::move(silver_.front()); silver_.pop_front(); gold_streak_ = 0; last_silver_ = now;
    } else {
      j = std::move(gold_.front()); gold_.pop_front(); ++gold_streak_;
    }
    slots_.release();
    return j;
  }

  void stop() {
    { std::lock_guard<std::mutex> lk(m_); stop_ = true; }
    cv_.notify_all();
  }

  size_t gold_size() { std::lock_guard<std::mutex> lk(m_); return gold_.size(); }
  size_t silver_size() { std::lock_guard<std::mutex> lk(m_); return silver_.size(); }
  // How long the request at the FRONT of each queue has been waiting right now (0 = queue empty). Unlike an average of finished
  // requests this also shows a class that is being starved: its requests never finish, so they never reach an average.
  double gold_oldest_ms() { std::lock_guard<std::mutex> lk(m_); return gold_.empty() ? 0.0 : std::chrono::duration<double, std::milli>(Clock::now() - gold_.front().enq).count(); }
  double silver_oldest_ms() { std::lock_guard<std::mutex> lk(m_); return silver_.empty() ? 0.0 : std::chrono::duration<double, std::milli>(Clock::now() - silver_.front().enq).count(); }
  Policy policy() const { return policy_; }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<Job> gold_, silver_;
  std::counting_semaphore<> slots_;
  std::chrono::milliseconds aging_;
  int max_streak_;
  Policy policy_;
  int gold_streak_ = 0;
  bool last_was_aged_ = false;
  Clock::time_point last_silver_{};
  bool stop_ = false;
};
