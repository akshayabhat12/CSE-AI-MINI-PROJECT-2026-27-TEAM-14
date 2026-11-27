// ABR (adaptive bitrate) algorithms. Header-only, no dependencies.
// Used by the load tester (native) and ported 1:1 to web/js/abr.js for the browser.
#pragma once
#include <algorithm>
#include <cmath>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace abr {

struct Input {
  double buffer_s = 0;        // seconds of video in the playback buffer
  double last_tput_kbps = 0;  // smoothed throughput estimate (0 = unknown)
  int last_level = 0;         // level used for the previous chunk (0 = lowest)
  double seg_dur_s = 4.0;     // chunk length
  double rtt_s = 0;           // smoothed delay before the first byte of a chunk (request latency); used by MPC
  double sample_kbps = 0;     // raw throughput of the LAST chunk (0 = none yet); used by MPC
};

// Exponentially weighted moving average of throughput samples.
class Ewma {
 public:
  explicit Ewma(double alpha = 0.4) : a_(alpha) {}
  void add(double sample_kbps) {
    est_ = init_ ? a_ * sample_kbps + (1.0 - a_) * est_ : sample_kbps;
    init_ = true;
  }
  double value() const { return init_ ? est_ : 0.0; }
  void reset() { init_ = false; est_ = 0; }
 private:
  double a_, est_ = 0;
  bool init_ = false;
};

class Algo {
 public:
  virtual ~Algo() = default;
  virtual int choose(const Input& in, const std::vector<int>& level_kbps) = 0;
  virtual const char* name() const = 0;
  virtual void reset() {}
};

// Highest level whose bitrate is at most safety * estimated throughput.
class RateBased : public Algo {
 public:
  explicit RateBased(double safety = 0.85) : safety_(safety) {}
  int choose(const Input& in, const std::vector<int>& kbps) override {
    if (kbps.empty()) return 0;
    if (in.last_tput_kbps <= 0) return 0;
    // Use the LOWER of the smoothed estimate and the last measured chunk speed: the EWMA lags, so after a sudden
    // drop it still says "fast" for several chunks; the raw sample notices on the first slow chunk. Rises are
    // still smoothed (the estimate is the lower one when the last sample was a spike).
    double est = in.last_tput_kbps;
    if (in.sample_kbps > 0) est = std::min(est, in.sample_kbps);
    int best = 0;
    for (int i = 0; i < (int)kbps.size(); ++i)
      if (kbps[i] <= safety_ * est) best = i;
    return best;
  }
  const char* name() const override { return "rate"; }
 private:
  double safety_;
};

// Buffer-based: lowest below the reservoir, highest above reservoir+cushion, linear in between.
class BufferBased : public Algo {
 public:
  BufferBased(double reservoir_s = 5.0, double cushion_s = 15.0) : r_(reservoir_s), c_(cushion_s) {}
  int choose(const Input& in, const std::vector<int>& kbps) override {
    int n = (int)kbps.size();
    if (n <= 1) return 0;
    if (in.buffer_s <= r_) return 0;
    if (in.buffer_s >= r_ + c_) return n - 1;
    int idx = (int)std::floor((in.buffer_s - r_) / c_ * (n - 1));
    return std::clamp(idx, 0, n - 1);
  }
  const char* name() const override { return "buffer"; }
 private:
  double r_, c_;
};

// Wraps another algorithm: switch up only after N consecutive "go up" decisions (one level at a
// time); switch down at once when the buffer is low, otherwise hold the current level.
class Hysteresis : public Algo {
 public:
  explicit Hysteresis(std::unique_ptr<Algo> inner, int up_after = 3, double low_buffer_s = 8.0)
      : inner_(std::move(inner)), up_after_(up_after), low_(low_buffer_s) {}
  int choose(const Input& in, const std::vector<int>& kbps) override {
    int cand = inner_->choose(in, kbps);
    int last = std::clamp(in.last_level, 0, std::max(0, (int)kbps.size() - 1));
    if (cand > last) {
      if (++up_streak_ >= up_after_) { up_streak_ = 0; return last + 1; }
      return last;
    }
    up_streak_ = 0;
    if (cand < last) return in.buffer_s < low_ ? cand : last;
    return last;
  }
  const char* name() const override { return "hysteresis"; }
  void reset() override { up_streak_ = 0; inner_->reset(); }
 private:
  std::unique_ptr<Algo> inner_;
  int up_after_;
  double low_;
  int up_streak_ = 0;
};

// Minimum dwell time between quality changes (stops flapping on a steady link). Time is media time: every decision
// is one chunk = seg_dur_s seconds, so no wall clock is needed and the browser and loadgen behave identically.
// A change is allowed once the current level has been used for `min_hold_s`; the exception is an emergency
// (buffer below `emergency_s`), where moving DOWN is always allowed so a stall is never risked for the sake of calm.
class MinHold : public Algo {
 public:
  explicit MinHold(std::unique_ptr<Algo> inner, double min_hold_s = 12.0, double emergency_s = 8.0)
      : inner_(std::move(inner)), hold_(min_hold_s), emerg_(emergency_s), held_(min_hold_s) {}
  int choose(const Input& in, const std::vector<int>& kbps) override {
    int cand = inner_->choose(in, kbps);
    int last = std::clamp(in.last_level, 0, std::max(0, (int)kbps.size() - 1));
    double seg = in.seg_dur_s > 0 ? in.seg_dur_s : 4.0;
    int out = cand;
    if (cand != last && held_ < hold_ && !(cand < last && in.buffer_s < emerg_)) out = last;
    if (out != last) held_ = 0;
    held_ += seg;
    return out;
  }
  const char* name() const override { return inner_->name(); }
  void reset() override { held_ = hold_; inner_->reset(); }
 private:
  std::unique_ptr<Algo> inner_;
  double hold_, emerg_, held_;
};

// MPC (Yin et al., SIGCOMM 2015), no machine learning: classical maths only. `make("mpc")` is the plain version;
// the constructor defaults give the extended "rmpc" (RobustMPC-style). For every chunk: predict throughput (harmonic mean of the last 5
// samples, divided by 1 + the largest recent prediction error, error capped at 0.3), then try EVERY level sequence for the next
// `horizon` chunks, simulate buffer and stalls, and keep the first step of the sequence with the best QoE:
//   (plus a small terminal term: ending the horizon with less than 12 s of buffer costs 1.0 per missing second,
//    otherwise a short horizon happily spends the whole buffer at its end)
//   Download time of a chunk = measured request latency (time to first byte) + size / predicted speed, so MPC
//   notices when many small waits (high RTT, queueing) make low levels slower than their bitrate suggests.
//   QoE = sum(bitrate in Mbps) - mu * rebuffer_seconds - sum |bitrate change in Mbps|     (mu = 4.3, same as the project's QoE)
class Mpc : public Algo {
 public:
  explicit Mpc(int horizon = 5, double mu = 4.3, double switch_w = 1.0, double buf_target_s = 12.0, double buf_w = 1.0, double err_cap = 0.3, bool use_rtt = true, const char* label = "rmpc")
      : h_(horizon), mu_(mu), sw_(switch_w), tgt_(buf_target_s), bw_(buf_w), ecap_(err_cap), use_rtt_(use_rtt), label_(label) {}
  int choose(const Input& in, const std::vector<int>& kbps) override {
    int n = (int)kbps.size();
    if (n <= 1) return 0;
    if (in.sample_kbps > 0 && in.sample_kbps != last_sample_) {   // a new measurement (a retry has none)
      last_sample_ = in.sample_kbps;
      if (pred_raw_ > 0) { errs_.push_back(std::abs(pred_raw_ - in.sample_kbps) / in.sample_kbps); if (errs_.size() > 5) errs_.pop_front(); }
      win_.push_back(in.sample_kbps); if (win_.size() > 5) win_.pop_front();
    }
    if (win_.empty()) return 0;                                   // no measurement yet: start safe
    double inv = 0; for (double x : win_) inv += 1.0 / x;
    pred_raw_ = (double)win_.size() / inv;                        // harmonic mean (punishes dips)
    double maxerr = 0; for (double e : errs_) maxerr = std::max(maxerr, e);
    double pred = pred_raw_ / (1.0 + std::min(maxerr, ecap_));                     // the "robust" discount
    best_q_ = -1e18; best_first_ = 0;
    search(in, kbps, pred, 0, in.buffer_s, std::clamp(in.last_level, 0, n - 1), 0.0, -1);
    return best_first_;
  }
  const char* name() const override { return label_; }
  void reset() override { win_.clear(); errs_.clear(); pred_raw_ = 0; last_sample_ = 0; }
 private:
  void search(const Input& in, const std::vector<int>& kbps, double pred, int depth, double buf, int prev, double q, int first) {
    if (depth == h_) { q -= bw_ * std::max(0.0, tgt_ - buf); if (q > best_q_) { best_q_ = q; best_first_ = first; } return; }
    for (int l = 0; l < (int)kbps.size(); ++l) {                  // ascending: on a tie the lower level wins
      double dl = (use_rtt_ ? in.rtt_s : 0.0) + kbps[l] * in.seg_dur_s / pred;         // seconds = request latency + transfer time
      double rebuf = std::max(0.0, dl - buf);
      double nb = std::max(0.0, buf - dl) + in.seg_dur_s;
      double nq = q + kbps[l] / 1000.0 - mu_ * rebuf - sw_ * std::abs(kbps[l] - kbps[prev]) / 1000.0;
      search(in, kbps, pred, depth + 1, nb, l, nq, depth == 0 ? l : first);
    }
  }
  int h_; double mu_, sw_, tgt_, bw_, ecap_; bool use_rtt_; const char* label_;
  std::deque<double> win_, errs_;
  double pred_raw_ = 0, last_sample_ = 0, best_q_ = 0; int best_first_ = 0;
};

// BOLA-BASIC (Spiteri, Urgaonkar, Sitaraman, INFOCOM 2016). Uses only the buffer (no speed prediction).
// Utility of level m: v_m = ln(S_m / S_0) (S = bitrate). With Q = buffer in chunks, pick the level that maximises
//     (V * (v_m + gp) - Q) / S_m
// V is chosen so that the top level is picked when the buffer reaches `target_s`:  V = (Qmax - 1) / (v_top + gp).
// Low buffer -> the cheap levels win; as the buffer fills the score of expensive levels overtakes them.
class Bola : public Algo {
 public:
  explicit Bola(double target_s = 18.0, double gp = 5.0) : target_s_(target_s), gp_(gp) {}
  int choose(const Input& in, const std::vector<int>& kbps) override {
    int n = (int)kbps.size();
    if (n <= 1) return 0;
    double seg = in.seg_dur_s > 0 ? in.seg_dur_s : 4.0;
    double q = in.buffer_s / seg, qmax = std::max(2.0, target_s_ / seg);
    double vtop = std::log((double)kbps[n - 1] / kbps[0]);
    double V = (qmax - 1.0) / (vtop + gp_);
    int best = 0; double best_score = -1e300;
    for (int m = 0; m < n; ++m) {
      double v = std::log((double)kbps[m] / kbps[0]);
      double score = (V * (v + gp_) - q) / kbps[m];
      if (score > best_score) { best_score = score; best = m; }
    }
    return best;
  }
  const char* name() const override { return "bola"; }
 private:
  double target_s_, gp_;
};

// Every algorithm above has thresholds written in seconds of playback buffer. A VOD player keeps 20-30 s; a live viewer
// holds 1-3 s (it is only about 1-3 s behind the broadcaster). The same algorithms therefore run with a Profile that
// scales those thresholds. vod() is the project's original tuning, unchanged; live() is for 1-second fragments.
struct Profile {
  double reservoir_s = 5.0, cushion_s = 15.0;     // buffer-based: lowest below the reservoir, highest above reservoir+cushion
  int up_after = 3; double low_buffer_s = 8.0;     // hysteresis: votes needed to go up; "low buffer" below which down is immediate
  double min_hold_s = 12.0, emergency_s = 8.0;     // min-hold: dwell (media seconds); below emergency a down switch is always allowed
  double bola_target_s = 18.0;                     // BOLA: buffer at which the top level is chosen
  double mpc_buf_target_s = 12.0;                  // RobustMPC: terminal buffer target
  static Profile vod() { return Profile{}; }
  static Profile live() {
    Profile p;
    p.reservoir_s = 0.8; p.cushion_s = 2.2;        // top level once 3 s are buffered
    p.up_after = 5; p.low_buffer_s = 1.5;          // 5 s of good news before a step up; drop at once below 1.5 s
    p.min_hold_s = 10.0; p.emergency_s = 1.0;
    p.bola_target_s = 3.0; p.mpc_buf_target_s = 2.5;
    return p;
  }
};

inline std::unique_ptr<Algo> make(const std::string& name, const Profile& p = Profile{}) {
  if (name == "rate") return std::make_unique<RateBased>();
  if (name == "buffer") return std::make_unique<MinHold>(std::make_unique<BufferBased>(p.reservoir_s, p.cushion_s), p.min_hold_s, p.emergency_s);
  if (name == "hysteresis") return std::make_unique<Hysteresis>(std::make_unique<RateBased>(), p.up_after, p.low_buffer_s);
  // "mpc"  = plain MPC, pure maths: harmonic mean of the last 5 speeds, buffer equation, exhaustive search of 5 chunks.
  // "rmpc" = my extended version: + error discount, terminal-buffer penalty and request-latency term.
  if (name == "mpc") return std::make_unique<Mpc>(5, 4.3, 1.0, 0.0, 0.0, 0.0, false, "mpc");
  if (name == "bola") return std::make_unique<MinHold>(std::make_unique<Bola>(p.bola_target_s), p.min_hold_s, p.emergency_s);
  if (name == "rmpc") return std::make_unique<Mpc>(5, 4.3, 1.0, p.mpc_buf_target_s, 1.0, 0.3, true, "rmpc");
  return nullptr;
}

}  // namespace abr
