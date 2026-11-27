#include "abr.hpp"
#include "minitest.hpp"

static const std::vector<int> L{380, 790, 1600, 3100};

TEST(ewma_smooths) {
  abr::Ewma e(0.5);
  CHECK(e.value() == 0.0);
  e.add(1000); CHECK(e.value() == 1000.0);
  e.add(2000); CHECK(e.value() == 1500.0);
}
TEST(rate_based_picks_highest_that_fits) {
  abr::RateBased a;
  abr::Input in; in.last_tput_kbps = 0;      CHECK_EQ(a.choose(in, L), 0);     // unknown speed
  in.last_tput_kbps = 500;                   CHECK_EQ(a.choose(in, L), 0);
  in.last_tput_kbps = 1000;                  CHECK_EQ(a.choose(in, L), 1);     // 0.85*1000 = 850 >= 790
  in.last_tput_kbps = 2000;                  CHECK_EQ(a.choose(in, L), 2);
  in.last_tput_kbps = 10000;                 CHECK_EQ(a.choose(in, L), 3);
}
TEST(buffer_based_maps_buffer_to_level) {
  abr::BufferBased a;                         // reservoir 5 s, cushion 15 s
  abr::Input in;
  in.buffer_s = 2;   CHECK_EQ(a.choose(in, L), 0);
  in.buffer_s = 5;   CHECK_EQ(a.choose(in, L), 0);
  in.buffer_s = 12;  CHECK_EQ(a.choose(in, L), 1);   // (12-5)/15*3 = 1.4
  in.buffer_s = 17;  CHECK_EQ(a.choose(in, L), 2);   // 2.4
  in.buffer_s = 25;  CHECK_EQ(a.choose(in, L), 3);
}
TEST(hysteresis_switches_up_slowly_and_down_when_buffer_low) {
  abr::Hysteresis h(std::make_unique<abr::RateBased>());
  abr::Input in; in.last_tput_kbps = 10000; in.last_level = 0; in.buffer_s = 20;
  CHECK_EQ(h.choose(in, L), 0);               // 1st "up" vote: hold
  CHECK_EQ(h.choose(in, L), 0);               // 2nd: hold
  CHECK_EQ(h.choose(in, L), 1);               // 3rd: move up ONE level
  in.last_level = 1;
  CHECK_EQ(h.choose(in, L), 1);               // streak restarted
  in.last_tput_kbps = 400; in.last_level = 3; in.buffer_s = 20;
  CHECK_EQ(h.choose(in, L), 3);               // speed dropped but buffer is healthy: hold
  in.buffer_s = 3;
  CHECK_EQ(h.choose(in, L), 0);               // buffer low: drop at once
}
TEST(mpc_starts_safe_then_follows_throughput) {
  abr::Mpc m; abr::Input in; in.buffer_s = 12; in.seg_dur_s = 4; in.last_level = 0;
  CHECK_EQ(m.choose(in, L), 0);                           // no sample yet
  in.sample_kbps = 10000;  CHECK_EQ(m.choose(in, L), 3);  // plenty of speed and buffer: top level
  m.reset(); in.sample_kbps = 300; in.buffer_s = 2;       // very slow, small buffer
  CHECK_EQ(m.choose(in, L), 0);
}
TEST(mpc_avoids_stall_a_rate_rule_would_risk) {
  abr::Mpc m; abr::Input in; in.seg_dur_s = 4; in.last_level = 3; in.buffer_s = 1; in.sample_kbps = 3000;
  int lv = m.choose(in, L);                               // 3100 kbps chunk at 3000 kbps with 1 s buffer would stall
  CHECK(lv < 3);
}
TEST(mpc_harmonic_mean_punishes_a_dip) {
  abr::Mpc m; abr::Input in; in.seg_dur_s = 4; in.buffer_s = 8; in.last_level = 2;
  for (double s : {4000.0, 4000.0, 4000.0, 400.0}) { in.sample_kbps = s; m.choose(in, L); }
  in.sample_kbps = 4000;
  CHECK(m.choose(in, L) <= 2);                            // the dip is still remembered: no jump to 720p
}
TEST(mpc_high_latency_lowers_quality) {
  abr::Input in; in.seg_dur_s = 4; in.buffer_s = 6; in.last_level = 2; in.sample_kbps = 3600;
  abr::Mpc a; int no_lat = a.choose(in, L);
  abr::Mpc b; in.rtt_s = 2.5;                              // every request waits 2.5 s before data flows
  int lat = b.choose(in, L);
  CHECK(lat <= no_lat);
}
TEST(bola_maps_buffer_to_level_monotonically) {
  abr::Bola b; abr::Input in; in.seg_dur_s = 4;
  int prev = -1;
  for (double buf : {0.0, 2.0, 4.0, 6.0, 8.0, 10.0, 12.0, 14.0, 16.0, 18.0, 24.0, 40.0}) {
    in.buffer_s = buf; int lv = b.choose(in, L);
    CHECK(lv >= prev); prev = lv;                       // more buffer never lowers the quality
  }
  in.buffer_s = 0;  CHECK_EQ(b.choose(in, L), 0);        // empty buffer -> cheapest
  in.buffer_s = 30; CHECK_EQ(b.choose(in, L), 3);        // full buffer -> best
}
TEST(bola_ignores_throughput) {
  abr::Bola b; abr::Input in; in.seg_dur_s = 4; in.buffer_s = 10;
  in.sample_kbps = 100; in.last_tput_kbps = 100; int a = b.choose(in, L);
  in.sample_kbps = 9000; in.last_tput_kbps = 9000; int c = b.choose(in, L);
  CHECK_EQ(a, c);
}
TEST(rate_uses_lower_of_estimate_and_last_sample) {
  abr::RateBased a; abr::Input in; in.last_tput_kbps = 6000;
  in.sample_kbps = 500;  CHECK_EQ(a.choose(in, L), 0);    // drop noticed on the first slow chunk
  in.sample_kbps = 0;    CHECK_EQ(a.choose(in, L), 3);    // no sample: estimate alone
  in.last_tput_kbps = 1000; in.sample_kbps = 9000; CHECK_EQ(a.choose(in, L), 1);  // spike not trusted
}
TEST(min_hold_blocks_flapping_but_allows_emergency_down) {
  abr::MinHold m(std::make_unique<abr::BufferBased>());
  abr::Input in; in.seg_dur_s = 4;
  in.buffer_s = 30; in.last_level = 0;  CHECK_EQ(m.choose(in, L), 3);   // first change allowed
  in.buffer_s = 14; in.last_level = 3;  CHECK_EQ(m.choose(in, L), 3);   // wants 1, held 4 s < 12 s
  CHECK_EQ(m.choose(in, L), 3);                                          // held 8 s
  CHECK_EQ(m.choose(in, L), 1);                                          // held 12 s -> released
  m.reset();
  in.buffer_s = 30; in.last_level = 0;  m.choose(in, L);
  in.buffer_s = 5;  in.last_level = 3;  CHECK_EQ(m.choose(in, L), 0);   // emergency: buffer < 8 s
}
// ---- live profile: the same algorithms, thresholds scaled to a 1-3 s buffer (VOD defaults must not change)
static const std::vector<int> LL{400, 1200, 2500};
TEST(vod_profile_is_the_original_tuning) {
  abr::Profile v = abr::Profile::vod();
  CHECK_EQ(v.reservoir_s, 5.0); CHECK_EQ(v.cushion_s, 15.0); CHECK_EQ(v.up_after, 3); CHECK_EQ(v.low_buffer_s, 8.0);
  CHECK_EQ(v.min_hold_s, 12.0); CHECK_EQ(v.emergency_s, 8.0); CHECK_EQ(v.bola_target_s, 18.0); CHECK_EQ(v.mpc_buf_target_s, 12.0);
  auto a = abr::make("buffer"), b = abr::make("buffer", v);               // default argument == vod()
  abr::Input in; in.buffer_s = 12; CHECK_EQ(a->choose(in, L), b->choose(in, L));
}
TEST(live_profile_buffer_based_uses_a_one_to_three_second_range) {
  auto vod = abr::make("buffer"), live = abr::make("buffer", abr::Profile::live());
  abr::Input in; in.buffer_s = 3.0; in.seg_dur_s = 1.0;
  CHECK_EQ(vod->choose(in, LL), 0);                                         // VOD tuning: 3 s is below the 5 s reservoir -> always lowest
  CHECK_EQ(live->choose(in, LL), 2);                                        // live tuning: 3 s is a full buffer -> top rung
  auto live2 = abr::make("buffer", abr::Profile::live()); in.buffer_s = 0.5; CHECK_EQ(live2->choose(in, LL), 0);
}
TEST(live_profile_hysteresis_drops_below_1_5_s_and_climbs_after_5_votes) {
  auto h = abr::make("hysteresis", abr::Profile::live());
  abr::Input in; in.last_tput_kbps = 10000; in.sample_kbps = 10000; in.last_level = 0; in.buffer_s = 2.0; in.seg_dur_s = 1.0;
  for (int i = 0; i < 4; ++i) CHECK_EQ(h->choose(in, LL), 0);               // four votes: hold
  CHECK_EQ(h->choose(in, LL), 1);                                           // fifth: one step up
  in.last_tput_kbps = 300; in.sample_kbps = 300; in.last_level = 2; in.buffer_s = 2.0;
  CHECK_EQ(h->choose(in, LL), 2);                                           // slow link but 2 s buffered: hold
  in.buffer_s = 1.0;
  CHECK_EQ(h->choose(in, LL), 0);                                           // below 1.5 s: drop at once
}
TEST(live_profile_bola_and_rmpc_stay_sane_on_a_small_buffer) {
  auto bola = abr::make("bola", abr::Profile::live());
  abr::Input in; in.seg_dur_s = 1.0; in.last_level = 0;
  in.buffer_s = 0.4; int lo = bola->choose(in, LL);
  auto bola2 = abr::make("bola", abr::Profile::live()); in.buffer_s = 2.9; int hi = bola2->choose(in, LL);
  CHECK(lo == 0); CHECK(hi == 2);                                           // empty buffer -> cheapest, nearly full -> best
  auto m = abr::make("rmpc", abr::Profile::live());
  in.buffer_s = 2.0; in.sample_kbps = 6000; in.last_tput_kbps = 6000; in.rtt_s = 0.02;
  int up = 0; for (int i = 0; i < 6; ++i) { in.last_level = up; up = m->choose(in, LL); }
  CHECK_EQ(up, 2);                                                          // fast link: reaches the top rung
  auto m2 = abr::make("rmpc", abr::Profile::live());
  in.sample_kbps = 500; in.last_tput_kbps = 500; in.last_level = 2; int dn = 2; for (int i = 0; i < 4; ++i) { in.last_level = dn; dn = m2->choose(in, LL); }
  CHECK_EQ(dn, 0);                                                          // 500 kbps link: 400 kbps rung is the only one that fits
}
TEST(factory) {
  CHECK(abr::make("rate") != nullptr); CHECK(abr::make("buffer") != nullptr);
  CHECK(abr::make("hysteresis") != nullptr); CHECK(abr::make("mpc") != nullptr); CHECK(abr::make("rmpc") != nullptr); CHECK(abr::make("bola") != nullptr); CHECK(abr::make("nope") == nullptr);
}
MINITEST_MAIN
