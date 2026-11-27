// Live counters read by /api/stats. All plain atomics, so reading never blocks the workers.
#pragma once
#include <atomic>
#include <cstdint>

#include "scheduler.hpp"

struct Stats {
  std::atomic<uint64_t> served_gold{0}, served_silver{0}, rejected{0}, bad_requests{0}, not_found{0}, loss_events{0};
  // peer cache: peer_hits = owner had it in RAM, peer_disk = owner had to read its disk for us, peer_errors = timeout/refused/bad reply,
  // peer_skipped = breaker open, peer_served = chunks WE gave to other pods (we are the owner), disk_reads = reads from local disk
  std::atomic<uint64_t> peer_hits{0}, peer_disk{0}, peer_errors{0}, peer_skipped{0}, peer_served{0}, disk_reads{0};
  std::atomic<uint64_t> live_dropped{0};   // live viewers skipped forward to a keyframe because they could not keep up
  std::atomic<uint64_t> live_slices_gold{0}, live_slices_silver{0}, live_deferred{0};   // live send slices run by the workers; deferred = scheduler queue was full
  std::atomic<double> live_wait_gold{0}, live_wait_silver{0};                           // ms the live slices waited in the scheduler queue
  std::atomic<int> active_conns{0}, busy_workers{0};
  std::atomic<double> wait_sum_gold{0}, wait_sum_silver{0};  // queue wait in ms
  std::atomic<uint64_t> wait_n_gold{0}, wait_n_silver{0};
  void add_wait(Tier t, double ms) {
    if (t == Tier::Gold) { wait_sum_gold.fetch_add(ms); ++wait_n_gold; }
    else { wait_sum_silver.fetch_add(ms); ++wait_n_silver; }
  }
};
