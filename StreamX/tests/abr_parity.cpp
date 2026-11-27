// Prints the decisions of every ABR algorithm (VOD and live profile) for a scripted pseudo-random input sequence.
// tests/abr_parity.js prints the same lines from web/js/abr.js; ctest diffs the two, so the browser and the C++ code cannot drift apart.
#include <cstdint>
#include <cstdio>

#include "abr.hpp"

int main() {
  for (int prof = 0; prof < 2; ++prof) {
    const abr::Profile P = prof ? abr::Profile::live() : abr::Profile::vod();
    const std::vector<int> ladder = prof ? std::vector<int>{400, 1200, 2500} : std::vector<int>{380, 790, 1600, 3100};
    for (const char* name : {"rate", "buffer", "hysteresis", "bola", "mpc", "rmpc"}) {
      auto algo = abr::make(name, P);
      uint32_t r = 12345u + (uint32_t)prof * 7u;
      int level = 0; abr::Ewma est(0.4);
      for (int step = 0; step < 300; ++step) {
        auto rnd = [&] { r = r * 1664525u + 1013904223u; return r >> 8; };      // 24 bits, integer maths: identical in JS
        abr::Input in;
        in.buffer_s = (double)(rnd() % (prof ? 400u : 3000u)) / 100.0;
        double sample = 200.0 + (double)(rnd() % 6000u);
        est.add(sample);
        in.sample_kbps = sample; in.last_tput_kbps = est.value(); in.last_level = level;
        in.rtt_s = (double)(rnd() % 300u) / 1000.0; in.seg_dur_s = prof ? 1.0 : 4.0;
        level = algo->choose(in, ladder);
        std::printf("%s %s %d %d\n", prof ? "live" : "vod", name, step, level);
      }
    }
  }
}
