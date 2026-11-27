// End-to-end live streaming: a real Server on a free port, the real ffmpeg test source, raw-socket WebSocket clients.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <iostream>
#include <thread>

#include "minitest.hpp"
#include "server.hpp"

using json = nlohmann::json;
using namespace std::chrono_literals;

struct Resp { int status = 0; std::string head, body; };
static int tcp(int port, int rcvbuf = 0) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (rcvbuf) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);   // must be set before connect
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(fd, (sockaddr*)&a, sizeof a) < 0) { close(fd); return -1; }
  timeval tv{20, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  return fd;
}
static Resp hreq(int port, const std::string& raw) {
  Resp r; int fd = tcp(port); if (fd < 0) return r;
  send(fd, raw.data(), raw.size(), MSG_NOSIGNAL);
  std::string buf; char tmp[65536]; size_t he;
  while ((he = buf.find("\r\n\r\n")) == std::string::npos) { ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) { close(fd); return r; } buf.append(tmp, n); }
  r.head = buf.substr(0, he); r.status = std::atoi(r.head.substr(9, 3).c_str());
  size_t cl = r.head.find("Content-Length: "); size_t len = cl == std::string::npos ? 0 : std::stoul(r.head.substr(cl + 16));
  buf.erase(0, he + 4);
  while (buf.size() < len) { ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) break; buf.append(tmp, n); }
  r.body = buf; close(fd); return r;
}
static std::string GET(const std::string& p, const std::string& extra = "") { return "GET " + p + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" + extra + "\r\n"; }
static std::string POST(const std::string& p, const std::string& body) { return "POST " + p + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body; }
static std::string upgrade_req(const std::string& path, const std::string& extra = "") {
  return "GET " + path + " HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" + extra + "\r\n";
}

// A minimal WebSocket client (server frames are unmasked, ours are masked).
struct WsClient {
  int fd = -1; std::string buf; int status = 0;
  bool open(int port, const std::string& path, const std::string& extra = "", int rcvbuf = 0) {
    fd = tcp(port, rcvbuf); if (fd < 0) return false;
    auto rq = upgrade_req(path, extra); send(fd, rq.data(), rq.size(), MSG_NOSIGNAL);
    size_t he; char tmp[65536];
    while ((he = buf.find("\r\n\r\n")) == std::string::npos) { ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) return false; buf.append(tmp, n); }
    std::string head = buf.substr(0, he); status = std::atoi(head.substr(9, 3).c_str()); buf.erase(0, he + 4);
    if (status == 101 && head.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == std::string::npos) return false;
    return true;
  }
  // next server frame: opcode, payload. false on close / timeout
  bool read(int& op, std::string& pl) {
    char tmp[65536];
    for (;;) {
      if (buf.size() >= 2) {
        size_t len = (uint8_t)buf[1] & 0x7F, hdr = 2;
        if (len == 126) { if (buf.size() >= 4) { len = ((uint8_t)buf[2] << 8) | (uint8_t)buf[3]; hdr = 4; } else len = (size_t)-1; }
        else if (len == 127) { if (buf.size() >= 10) { len = 0; for (int i = 0; i < 8; ++i) len = (len << 8) | (uint8_t)buf[2 + i]; hdr = 10; } else len = (size_t)-1; }
        if (len != (size_t)-1 && buf.size() >= hdr + len) { op = (uint8_t)buf[0] & 0x0F; pl = buf.substr(hdr, len); buf.erase(0, hdr + len); return true; }
      }
      ssize_t n = recv(fd, tmp, sizeof tmp, 0);
      if (n <= 0) return false;
      buf.append(tmp, n);
    }
  }
  void send_frame(uint8_t op, const std::string& pl) { static const uint8_t k[4] = {1, 2, 3, 4}; auto f = ws::encode_masked(op, pl, k); send(fd, f.data(), f.size(), MSG_NOSIGNAL); }
  ~WsClient() { if (fd >= 0) close(fd); }
};

static Config cfg(const std::string& db) {
  Config c; c.port = 0; c.root = "/tmp/streamx_live_root"; c.db = db; c.workers = 2; c.cache_mb = 1; c.live_queue_silver_kb = 64;   // tiny queue: slow viewers are skipped quickly
  std::remove(db.c_str()); return c;
}
static bool wait_live(int port, const std::string& id, int seconds) {
  for (int i = 0; i < seconds * 10; ++i) {
    auto r = hreq(port, GET("/api/live"));
    auto j = json::parse(r.body, nullptr, false);
    if (j.is_object()) for (auto& ch : j["channels"]) if (ch["id"] == id && ch["state"] == "live") return true;
    std::this_thread::sleep_for(100ms);
  }
  return false;
}
static bool have_ffmpeg() { return std::system("ffmpeg -version >/dev/null 2>&1 && ffprobe -version >/dev/null 2>&1 && bash --version >/dev/null 2>&1") == 0; }

TEST(live_end_to_end_viewer_ping_errors_and_slow_viewer) {
  if (!have_ffmpeg()) { std::cout << "  (ffmpeg missing: skipped)\n"; return; }
  (void)!std::system("mkdir -p /tmp/streamx_live_root/web /tmp/streamx_live_root/media");
  Server s(cfg("/tmp/streamx_live.db"));
  std::string err; CHECK(s.start(err)); if (!err.empty()) std::cerr << err << "\n";
  int port = s.port();

  // --- before anything is live
  CHECK_EQ(hreq(port, upgrade_req("/ws/live/main")).status, 404);                 // no such channel
  CHECK_EQ(hreq(port, GET("/ws/live/main")).status, 426);                         // plain GET: upgrade required
  CHECK_EQ(hreq(port, upgrade_req("/ws/live/Bad..Id")).status, 404);
  CHECK_EQ(hreq(port, upgrade_req("/ws/live/main", "Origin: http://evil.example\r\n")).status, 403);   // cross-site hijack attempt
  CHECK_EQ(hreq(port, POST("/api/live/start", "{\"id\":\"BAD ID\",\"source\":\"test\"}")).status, 400);
  CHECK_EQ(hreq(port, POST("/api/live/start", "{\"id\":\"main\",\"title\":\"E2E\",\"source\":\"test\"}")).status, 200);
  CHECK_EQ(hreq(port, POST("/api/live/start", "{\"id\":\"main\",\"source\":\"test\"}")).status, 409);   // already running
  CHECK(wait_live(port, "main", 20));

  // --- a viewer: 101, hello, init, then fragments that each begin with a moof box
  WsClient v;
  CHECK(v.open(port, "/ws/live/main", "Origin: http://x\r\n")); CHECK_EQ(v.status, 101);
  int op; std::string pl;
  CHECK(v.read(op, pl)); CHECK_EQ(op, (int)ws::Text);
  auto hello = json::parse(pl); CHECK_EQ(hello["type"].get<std::string>(), std::string("hello")); CHECK_EQ(hello["title"].get<std::string>(), std::string("E2E"));
  CHECK(hello["mime"].get<std::string>().find("avc1.") != std::string::npos);
  CHECK(v.read(op, pl)); CHECK_EQ(op, (int)ws::Binary); CHECK(pl.size() > 100 && pl.substr(4, 4) == "ftyp");   // init segment
  int frags = 0; bool all_moof = true;
  while (frags < 4 && v.read(op, pl)) { if (op == ws::Binary) { ++frags; all_moof = all_moof && pl.size() > 8 && pl.substr(4, 4) == "moof"; } }
  CHECK_EQ(frags, 4); CHECK(all_moof);

  // --- ping/pong and clean close
  v.send_frame(ws::Ping, "hello");
  bool pong = false; for (int i = 0; i < 400 && !pong; ++i) { if (!v.read(op, pl)) break; if (op == ws::Pong && pl == "hello") pong = true; }
  CHECK(pong);

  // --- protocol violation: unmasked frame from the client -> close 1002
  { WsClient bad; CHECK(bad.open(port, "/ws/live/main")); auto f = ws::encode(ws::Text, "unmasked"); send(bad.fd, f.data(), f.size(), MSG_NOSIGNAL);
    int code = 0; for (int i = 0; i < 400; ++i) { if (!bad.read(op, pl)) break; if (op == ws::Close && pl.size() >= 2) { code = ((uint8_t)pl[0] << 8) | (uint8_t)pl[1]; break; } }
    CHECK_EQ(code, 1002); }

  // --- slow viewer: tiny receive buffer, never reads. The server must neither stall nor grow without bound: it skips the viewer ahead.
  WsClient slow; CHECK(slow.open(port, "/ws/live/main", "", 2048));
  auto before = json::parse(hreq(port, GET("/api/stats")).body)["live"]["dropped"].get<uint64_t>();
  uint64_t after = before;
  for (int i = 0; i < 300 && after == before; ++i) { std::this_thread::sleep_for(100ms); after = json::parse(hreq(port, GET("/api/stats")).body)["live"]["dropped"].get<uint64_t>(); }
  CHECK(after > before);
  // the healthy viewer was not affected while the slow one fell behind
  frags = 0; while (frags < 2 && v.read(op, pl)) if (op == ws::Binary) ++frags;
  CHECK_EQ(frags, 2);
  // once the slow viewer reads again, it gets well-formed frames
  int ok_frames = 0; for (int i = 0; i < 200 && ok_frames < 3; ++i) { if (!slow.read(op, pl)) break; if (op == ws::Binary && pl.size() > 8 && (pl.substr(4, 4) == "moof" || pl.substr(4, 4) == "ftyp")) ++ok_frames; }
  CHECK(ok_frames >= 3);

  auto st = json::parse(hreq(port, GET("/api/stats")).body);
  CHECK(st["live"]["viewers"].get<int>() >= 2);

  // --- stopping the channel closes every viewer with 1001
  CHECK_EQ(hreq(port, POST("/api/live/stop", "{\"id\":\"main\"}")).status, 200);
  int code = 0; for (int i = 0; i < 2000; ++i) { if (!v.read(op, pl)) break; if (op == ws::Close && pl.size() >= 2) { code = ((uint8_t)pl[0] << 8) | (uint8_t)pl[1]; break; } }
  CHECK_EQ(code, 1001);
  s.stop();
}

TEST(live_browser_ingest_pipeline) {
  if (!have_ffmpeg()) { std::cout << "  (ffmpeg missing: skipped)\n"; return; }
  // The "broadcaster": ffmpeg makes a live WebM like a browser's MediaRecorder would, and we send it over a WebSocket.
  (void)!std::system("mkdir -p /tmp/streamx_live_root/web /tmp/streamx_live_root/media");
  Server s(cfg("/tmp/streamx_live2.db"));
  std::string err; CHECK(s.start(err)); int port = s.port();
  CHECK_EQ(hreq(port, POST("/api/live/start", "{\"id\":\"cam\",\"title\":\"Cam\",\"source\":\"browser\"}")).status, 200);
  WsClient b; CHECK(b.open(port, "/ws/ingest/cam")); CHECK_EQ(b.status, 101);
  { WsClient second; CHECK(second.open(port, "/ws/ingest/cam") == true); CHECK_EQ(second.status, 409); }    // one broadcaster per channel
  FILE* p = popen("ffmpeg -hide_banner -loglevel error -re -f lavfi -i testsrc2=size=320x240:rate=25 -f lavfi -i sine=frequency=330 -t 12 "
                  "-c:v libvpx -deadline realtime -cpu-used 8 -g 25 -c:a libopus -f webm -live 1 pipe:1", "r");
  CHECK(p != nullptr); if (!p) return;
  std::atomic<bool> stop_feed{false};
  std::thread feeder([&] { char tmp[16384]; size_t n; while (!stop_feed && (n = fread(tmp, 1, sizeof tmp, p)) > 0) b.send_frame(ws::Binary, std::string(tmp, n)); });
  CHECK(wait_live(port, "cam", 25));
  WsClient v; CHECK(v.open(port, "/ws/live/cam")); CHECK_EQ(v.status, 101);
  int op; std::string pl; CHECK(v.read(op, pl)); CHECK_EQ(op, (int)ws::Text);
  CHECK(v.read(op, pl)); CHECK(pl.substr(4, 4) == "ftyp");
  int frags = 0; while (frags < 3 && v.read(op, pl)) if (op == ws::Binary && pl.substr(4, 4) == "moof") ++frags;
  CHECK_EQ(frags, 3);                                                              // WebM in, H.264/AAC fragmented MP4 out
  stop_feed = true; feeder.join(); pclose(p);
  b.send_frame(ws::Close, std::string("\x03\xe8", 2));                             // broadcaster leaves: the stream ends for everybody
  int code = 0; for (int i = 0; i < 2000; ++i) { if (!v.read(op, pl)) break; if (op == ws::Close && pl.size() >= 2) { code = ((uint8_t)pl[0] << 8) | (uint8_t)pl[1]; break; } }
  CHECK_EQ(code, 1001);
  s.stop();
}

// Wait until channel `id` is in `state`; returns its error text ("" if none) through `err`.
static bool wait_state(int port, const std::string& id, const std::string& state, int seconds, std::string* err = nullptr) {
  for (int i = 0; i < seconds * 10; ++i) {
    auto j = json::parse(hreq(port, GET("/api/live")).body, nullptr, false);
    if (j.is_object()) for (auto& ch : j["channels"]) if (ch["id"] == id && ch["state"] == state) { if (err) *err = ch["error"].get<std::string>(); return true; }
    std::this_thread::sleep_for(100ms);
  }
  return false;
}
static std::string start_body(const std::string& id, const std::string& url) { return json({{"id", id}, {"source", "url"}, {"url", url}}).dump(); }

TEST(live_link_bridge_hls_youtube_resolver_and_ssrf_guard) {
  if (!have_ffmpeg() || std::system("python3 --version >/dev/null 2>&1") != 0) { std::cout << "  (ffmpeg or python3 missing: skipped)\n"; return; }
  // a real HLS stream served over HTTP on loopback
  (void)!std::system("rm -rf /tmp/streamx_hls_src && mkdir -p /tmp/streamx_hls_src && cd /tmp/streamx_hls_src && "
                     "ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=426x240:rate=30 -f lavfi -i sine=frequency=500 -t 14 -c:v libx264 -preset ultrafast -g 30 -pix_fmt yuv420p -c:a aac "
                     "-f hls -hls_time 2 -hls_list_size 0 index.m3u8");
  (void)!std::system("cd /tmp/streamx_hls_src && (python3 -m http.server 18555 --bind 127.0.0.1 >/dev/null 2>&1 &)");
  std::this_thread::sleep_for(800ms);
  const std::string link = "http://127.0.0.1:18555/index.m3u8";
  // fake yt-dlp programs: one resolves a YouTube address to the local HLS stream, one fails like the real tool does
  (void)!std::system("printf '#!/bin/sh\\necho http://127.0.0.1:18555/index.m3u8\\n' > /tmp/fake_ytdlp_ok.sh && chmod +x /tmp/fake_ytdlp_ok.sh");
  (void)!std::system("printf '#!/bin/sh\\necho \"ERROR: Video unavailable\"\\nexit 1\\n' > /tmp/fake_ytdlp_bad.sh && chmod +x /tmp/fake_ytdlp_bad.sh");
  (void)!std::system("mkdir -p /tmp/streamx_live_root/web /tmp/streamx_live_root/media");
  std::string e;

  { // --- loopback allowed (test switch): a plain HLS link plays; a YouTube page address goes through yt-dlp
    Config c = cfg("/tmp/streamx_live5.db"); c.live_allow_private_urls = true; c.ytdlp = "/tmp/fake_ytdlp_ok.sh";
    Server s(c); std::string err; CHECK(s.start(err)); int port = s.port();
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("hls", link))).status, 200);
    CHECK(wait_state(port, "hls", "live", 30));
    WsClient v; CHECK(v.open(port, "/ws/live/hls")); CHECK_EQ(v.status, 101);
    int op; std::string pl; CHECK(v.read(op, pl)); CHECK_EQ(op, (int)ws::Text);
    CHECK(v.read(op, pl)); CHECK(pl.substr(4, 4) == "ftyp");
    int frags = 0; while (frags < 2 && v.read(op, pl)) if (op == ws::Binary && pl.substr(4, 4) == "moof") ++frags;
    CHECK_EQ(frags, 2);
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("yt", "https://www.youtube.com/watch?v=abc123"))).status, 200);
    CHECK(wait_state(port, "yt", "live", 30));                                   // yt-dlp's answer was used as the stream address
    CHECK_EQ(hreq(port, POST("/api/live/stop", "{\"id\":\"hls\"}")).status, 200);
    CHECK_EQ(hreq(port, POST("/api/live/stop", "{\"id\":\"yt\"}")).status, 200);
    CHECK(wait_state(port, "hls", "ended", 10));
    s.stop(); }

  { // --- a failing yt-dlp, a missing yt-dlp
    Config c = cfg("/tmp/streamx_live6.db"); c.live_allow_private_urls = true; c.ytdlp = "/tmp/fake_ytdlp_bad.sh";
    Server s(c); std::string err; CHECK(s.start(err)); int port = s.port();
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("yt", "https://youtu.be/abc"))).status, 200);
    CHECK(wait_state(port, "yt", "ended", 20, &e)); CHECK(e.find("Video unavailable") != std::string::npos);   // the tool's own message reaches the admin
    s.stop(); }
  { Config c = cfg("/tmp/streamx_live7.db"); c.live_allow_private_urls = true; c.ytdlp = "/nonexistent/yt-dlp";
    Server s(c); std::string err; CHECK(s.start(err)); int port = s.port();
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("yt", "https://www.youtube.com/watch?v=x"))).status, 200);
    CHECK(wait_state(port, "yt", "ended", 10, &e)); CHECK(e.find("yt-dlp is not installed") != std::string::npos);
    s.stop(); }

  { // --- default settings: nothing inside our own network, no other protocols, no credentials
    Server s(cfg("/tmp/streamx_live8.db")); std::string err; CHECK(s.start(err)); int port = s.port();
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("a", "file:///etc/passwd"))).status, 400);
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("a", "ftp://example.com/x"))).status, 400);
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("a", "concat:http://x|file:///etc/passwd"))).status, 400);
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("a", "http://127.0.0.1:18555/index.m3u8 -f x"))).status, 400);   // no spaces / option injection
    for (std::string u : {"http://127.0.0.1:18555/index.m3u8", "http://localhost/x.m3u8", "http://169.254.169.254/latest/meta-data/", "http://[::1]/x", "http://192.168.1.1/x", "http://10.0.0.5/x"}) {
      CHECK_EQ(hreq(port, POST("/api/live/start", start_body("p", u))).status, 200);
      CHECK(wait_state(port, "p", "ended", 10, &e)); CHECK(e.find("private or local") != std::string::npos || e.find("cannot resolve") != std::string::npos);
    }
    CHECK_EQ(hreq(port, POST("/api/live/start", start_body("c", "http://user:secret@example.com/x.m3u8"))).status, 200);
    CHECK(wait_state(port, "c", "ended", 10, &e)); CHECK(e.find("user name") != std::string::npos);
    s.stop(); }
  (void)!std::system("pkill -f 'http.server 18555' >/dev/null 2>&1");
}

TEST(live_viewer_abr_messages_level_ping_cap_and_flood_limit) {
  if (!have_ffmpeg()) { std::cout << "  (ffmpeg missing: skipped)\n"; return; }
  (void)!std::system("mkdir -p /tmp/streamx_live_root/web /tmp/streamx_live_root/media");
  Config c = cfg("/tmp/streamx_live9.db"); c.live_silver_max_level = 1;
  Server s(c); std::string err; CHECK(s.start(err)); int port = s.port();
  CHECK_EQ(hreq(port, POST("/api/live/start", "{\"id\":\"abr\",\"source\":\"test\"}")).status, 200);
  CHECK(wait_live(port, "abr", 40));
  auto api = json::parse(hreq(port, GET("/api/live")).body);
  CHECK_EQ(api["ladder"].size(), (size_t)3); CHECK_EQ(api["ladder"][0]["height"].get<int>(), 240); CHECK_EQ(api["ladder"][2]["height"].get<int>(), 720);

  WsClient v; CHECK(v.open(port, "/ws/live/abr"));
  int op; std::string pl;
  CHECK(v.read(op, pl)); auto hello = json::parse(pl);
  CHECK_EQ(hello["level"].get<int>(), 0);                                          // everybody starts on the lowest rung
  CHECK_EQ(hello["ladder"].size(), (size_t)3); CHECK_EQ(hello["seg_s"].get<double>(), 1.0);
  const int cap = hello["max_level"].get<int>(); CHECK(cap >= 1 && cap <= 2);      // Silver 480p, Gold 720p (depends on the plan cookie)
  // every fragment is announced by a text frame right before it: {"t":"frag","n":bytes,"l":rung,"k":key}
  bool announced = false; int announce_n = 0;
  for (int i = 0; i < 40 && !announced; ++i) {
    CHECK(v.read(op, pl));
    if (op == ws::Text) { auto a = json::parse(pl); if (a["t"] == "frag") { announce_n = a["n"].get<int>(); int op2; std::string p2; CHECK(v.read(op2, p2)); CHECK_EQ(op2, (int)ws::Binary); CHECK_EQ((int)p2.size(), announce_n); announced = true; } }
  }
  CHECK(announced);

  v.send_frame(ws::Text, "{\"type\":\"ping\",\"t\":123456}");
  bool pong = false; for (int i = 0; i < 400 && !pong; ++i) { if (!v.read(op, pl)) break; if (op == ws::Text && pl.find("\"pong\"") != std::string::npos) { CHECK_EQ(json::parse(pl)["t"].get<int>(), 123456); pong = true; } }
  CHECK(pong);

  v.send_frame(ws::Text, "{\"type\":\"level\",\"level\":99}");                       // asks for far too much: clamped to the plan's cap
  int got_level = -1; for (int i = 0; i < 800 && got_level < 0; ++i) { if (!v.read(op, pl)) break; if (op == ws::Text && pl.find("\"type\":\"level\"") != std::string::npos) got_level = json::parse(pl)["level"].get<int>(); }
  CHECK_EQ(got_level, cap);
  CHECK(v.read(op, pl) && op == ws::Binary && pl.substr(4, 4) == "ftyp");             // the new rung's init segment follows the notice

  v.send_frame(ws::Text, "not json"); v.send_frame(ws::Text, "{\"type\":\"level\",\"level\":\"x\"}"); v.send_frame(ws::Binary, "junk");   // garbage is ignored, not fatal
  v.send_frame(ws::Ping, "alive");
  bool alive = false; for (int i = 0; i < 400 && !alive; ++i) { if (!v.read(op, pl)) break; if (op == ws::Pong) alive = true; }
  CHECK(alive);

  WsClient f; CHECK(f.open(port, "/ws/live/abr"));                                 // a client that floods control messages is cut off
  for (int i = 0; i < 160; ++i) f.send_frame(ws::Text, "{\"type\":\"level\",\"level\":0}");
  int code = 0; for (int i = 0; i < 2000; ++i) { if (!f.read(op, pl)) break; if (op == ws::Close && pl.size() >= 2) { code = ((uint8_t)pl[0] << 8) | (uint8_t)pl[1]; break; } }
  CHECK_EQ(code, 1008);
  auto st = json::parse(hreq(port, GET("/api/live")).body);
  CHECK_EQ(st["channels"][0]["viewers_by_level"].size(), (size_t)3);
  s.stop();
}

TEST(live_needs_login_when_auth_is_on_and_off_switch_works) {
  (void)!std::system("mkdir -p /tmp/streamx_live_root/web /tmp/streamx_live_root/media");
  { Config c = cfg("/tmp/streamx_live3.db"); c.auth = true; c.admin_password = "adminpass1"; c.pbkdf2_iters = 1000;
    Server s(c); std::string err; CHECK(s.start(err)); int port = s.port();
    CHECK_EQ(hreq(port, upgrade_req("/ws/live/main")).status, 401);                // not signed in
    CHECK_EQ(hreq(port, GET("/api/live")).status, 401);
    CHECK_EQ(hreq(port, POST("/api/live/start", "{\"id\":\"main\",\"source\":\"test\"}")).status, 401);
    auto lg = hreq(port, POST("/api/login", "{\"username\":\"admin\",\"password\":\"adminpass1\"}")); CHECK_EQ(lg.status, 200);
    size_t p = lg.head.find("token="); CHECK(p != std::string::npos);
    std::string ck = "Cookie: " + lg.head.substr(p, lg.head.find(';', p) - p) + "\r\n";
    CHECK_EQ(hreq(port, GET("/api/live", ck)).status, 200);
    CHECK_EQ(hreq(port, upgrade_req("/ws/ingest/zz", ck)).status, 409);            // admin passes auth; the channel just does not exist
    s.stop(); }
  { Config c = cfg("/tmp/streamx_live4.db"); c.live = false;
    Server s(c); std::string err; CHECK(s.start(err)); int port = s.port();
    CHECK_EQ(hreq(port, upgrade_req("/ws/live/main")).status, 404);
    auto j = json::parse(hreq(port, GET("/api/live")).body); CHECK(!j["enabled"].get<bool>());
    s.stop(); }
}

// Live goes through the same scheduler + token bucket as VOD chunks: on a shared 2 Mbps link a Gold viewer (720p wanted) must get clearly
// more than a Silver viewer (capped at 480p), and the stats must show send slices for both tiers.
TEST(live_gold_beats_silver_on_a_shared_link_and_obeys_the_trace) {
  if (!have_ffmpeg()) { std::cout << "  (ffmpeg missing: skipped)\n"; return; }
  (void)!std::system("mkdir -p /tmp/streamx_live_root/web /tmp/streamx_live_root/media");
  Config c = cfg("/tmp/streamx_live10.db"); c.live_silver_max_level = 1; c.live_queue_silver_kb = 256; c.live_queue_gold_kb = 256; c.workers = 2;
  Server s(c); std::string err; CHECK(s.start(err)); int port = s.port();
  CHECK_EQ(hreq(port, POST("/api/live/start", "{\"id\":\"sh\",\"source\":\"test\"}")).status, 200);
  CHECK(wait_live(port, "sh", 40));
  CHECK_EQ(hreq(port, POST("/api/network", "{\"profile\":\"3g\"}")).status, 200);       // 2000 kbps for everybody
  std::atomic<long long> bytes[2] = {0, 0};
  std::atomic<bool> stop{false};
  auto viewer = [&](int idx, const char* plan, int level) {
    WsClient v; if (!v.open(port, "/ws/live/sh", std::string("Cookie: plan=") + plan + "; cid=" + std::to_string(idx + 1) + "\r\n")) return;
    v.send_frame(ws::Text, json({{"type", "level"}, {"level", level}}).dump());
    timeval tv{1, 0}; setsockopt(v.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char tmp[65536];
    while (!stop) { ssize_t n = recv(v.fd, tmp, sizeof tmp, 0); if (n > 0) bytes[idx] += n; else if (n == 0) break; }
  };
  std::thread g(viewer, 0, "gold", 2), sv(viewer, 1, "silver", 2);
  std::this_thread::sleep_for(std::chrono::seconds(14));
  stop = true; g.join(); sv.join();
  std::cout << "  gold " << bytes[0] / 1024 << " KB, silver " << bytes[1] / 1024 << " KB in 14 s on a 2 Mbps link\n";
  CHECK(bytes[0] > 0 && bytes[1] > 0);
  CHECK(bytes[0] > bytes[1] * 3 / 2);                                                // Gold: clearly the bigger share
  CHECK(bytes[0] + bytes[1] < (long long)(2000.0 / 8 * 1000 * 14 * 1.25));         // the trace limits live too (+ burst/handshake slack)
  auto st = json::parse(hreq(port, GET("/api/stats")).body);
  CHECK(st["live"]["slices"]["gold"].get<long long>() > 0); CHECK(st["live"]["slices"]["silver"].get<long long>() > 0);
  s.stop();
}

MINITEST_MAIN
