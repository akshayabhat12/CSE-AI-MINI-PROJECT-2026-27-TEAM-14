// C entry point so the same ABR code can be compiled to WebAssembly (see tools/build_wasm.sh).
// algo: 0 = rate, 1 = buffer, 2 = hysteresis. Ladder is the 4 levels of the sample media.
#include "abr.hpp"
static abr::RateBased g_rate;
static abr::BufferBased g_buf;
static abr::Hysteresis g_hyst(std::make_unique<abr::RateBased>());
extern "C" int abr_choose(int algo, double buffer_s, double tput_kbps, int last_level,
                          int k0, int k1, int k2, int k3) {
  std::vector<int> ladder{k0, k1, k2, k3};
  abr::Input in;
  in.buffer_s = buffer_s; in.last_tput_kbps = tput_kbps; in.last_level = last_level;
  switch (algo) {
    case 0: return g_rate.choose(in, ladder);
    case 1: return g_buf.choose(in, ladder);
    default: return g_hyst.choose(in, ladder);
  }
}
