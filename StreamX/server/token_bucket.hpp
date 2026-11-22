// Shared link-speed limiter (E2). All workers take "tokens" (bytes) from one bucket, so many
// clients share the speed set by the bandwidth trace. When Gold and Silver contend, Gold gets
// kGoldWeight grants for every Silver grant (Silver is never starved).
#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include "util.hpp"

class TokenBucket {
 public:
  explicit TokenBucket(double burst_bytes = 32768) : tokens_(burst_bytes), burst_(burst_bytes), last_(Clock::now()) {}

  // kbps <= 0 means unlimited.
  void set_rate_kbps(double kbps) {
    {
      std::lock_guard<std::mutex> lk(m_);
      refill_locked();
      bool was_unlimited = rate_Bps_ <= 0;
      rate_Bps_ = kbps > 0 ? kbps * 1000.0 / 8.0 : 0.0;
      kbps_ = kbps > 0 ? kbps : 0.0;
      if (was_unlimited) { tokens_ = burst_; last_ = Clock::now(); }
    }
    cv_.notify_all();
  }
  double rate_kbps() const { std::lock_guard<std::mutex> lk(m_); return kbps_; }

  // Blocks until `n` bytes may be sent. n is capped at the burst size (send in slices <= burst).
  void consume(size_t n, bool gold) {
    std::unique_lock<std::mutex> lk(m_);
    if (rate_Bps_ <= 0) return;
    double need = std::min<double>((double)n, burst_);
    if (gold) ++gold_waiting_;
    for (;;) {
      if (rate_Bps_ <= 0) break;  // switched to unlimited while waiting
      refill_locked();
      bool my_turn = gold || gold_waiting_ == 0 || gold_grants_ >= kGoldWeight;
      if (my_turn && tokens_ >= need) {
        tokens_ -= need;
        if (gold) ++gold_grants_; else gold_grants_ = 0;
        break;
      }
      double wait_s = my_turn ? (need - tokens_) / rate_Bps_ : 0.01;
      wait_s = std::clamp(wait_s, 0.001, 0.05);
      cv_.wait_for(lk, std::chrono::duration<double>(wait_s));
    }
    if (gold) { --gold_waiting_; cv_.notify_all(); }
  }

 private:
  void refill_locked() {
    auto now = Clock::now();
    if (rate_Bps_ > 0) tokens_ = std::min(burst_, tokens_ + rate_Bps_ * secs(now - last_));
    last_ = now;
  }
  static constexpr int kGoldWeight = 3;
  mutable std::mutex m_;
  std::condition_variable cv_;
  double tokens_, burst_, rate_Bps_ = 0, kbps_ = 0;
  Clock::time_point last_;
  int gold_waiting_ = 0, gold_grants_ = 0;
};
