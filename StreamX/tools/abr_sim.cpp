// Offline ABR comparison: plays a long video over a bandwidth trace with each algorithm and prints QoE.
// No server, no network, repeatable. Uses the SAME abr.hpp as the load tester.
//   ./build/abr_sim [--trace traces/stepdown.csv] [--chunks 150] [--seg 4]
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "abr.hpp"

static std::vector<std::pair<double,double>> load(const char* f) {
  std::vector<std::pair<double,double>> v; std::ifstream in(f); std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    double t, k;
    if (sscanf(line.c_str(), "%lf,%lf", &t, &k) == 2) v.push_back({t, k});
  }
  return v;
}
static double bw_at(const std::vector<std::pair<double,double>>& tr, double t) {   // looped trace
  double len = tr.back().first + 1; t = std::fmod(t, len); double k = tr[0].second;
  for (auto& p : tr) { if (p.first <= t) k = p.second; }
  return k;
}

int main(int argc, char** argv) {
  const char* trace = "traces/stepdown.csv"; int chunks = 150; double seg = 4;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--trace")) trace = argv[i + 1]; else if (!strcmp(argv[i], "--chunks")) chunks = atoi(argv[i + 1]); else if (!strcmp(argv[i], "--seg")) seg = atof(argv[i + 1]);
  }
  auto tr = load(trace); if (tr.empty()) { fprintf(stderr, "cannot read trace\n"); return 1; }
  const std::vector<int> L{380, 790, 1600, 3100};
  printf("trace=%s chunks=%d (%.0f s each)\n%-11s %9s %9s %8s %9s %8s\n", trace, chunks, seg, "algo", "avg kbps", "rebuf s", "stalls", "switches", "QoE");
  for (const char* name : {"rate", "buffer", "hysteresis", "bola", "mpc", "rmpc"}) {
    auto a = abr::make(name); abr::Ewma est(0.4);
    double t = 0, buf = 0, rebuf = 0, sum_m = 0, sum_sw = 0, prev = -1, sum_k = 0, sample = 0; int level = 0, stalls = 0, sw = 0, last = -1;
    for (int i = 0; i < chunks; ++i) {
      abr::Input in; in.buffer_s = buf; in.last_tput_kbps = est.value(); in.last_level = level; in.seg_dur_s = seg; in.sample_kbps = sample;
      level = i == 0 ? 0 : a->choose(in, L);
      if (last >= 0 && level != last) ++sw;
      last = level;
      double bits = L[level] * seg, dl = 0, rem = bits;                       // kbit; integrate over the trace in 50 ms steps
      while (rem > 0) { double k = bw_at(tr, t + dl); double step = 0.05; if (k * step >= rem) { dl += rem / k; rem = 0; } else { rem -= k * step; dl += step; } }
      if (i > 0) { if (dl > buf) { rebuf += dl - buf; ++stalls; buf = 0; } else buf -= dl; }   // playback starts after chunk 0
      buf += seg; t += dl; sample = bits / dl; est.add(sample);
      if (buf > 30) { t += buf - 30; buf = 30; }                                // player pauses downloads when buffer is full
      double m = L[level] / 1000.0; sum_m += m; sum_k += L[level]; if (prev >= 0) sum_sw += std::abs(m - prev); prev = m;
    }
    printf("%-11s %9.0f %9.1f %8d %9d %8.1f\n", name, sum_k / chunks, rebuf, stalls, sw, sum_m - 4.3 * rebuf - 1.0 * sum_sw);
  }
}
