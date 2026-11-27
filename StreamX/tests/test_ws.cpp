// WebSocket framing, handshake, fragmented-MP4 splitter and the live hub (hub tests use the real ffmpeg; skipped if it is missing).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "live.hpp"
#include "minitest.hpp"
#include "nlohmann/json.hpp"
#include "ws.hpp"

using namespace std::chrono_literals;
static std::string hex(const std::array<uint8_t, 20>& d) { char b[3]; std::string s; for (auto c : d) { std::snprintf(b, 3, "%02x", c); s += b; } return s; }
static const uint8_t K[4] = {0x37, 0xfa, 0x21, 0x3d};

TEST(sha1_and_accept_key_match_rfc_vectors) {
  CHECK_EQ(hex(ws::sha1("abc")), std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
  CHECK_EQ(hex(ws::sha1("")), std::string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
  CHECK_EQ(hex(ws::sha1(std::string(1000, 'a'))), std::string("291e9a6c66994949b57ba5e650361e98fc36b1ba"));
  CHECK_EQ(ws::accept_key("dGhlIHNhbXBsZSBub25jZQ=="), std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));   // RFC 6455 section 1.3
}

TEST(handshake_validation) {
  auto parse = [](const std::string& extra) {
    return http::parse_request("GET /ws/live/a HTTP/1.1\r\nHost: h:1\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" + extra + "\r\n").req;
  };
  CHECK(ws::is_upgrade(parse("")));
  auto bad = http::parse_request("GET /ws/live/a HTTP/1.1\r\nHost: h\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 8\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n").req;
  CHECK(!ws::is_upgrade(bad));
  CHECK(!ws::is_upgrade(http::parse_request("GET / HTTP/1.1\r\nHost: h\r\n\r\n").req));
  CHECK(ws::origin_ok(parse("")));                                    // no Origin: not a browser
  CHECK(ws::origin_ok(parse("Origin: https://H:1\r\n")));
  CHECK(!ws::origin_ok(parse("Origin: https://evil.example\r\n")));   // cross-site WebSocket hijacking
}

TEST(parser_rfc_example_and_roundtrips) {
  ws::Parser p; ws::Parser::Message m;
  const char ex[] = {(char)0x81, (char)0x85, 0x37, (char)0xfa, 0x21, 0x3d, 0x7f, (char)0x9f, 0x4d, 0x51, 0x58};   // RFC 6455 5.7: masked "Hello"
  p.feed(ex, sizeof ex);
  CHECK(p.next(m) == ws::Parser::Result::Message);
  CHECK_EQ(m.payload, std::string("Hello")); CHECK_EQ((int)m.opcode, (int)ws::Text);
  for (size_t n : {0u, 1u, 125u, 126u, 65535u, 65536u, 70000u}) {   // all three length encodings
    std::string pl(n, 'x'); for (size_t i = 0; i < n; ++i) pl[i] = (char)(i * 7);
    ws::Parser q(1 << 20); q.feed(ws::encode_masked(ws::Binary, pl, K).data(), ws::encode_masked(ws::Binary, pl, K).size());
    CHECK(q.next(m) == ws::Parser::Result::Message); CHECK(m.payload == pl);
  }
  CHECK_EQ(ws::encode(ws::Text, "hi").size(), (size_t)4);
  CHECK_EQ(ws::encode(ws::Binary, std::string(300, 'a')).size(), (size_t)304);
  CHECK_EQ(ws::encode(ws::Binary, std::string(70000, 'a')).size(), (size_t)70010);
}

TEST(parser_byte_by_byte_and_fragmentation) {
  ws::Parser p(1 << 16); ws::Parser::Message m;
  std::string wire = ws::encode_masked(ws::Binary, "abc", K, false) + ws::encode_masked(ws::Ping, "p", K) + ws::encode_masked(ws::Continuation, "def", K, true);
  int got = 0; std::string seq;
  for (char c : wire) { p.feed(&c, 1); while (p.next(m) == ws::Parser::Result::Message) { ++got; seq += std::to_string(m.opcode) + ":" + m.payload + ","; } }
  CHECK_EQ(got, 2);
  CHECK_EQ(seq, std::string("9:p,2:abcdef,"));                        // a ping may arrive in the middle of a fragmented message
}

TEST(parser_rejects_protocol_violations) {
  auto run = [](const std::string& wire, size_t max = 1 << 20) { ws::Parser p(max); p.feed(wire.data(), wire.size()); ws::Parser::Message m; auto r = p.next(m); return std::make_pair(r, p.error_code()); };
  std::string unmasked = ws::encode(ws::Text, "hi");
  CHECK(run(unmasked).first == ws::Parser::Result::Error); CHECK_EQ((int)run(unmasked).second, 1002);
  std::string rsv = ws::encode_masked(ws::Text, "x", K); rsv[0] |= 0x40;
  CHECK_EQ((int)run(rsv).second, 1002);
  CHECK_EQ((int)run(ws::encode_masked(ws::Ping, "x", K, false)).second, 1002);               // fragmented control frame
  CHECK_EQ((int)run(ws::encode_masked(ws::Ping, std::string(126, 'x'), K)).second, 1002);    // control frame too long
  CHECK_EQ((int)run(ws::encode_masked(ws::Continuation, "x", K)).second, 1002);              // continuation with nothing to continue
  CHECK_EQ((int)run(ws::encode_masked(3, "x", K)).second, 1002);                             // reserved opcode
  CHECK_EQ((int)run(ws::encode_masked(ws::Binary, std::string(2000, 'x'), K), 1000).second, 1009);   // too big
  std::string huge; huge.push_back((char)0x82); huge.push_back((char)0xFF); for (int i = 0; i < 8; ++i) huge.push_back((char)(i == 0 ? 0x7F : 0xFF)); huge.append(4, 0);
  CHECK((int)run(huge).second == 1002 || (int)run(huge).second == 1009);                      // absurd 64-bit length: refused before buffering
}

// ---------------------------------------------------------------- fMP4 splitter
static std::string box(const char* type, const std::string& payload) {
  uint32_t n = (uint32_t)(payload.size() + 8); std::string s;
  s.push_back((char)(n >> 24)); s.push_back((char)(n >> 16)); s.push_back((char)(n >> 8)); s.push_back((char)n); s.append(type, 4); return s + payload;
}
static std::string be32(uint32_t v) { std::string s; for (int i = 3; i >= 0; --i) s.push_back((char)(v >> (i * 8))); return s; }

TEST(splitter_synthetic_stream_cut_anywhere) {
  std::string tkhd = box("tkhd", std::string("\0\0\0\0", 4) + std::string(8, '\0') + be32(1) + std::string(60, '\0'));
  std::string hdlr = box("hdlr", std::string(8, '\0') + "vide" + std::string(12, '\0'));
  std::string moov = box("moov", box("trak", tkhd + box("mdia", hdlr)));
  std::string init = box("ftyp", "isomiso2") + moov;
  auto frag = [&](bool key) {   // moof(traf(tfhd, trun with first_sample_flags)) + mdat
    std::string tfhd = box("tfhd", std::string("\0\2\0\0", 4) + be32(1));            // flags 0x20? (no) - plain track id only
    std::string trun = box("trun", std::string("\0\0\0\5", 4) + be32(1) + be32(0) + be32(key ? 0x02000000u : 0x01010000u));   // flags: data_offset + first_sample_flags
    return box("moof", box("traf", tfhd + trun)) + box("mdat", std::string(20, 'm'));
  };
  std::string stream = init + frag(true) + frag(false) + frag(false) + frag(true);
  live::Mp4Splitter sp; std::vector<live::Piece> out;
  for (char c : stream) CHECK(sp.feed(&c, 1, out));
  CHECK_EQ(out.size(), (size_t)5);
  CHECK(out[0].kind == live::Piece::Init); CHECK(out[0].data == init);
  CHECK(out[1].key); CHECK(!out[2].key); CHECK(!out[3].key); CHECK(out[4].key);
  std::string all; for (auto& p : out) all += p.data;
  CHECK(all == stream);                                                                // byte-exact: nothing lost or reordered
  CHECK_EQ(sp.video_track(), 1);
  live::Mp4Splitter bad; std::vector<live::Piece> o2;
  CHECK(!bad.feed("\0\0\0\0free", 8, o2));                                             // size 0 = "until end of file": not allowed on a live pipe
  live::Mp4Splitter bad2; CHECK(!bad2.feed(box("moof", "x").data(), 9, o2));           // moof before moov
}

// ---------------------------------------------------------------- real ffmpeg
static bool have_ffmpeg() { return std::system("ffmpeg -version >/dev/null 2>&1") == 0; }

TEST(splitter_real_ffmpeg_output) {
  if (!have_ffmpeg()) { std::cout << "  (ffmpeg missing: skipped)\n"; return; }
  std::string f = "/tmp/streamx_split_test.mp4";
  std::string cmd = "ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=30 -f lavfi -i sine=frequency=440 -t 4 "
                    "-c:v libx264 -preset ultrafast -g 30 -keyint_min 30 -sc_threshold 0 -pix_fmt yuv420p -c:a aac -f mp4 "
                    "-movflags +frag_keyframe+empty_moov+default_base_moof " + f;
  CHECK_EQ(std::system(cmd.c_str()), 0);
  FILE* fp = std::fopen(f.c_str(), "rb"); CHECK(fp != nullptr); if (!fp) return;
  std::string data; char b[1000]; size_t n; while ((n = std::fread(b, 1, sizeof b, fp)) > 0) data.append(b, n); std::fclose(fp);
  live::Mp4Splitter sp; std::vector<live::Piece> out;
  for (size_t i = 0; i < data.size(); i += 777) CHECK(sp.feed(data.data() + i, std::min<size_t>(777, data.size() - i), out));
  CHECK(out.size() > 3);
  CHECK(out[0].kind == live::Piece::Init);
  CHECK(sp.codecs().rfind("avc1.", 0) == 0);
  CHECK(sp.codecs().find("mp4a.40.2") != std::string::npos);
  int keys = 0; for (auto& p : out) if (p.kind == live::Piece::Fragment && p.key) ++keys;
  std::cout << "  codecs=" << sp.codecs() << " pieces=" << out.size() << " video-keyframe fragments=" << keys << "\n";
  CHECK(keys >= 3);                                   // 4 s with a keyframe every second
  CHECK(out[1].key);                                  // the stream starts with a keyframe
  size_t sum = 0; for (auto& p : out) sum += p.data.size();
  CHECK(sum <= data.size() && data.size() - sum < 4096);   // only a trailing mfra/free box may be left out
}

struct FakeSub : live::Subscriber {
  std::mutex m; std::vector<live::MsgPtr> got; bool finished = false;
  void push(const live::MsgPtr& x) override { std::lock_guard<std::mutex> lk(m); got.push_back(x); }
  void finish(const std::string&) override { std::lock_guard<std::mutex> lk(m); finished = true; }
  size_t count() { std::lock_guard<std::mutex> lk(m); return got.size(); }
  bool done() { std::lock_guard<std::mutex> lk(m); return finished; }
};
template <class F> static bool wait_for(F f, int ms) { for (int i = 0; i < ms / 20; ++i) { if (f()) return true; std::this_thread::sleep_for(20ms); } return f(); }

TEST(hub_test_channel_fanout_late_join_and_stop) {
  if (!have_ffmpeg()) { std::cout << "  (ffmpeg missing: skipped)\n"; return; }
  live::Hub hub("ffmpeg", 2, 3);
  std::string err;
  CHECK(!hub.start("Bad Id", "x", "test", err));
  CHECK(!hub.start("ok", "x", "nonsense", err));
  CHECK(hub.start("t1", "Test one", "test", err));
  CHECK(!hub.start("t1", "again", "test", err));                       // already running
  CHECK(hub.subscribe("nope", std::make_shared<FakeSub>()) == live::Hub::Join::NoChannel);
  auto early = std::make_shared<FakeSub>();
  CHECK(wait_for([&] { return hub.subscribe("t1", early) == live::Hub::Join::Ok || false; }, 15000) || early->count() > 0);
  // wait until a few fragments have arrived (real time: ~1 s each)
  CHECK(wait_for([&] { return early->count() >= 6; }, 15000));
  {
    std::lock_guard<std::mutex> lk(early->m);
    const std::string& hb = early->got[0]->bytes;
    size_t hdr = ((uint8_t)hb[1] & 0x7F) == 126 ? 4 : 2;                           // the hello now lists the ladder: its payload is longer than 125 bytes
    auto j = nlohmann::json::parse(hb.substr(hdr));
    CHECK_EQ(j["ladder"].size(), live::ladder().size()); CHECK_EQ(j["level"].get<int>(), 0);
    CHECK_EQ(j["type"].get<std::string>(), std::string("hello"));
    CHECK(j["mime"].get<std::string>().find("avc1.") != std::string::npos);
    CHECK(!early->got[1]->media);                                                  // init segment is never droppable
    CHECK(early->got[2]->media && early->got[2]->key && early->got[2]->rend == 0);   // first media message starts at a keyframe, on the start rung
  }
  auto late = std::make_shared<FakeSub>();
  CHECK(hub.subscribe("t1", late) == live::Hub::Join::Ok);
  CHECK(late->count() >= 3);                                                       // hello + init + at least the current keyframe
  { std::lock_guard<std::mutex> lk(late->m); CHECK(late->got[2]->key); }           // a late viewer's decoder starts at a keyframe
  auto s3 = std::make_shared<FakeSub>(), s4 = std::make_shared<FakeSub>();
  CHECK(hub.subscribe("t1", s3) == live::Hub::Join::Ok);                           // 3rd viewer (limit 3)
  CHECK(hub.subscribe("t1", s4) == live::Hub::Join::Full);
  hub.unsubscribe("t1", s3.get());
  CHECK(hub.subscribe("t1", s4) == live::Hub::Join::Ok);
  CHECK_EQ(hub.total_viewers(), 3);
  CHECK(hub.stop("t1"));
  CHECK(wait_for([&] { return early->done() && late->done(); }, 10000));           // viewers are told the stream ended
  live::ChannelInfo ci; CHECK(hub.info("t1", ci)); CHECK_EQ(ci.state, std::string("ended"));
  hub.stop_all();
}

// ---- ladder switching: rung changes happen only at aligned keyframes, with no repeated or missing GOP
static bool is_level_msg(const live::MsgPtr& m) { return !m->media && m->rend < 0 && m->bytes.find("\"type\":\"level\"") != std::string::npos; }

TEST(hub_ladder_switches_at_keyframes_and_respects_the_plan_cap) {
  if (!have_ffmpeg()) { std::cout << "  (ffmpeg missing: skipped)\n"; return; }
  live::Hub hub("ffmpeg", 2, 10);
  std::string err;
  CHECK(hub.start("lad", "ladder", "test", err));
  auto gold = std::make_shared<FakeSub>(), silver = std::make_shared<FakeSub>();
  CHECK(wait_for([&] { live::ChannelInfo i; return hub.info("lad", i) && i.state == "live"; }, 30000));
  live::ChannelInfo ci; hub.info("lad", ci); CHECK(ci.error.empty());               // every rung announced the same codec string
  CHECK(hub.subscribe("lad", gold, 2, 0) == live::Hub::Join::Ok);
  CHECK(hub.subscribe("lad", silver, 1, 0) == live::Hub::Join::Ok);                 // Silver: top rung is 480p
  CHECK(wait_for([&] { return gold->count() >= 4; }, 10000));
  CHECK(hub.request_level("lad", gold.get(), 2));
  CHECK(hub.request_level("lad", silver.get(), 2));                                 // asks for 720p, will be clamped to 480p
  CHECK(wait_for([&] { std::lock_guard<std::mutex> lk(gold->m); for (auto& m : gold->got) if (is_level_msg(m)) return true; return false; }, 15000));
  CHECK(wait_for([&] { return gold->count() >= 14; }, 15000));
  {
    std::lock_guard<std::mutex> lk(gold->m);
    size_t at = 0; for (size_t i = 0; i < gold->got.size(); ++i) if (is_level_msg(gold->got[i])) { at = i; break; }
    CHECK(at > 0); CHECK(at + 2 < gold->got.size());
    CHECK(gold->got[at + 1]->rend == 2 && !gold->got[at + 1]->media);              // the new rung's init segment comes right after the notice
    CHECK(gold->got[at + 2]->rend == 2 && gold->got[at + 2]->key);                 // and the first fragment of the new rung is a keyframe
    int last_rung0_gop = -1, first_rung2_gop = -1; bool mixed_after = false;
    for (size_t i = 0; i < gold->got.size(); ++i) {
      auto& m = gold->got[i]; if (!m->media) continue;
      if (i < at && m->rend == 0) last_rung0_gop = m->gop;
      if (i > at) { if (first_rung2_gop < 0 && m->key) first_rung2_gop = m->gop; if (m->rend != 2) mixed_after = true; }
    }
    CHECK(!mixed_after);                                                            // after the switch only the new rung is sent
    CHECK_EQ(first_rung2_gop, last_rung0_gop + 1);                                  // the new rung continues with the NEXT GOP: nothing repeated, nothing skipped
  }
  CHECK(hub.request_level("lad", gold.get(), 0));                                   // and back down
  CHECK(wait_for([&] { std::lock_guard<std::mutex> lk(gold->m); int n = 0; for (auto& m : gold->got) if (is_level_msg(m)) ++n; return n >= 2; }, 15000));
  {
    std::lock_guard<std::mutex> lk(silver->m);
    int max_rung = 0; int levels = 0; for (auto& m : silver->got) { if (m->media) max_rung = std::max(max_rung, m->rend); if (is_level_msg(m)) ++levels; }
    CHECK_EQ(max_rung, 1); CHECK(levels >= 1);                                      // the plan cap held: 480p at most
  }
  live::ChannelInfo c2; hub.info("lad", c2); CHECK_EQ(c2.viewers_by_level.size(), live::ladder().size());
  hub.stop_all();
}

TEST(hub_limits_browser_channel_and_missing_encoder) {
  live::Hub hub("ffmpeg", 1, 10);
  std::string err;
  live::Hub nohub("/nonexistent/ffmpeg-binary", 1, 10);
  bool started = nohub.start("x", "x", "test", err);   // posix_spawnp may fail at once, or the child exits: either way the channel must end with an error
  if (started) { CHECK(wait_for([&] { live::ChannelInfo i; return nohub.info("x", i) && i.state == "ended"; }, 5000)); live::ChannelInfo i; nohub.info("x", i); CHECK(!i.error.empty()); }
  else CHECK(!err.empty());
  if (!have_ffmpeg()) return;
  CHECK(hub.start("b1", "browser", "browser", err));
  CHECK(!hub.start("b2", "second", "test", err));                                  // channel limit
  std::string e2;
  CHECK(hub.attach_ingest("b1", e2));
  CHECK(!hub.attach_ingest("b1", e2));                                             // one broadcaster per channel
  CHECK(!hub.attach_ingest("zzz", e2));
  CHECK(hub.ingest("b1", std::string("garbage that is not a video")));
  hub.detach_ingest("b1");                                                         // broadcaster left: ffmpeg gets EOF and the channel ends
  CHECK(wait_for([&] { live::ChannelInfo i; return hub.info("b1", i) && i.state == "ended"; }, 15000));
  live::ChannelInfo i; hub.info("b1", i); CHECK(!i.error.empty());                 // it never produced video: the reason is reported
  hub.stop_all();
}

MINITEST_MAIN
