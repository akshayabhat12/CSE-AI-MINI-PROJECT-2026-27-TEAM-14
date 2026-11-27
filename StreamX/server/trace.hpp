// Bandwidth trace: CSV lines "time_s,kbps". A thread applies each step to the TokenBucket.
#pragma once
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "token_bucket.hpp"
#include "util.hpp"

struct TracePoint { double t; double kbps; };

// Lines starting with '#' and a header line are ignored. Returns empty on error.
inline std::vector<TracePoint> load_trace(const std::string& path) {
  std::vector<TracePoint> pts;
  std::ifstream f(path);
  if (!f) return pts;
  std::string line;
  while (std::getline(f, line)) {
    line = trim(line);
    if (line.empty() || line[0] == '#') continue;
    auto parts = split(line, ',');
    if (parts.size() != 2) continue;
    try { pts.push_back({std::stod(parts[0]), std::stod(parts[1])}); } catch (...) { continue; }
  }
  return pts;
}

class TraceThread {
 public:
  TraceThread(TokenBucket& bucket, std::vector<TracePoint> pts, bool loop)
      : bucket_(bucket), pts_(std::move(pts)), loop_(loop) {}
  ~TraceThread() { stop(); }
  void start() {
    if (pts_.empty()) return;
    if (pts_.front().t <= 0) bucket_.set_rate_kbps(pts_.front().kbps);  // no window with the wrong speed at startup
    th_ = std::thread([this] { run(); });
  }
  void stop() {
    { std::lock_guard<std::mutex> lk(m_); stop_ = true; }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
  }
 private:
  void run() {
    do {
      auto t0 = Clock::now();
      for (const auto& p : pts_) {
        std::unique_lock<std::mutex> lk(m_);
        if (cv_.wait_until(lk, t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(p.t)),
                           [&] { return stop_; })) return;
        lk.unlock();
        bucket_.set_rate_kbps(p.kbps);
      }
      if (loop_) {  // wait one more second, then restart from the first point
        std::unique_lock<std::mutex> lk(m_);
        if (cv_.wait_for(lk, std::chrono::seconds(1), [&] { return stop_; })) return;
      }
    } while (loop_);
  }
  TokenBucket& bucket_;
  std::vector<TracePoint> pts_;
  bool loop_;
  std::thread th_;
  std::mutex m_;
  std::condition_variable cv_;
  bool stop_ = false;
};
