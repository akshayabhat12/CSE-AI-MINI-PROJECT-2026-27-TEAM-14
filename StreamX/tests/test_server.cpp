// End-to-end tests: start a real Server on a free port and talk to it with raw sockets.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <filesystem>
#include <iostream>
#include <fstream>
#include <future>
#include <thread>

#include "minitest.hpp"
#include "server.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

struct Resp { int status = 0; std::map<std::string, std::string> h; std::string body; };

static Resp http_req(int port, const std::string& raw, bool read_all = true) {
  Resp r;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(fd, (sockaddr*)&a, sizeof a) < 0) { close(fd); return r; }
  timeval tv{20, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  send(fd, raw.data(), raw.size(), MSG_NOSIGNAL);
  std::string buf; char tmp[65536];
  size_t he;
  while ((he = buf.find("\r\n\r\n")) == std::string::npos) { ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) { close(fd); return r; } buf.append(tmp, n); }
  std::string head = buf.substr(0, he);
  r.status = std::atoi(head.substr(9, 3).c_str());
  for (auto& line : split(head, '\n')) { size_t c = line.find(':'); if (c != std::string::npos) r.h[lower(trim(line.substr(0, c)))] = trim(line.substr(c + 1)); }
  size_t len = r.h.count("content-length") ? std::stoul(r.h["content-length"]) : 0;
  buf.erase(0, he + 4);
  while (read_all && buf.size() < len) { ssize_t n = recv(fd, tmp, sizeof tmp, 0); if (n <= 0) break; buf.append(tmp, n); }
  r.body = buf;
  close(fd);
  return r;
}
static std::string GET(const std::string& path, const std::string& extra = "") {
  return "GET " + path + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n" + extra + "\r\n";
}
static std::string POST(const std::string& path, const std::string& body, const std::string& extra = "") {
  return "POST " + path + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extra + "\r\n" + body;
}

static std::string make_root() {
  std::string root = "/tmp/streamx_test_root";
  fs::remove_all(root);
  fs::create_directories(root + "/web/css"); fs::create_directories(root + "/media/hls/t1/240p"); fs::create_directories(root + "/media/posters");
  std::ofstream(root + "/web/index.html") << "<html>home</html>";
  std::ofstream(root + "/web/css/a.css") << "body{}";
  std::ofstream(root + "/media/titles.json") << "[{\"id\":\"t1\"}]";
  std::ofstream(root + "/media/hls/t1/master.m3u8") << "#EXTM3U\n";
  std::ofstream f(root + "/media/hls/t1/240p/seg_000.ts", std::ios::binary);
  std::string blob(200000, 'v'); f.write(blob.data(), blob.size());
  return root;
}

static Config cfg_for(const std::string& root, const std::string& db) {
  Config c; c.port = 0; c.root = root; c.db = db; c.workers = 4; c.cache_mb = 8;
  std::remove(db.c_str());
  return c;
}

TEST(basic_routes_and_errors) {
  std::string root = make_root();
  Server s(cfg_for(root, "/tmp/streamx_e2e1.db"));
  std::string err; CHECK(s.start(err));
  int p = s.port();
  CHECK_EQ(http_req(p, GET("/")).status, 200);                                  // index.html
  CHECK_EQ(http_req(p, GET("/")).body, std::string("<html>home</html>"));
  CHECK_EQ(http_req(p, GET("/css/a.css")).h["content-type"], std::string("text/css; charset=utf-8"));
  CHECK_EQ(http_req(p, GET("/api/health")).status, 200);
  CHECK_EQ(http_req(p, GET("/api/titles")).body, std::string("[{\"id\":\"t1\"}]"));
  CHECK_EQ(http_req(p, GET("/nope.html")).status, 404);
  CHECK_EQ(http_req(p, GET("/hls/t1/master.m3u8")).status, 200);
  CHECK_EQ(http_req(p, GET("/hls/../../etc/passwd")).status, 400);              // traversal blocked
  CHECK_EQ(http_req(p, GET("/..%2f..%2fetc/passwd")).status, 400);
  CHECK_EQ(http_req(p, "DELETE / HTTP/1.1\r\n\r\n").status, 405);
  CHECK_EQ(http_req(p, "GARBAGE\r\n\r\n").status, 400);
  CHECK_EQ(http_req(p, GET("/hls/t1/240p/seg_009.ts")).status, 404);            // missing chunk
  CHECK_EQ(http_req(p, POST("/api/stats", "{}")).status, 405);
  s.stop();
}
TEST(login_sets_cookies_and_validates) {
  Server s(cfg_for(make_root(), "/tmp/streamx_e2e2.db"));
  std::string err; CHECK(s.start(err));
  int p = s.port();
  auto r = http_req(p, POST("/api/login", "{\"name\":\"Ann\",\"plan\":\"gold\"}"));
  CHECK_EQ(r.status, 200);
  CHECK(json::parse(r.body)["cid"].get<int>() > 0);
  CHECK_EQ(http_req(p, POST("/api/login", "{\"name\":\"Ann\",\"plan\":\"platinum\"}")).status, 400);
  CHECK_EQ(http_req(p, POST("/api/login", "not json")).status, 400);
  auto me = http_req(p, GET("/api/me", "Cookie: cid=5; plan=gold\r\n"));
  CHECK(json::parse(me.body)["logged_in"].get<bool>());
  CHECK_EQ(json::parse(me.body)["plan"].get<std::string>(), std::string("gold"));
  CHECK(!json::parse(http_req(p, GET("/api/me")).body)["logged_in"].get<bool>());
  s.stop();
}
TEST(chunk_is_cached_after_first_request) {
  Server s(cfg_for(make_root(), "/tmp/streamx_e2e3.db"));
  std::string err; CHECK(s.start(err));
  int p = s.port();
  auto a = http_req(p, GET("/hls/t1/240p/seg_000.ts", "X-Plan: gold\r\nX-Client-Id: 1\r\n"));
  auto b = http_req(p, GET("/hls/t1/240p/seg_000.ts", "X-Plan: silver\r\nX-Client-Id: 2\r\n"));
  CHECK_EQ(a.status, 200); CHECK_EQ(a.body.size(), (size_t)200000);
  CHECK_EQ(a.h["x-cache"], std::string("MISS"));
  CHECK_EQ(b.h["x-cache"], std::string("HIT"));
  CHECK_EQ(b.h["content-type"], std::string("video/mp2t"));
  auto st = json::parse(http_req(p, GET("/api/stats")).body);
  CHECK_EQ(st["cache"]["hits"].get<int>(), 1);
  CHECK_EQ(st["served"]["gold"].get<int>(), 1);
  CHECK_EQ(st["served"]["silver"].get<int>(), 1);
  s.stop();
}
TEST(overload_returns_503_and_server_survives) {
  Config c = cfg_for(make_root(), "/tmp/streamx_e2e4.db");
  c.workers = 1; c.max_pending = 1; c.cache_mb = 0;
  std::string tr = "/tmp/streamx_e2e4_trace.csv"; { std::ofstream f(tr); f << "0,2000\n"; }   // 2 Mbit/s: 200 KB takes ~0.7 s
  c.trace = tr;
  Server s(c);
  std::string err; CHECK(s.start(err));
  int p = s.port();
  std::vector<std::future<int>> fs_;
  for (int i = 0; i < 6; ++i) fs_.push_back(std::async(std::launch::async, [p] { return http_req(p, GET("/hls/t1/240p/seg_000.ts", "X-Plan: silver\r\n")).status; }));
  int ok = 0, busy = 0;
  for (auto& f : fs_) { int st = f.get(); ok += st == 200; busy += st == 503; }
  CHECK(ok >= 1); CHECK(busy >= 1); CHECK_EQ(ok + busy, 6);
  CHECK_EQ(http_req(p, GET("/api/health")).status, 200);       // still alive
  s.stop();
}
TEST(trace_limits_download_speed) {
  Config c = cfg_for(make_root(), "/tmp/streamx_e2e5.db");
  std::string tr = "/tmp/streamx_e2e5_trace.csv"; { std::ofstream f(tr); f << "0,1600\n"; }   // 200 KB/s
  c.trace = tr;
  Server s(c);
  std::string err; CHECK(s.start(err));
  auto t0 = Clock::now();
  auto r = http_req(s.port(), GET("/hls/t1/240p/seg_000.ts"));
  double sec = secs(Clock::now() - t0);
  CHECK_EQ(r.status, 200);
  CHECK(sec > 0.6 && sec < 1.6);      // 200 KB at 200 KB/s with a 32 KB burst: about 0.84 s
  s.stop();
}
TEST(metrics_and_experiments_end_to_end) {
  Server s(cfg_for(make_root(), "/tmp/streamx_e2e6.db"));
  std::string err; CHECK(s.start(err));
  int p = s.port();
  auto e = http_req(p, POST("/api/experiments", "{\"abr\":\"buffer\",\"n_clients\":2,\"trace\":\"t\",\"seed\":3}"));
  CHECK_EQ(e.status, 200);
  int id = json::parse(e.body)["id"].get<int>();
  json m = {{"client_id", 7}, {"session_id", "s-7"}, {"video", "t1"}, {"plan", "gold"}, {"experiment_id", id},
            {"events", {{{"t", 1.0}, {"type", "seg"}, {"level", 2}, {"kbps", 1500}, {"dl_ms", 80}, {"buffer_s", 8}},
                        {{"t", 2.0}, {"type", "stall"}, {"dur_ms", 300}}}},
            {"summary", {{"qoe", 4.5}, {"avg_kbps", 1200}, {"rebuf_s", 0.3}, {"rebuf_ratio", 0.01}, {"switches", 1}, {"segments", 5}}}};
  auto ok = http_req(p, POST("/api/metrics", m.dump()));
  CHECK_EQ(ok.status, 200);
  CHECK_EQ(json::parse(ok.body)["rows"].get<int>(), 3);
  // bad payloads are rejected
  CHECK_EQ(http_req(p, POST("/api/metrics", "not json")).status, 400);
  CHECK_EQ(http_req(p, POST("/api/metrics", "{\"session_id\":\"bad id!\"}")).status, 400);
  json bad = {{"session_id", "s1"}, {"events", {{{"type", "hack"}}}}};
  CHECK_EQ(http_req(p, POST("/api/metrics", bad.dump())).status, 400);
  json range = {{"session_id", "s1"}, {"events", {{{"type", "seg"}, {"level", 99}}}}};
  CHECK_EQ(http_req(p, POST("/api/metrics", range.dump())).status, 400);
  http_req(p, POST("/api/experiments/end", "{}"));
  auto list = json::parse(http_req(p, GET("/api/experiments")).body);
  CHECK_EQ(list.size(), (size_t)1);
  CHECK_EQ(list[0]["sessions"].get<int>(), 1);
  CHECK_EQ(list[0]["avg_qoe"].get<double>(), 4.5);
  s.stop();
}
TEST(client_dashboard_api) {
  Server s(cfg_for(make_root(), "/tmp/streamx_e2e8.db"));
  std::string err; CHECK(s.start(err));
  int p = s.port();
  json m = {{"client_id", 7}, {"session_id", "s-7"}, {"video", "t1"}, {"plan", "gold"},
            {"events", {{{"t", 2.0}, {"type", "stall"}, {"dur_ms", 300}},
                        {{"t", 1.0}, {"type", "seg"}, {"level", 2}, {"kbps", 1500}, {"dl_ms", 80}, {"buffer_s", 8}},
                        {{"t", 3.0}, {"type", "seg"}, {"level", 1}, {"kbps", 900}, {"dl_ms", 90}, {"buffer_s", 6}}}},
            {"summary", {{"qoe", 4.5}, {"avg_kbps", 1200}, {"rebuf_s", 0.3}, {"rebuf_ratio", 0.01}, {"switches", 1}, {"segments", 2}}}};
  CHECK_EQ(http_req(p, POST("/api/metrics", m.dump())).status, 200);
  auto list = json::parse(http_req(p, GET("/api/sessions?client_id=7")).body);
  CHECK_EQ(list["client_id"].get<int>(), 7);
  CHECK_EQ(list["sessions"].size(), (size_t)1);
  CHECK_EQ(list["sessions"][0]["session_id"].get<std::string>(), std::string("s-7"));
  CHECK_EQ(list["sessions"][0]["qoe"].get<double>(), 4.5);
  auto one = json::parse(http_req(p, GET("/api/session?id=s-7")).body);
  CHECK_EQ(one["events"].size(), (size_t)3);
  CHECK_EQ(one["events"][0]["type"].get<std::string>(), std::string("seg"));    // sorted by time, not by arrival
  CHECK_EQ(one["events"][1]["type"].get<std::string>(), std::string("stall"));
  CHECK_EQ(one["session"]["tier"].get<std::string>(), std::string("gold"));
  auto me = json::parse(http_req(p, GET("/api/sessions", "Cookie: cid=7; plan=gold\r\n")).body);   // defaults to the cookie's client id
  CHECK_EQ(me["sessions"].size(), (size_t)1);
  CHECK_EQ(json::parse(http_req(p, GET("/api/sessions?client_id=99")).body)["sessions"].size(), (size_t)0);
  CHECK(json::parse(http_req(p, GET("/api/session?id=nothing-here")).body)["session"].is_null());
  CHECK_EQ(http_req(p, GET("/api/session?id=bad%20id!")).status, 400);
  CHECK_EQ(http_req(p, GET("/api/session")).status, 400);
  CHECK_EQ(http_req(p, GET("/api/sessions?client_id=abc")).status, 400);
  CHECK_EQ(http_req(p, POST("/api/sessions", "{}")).status, 405);
  s.stop();
}
TEST(keep_alive_serves_many_requests_on_one_connection) {
  Server s(cfg_for(make_root(), "/tmp/streamx_e2e7.db"));
  std::string err; CHECK(s.start(err));
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(s.port()); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  CHECK(connect(fd, (sockaddr*)&a, sizeof a) == 0);
  timeval tv{5, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  int got = 0;
  for (int i = 0; i < 5; ++i) {
    std::string req = "GET /api/health HTTP/1.1\r\nHost: x\r\n\r\n";
    send(fd, req.data(), req.size(), 0);
    char buf[1024]; ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n > 0 && std::string(buf, n).find("200 OK") != std::string::npos) ++got;
  }
  close(fd);
  CHECK_EQ(got, 5);
  s.stop();
}
TEST(head_requests_return_headers_only) {
  std::string root = make_root();
  Server s(cfg_for(root, "/tmp/streamx_e2e_head.db"));
  std::string err; CHECK(s.start(err));
  int p = s.port();
  auto HEAD = [](const std::string& path) { return "HEAD " + path + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"; };
  Resp page = http_req(p, HEAD("/"), false);
  CHECK_EQ(page.status, 200);
  CHECK_EQ(page.h["content-length"], std::string("17"));          // "<html>home</html>"
  CHECK(page.body.empty());
  Resp chunk = http_req(p, HEAD("/hls/t1/240p/seg_000.ts"), false);
  CHECK_EQ(chunk.status, 200);
  CHECK_EQ(chunk.h["content-length"], std::string("200000"));
  CHECK(chunk.body.empty());
  CHECK_EQ(s.cache().hits() + s.cache().misses(), (uint64_t)0);    // HEAD never touches the cache
  CHECK_EQ(http_req(p, HEAD("/nope.html"), false).status, 404);
  CHECK_EQ(http_req(p, HEAD("/api/stats"), false).status, 405);
  s.stop();
}
TEST(lfu_policy_is_reported_in_stats) {
  std::string root = make_root();
  Config c = cfg_for(root, "/tmp/streamx_e2e_lfu.db"); c.cache_policy = "lfu";
  Server s(c);
  std::string err; CHECK(s.start(err));
  json st = json::parse(http_req(s.port(), GET("/api/stats")).body);
  CHECK_EQ(st["cache"]["policy"].get<std::string>(), std::string("lfu"));
  s.stop();
}
TEST(network_simulator_sets_link_speed) {
  std::string root = make_root();
  Server s(cfg_for(root, "/tmp/streamx_e2e_net.db"));
  std::string err; CHECK(s.start(err));
  int p = s.port();
  CHECK_EQ(http_req(p, POST("/api/network", "{\"profile\":\"poor3g\"}")).status, 200);
  CHECK_EQ(json::parse(http_req(p, GET("/api/stats")).body)["trace_kbps"].get<double>(), 700.0);
  CHECK_EQ(http_req(p, POST("/api/network", "{\"profile\":\"unlimited\"}")).status, 200);
  CHECK_EQ(json::parse(http_req(p, GET("/api/stats")).body)["trace_kbps"].get<double>(), 0.0);
  CHECK_EQ(http_req(p, POST("/api/network", "{\"profile\":\"warp\"}")).status, 400);
  CHECK_EQ(http_req(p, POST("/api/network", "nope")).status, 400);
  CHECK_EQ(http_req(p, GET("/api/network")).status, 405);
  s.stop();
}
// ---- video library ------------------------------------------------------------------------------------------
static std::string encode_script_path() {              // <project>/tools/encode.sh, found from this source file
  std::string f = __FILE__;
  return f.substr(0, f.find_last_of('/')) + "/../tools/encode.sh";
}
static bool have_ffmpeg() { return std::system("ffmpeg -version >/dev/null 2>&1 && ffprobe -version >/dev/null 2>&1") == 0; }
static std::string UPLOAD(const std::string& body, const std::string& headers) {
  return "POST /api/videos/upload HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + headers + "\r\n" + body;
}

TEST(upload_is_validated) {
  std::string root = make_root();
  Config c = cfg_for(root, "/tmp/streamx_e2e_up1.db"); c.admin_token = "abc";
  Server s(c);
  std::string err; CHECK(s.start(err));
  int p = s.port();
  std::string tok = "X-Admin-Token: abc\r\n";
  CHECK_EQ(http_req(p, UPLOAD("data", "X-Filename: a.mp4\r\n")).status, 403);                  // no token
  CHECK_EQ(http_req(p, UPLOAD("data", "X-Filename: a.mp4\r\nX-Admin-Token: bad\r\n")).status, 403);
  CHECK_EQ(http_req(p, POST("/api/videos/delete", "{\"id\":\"t1\"}")).status, 403);
  if (!have_ffmpeg()) { CHECK_EQ(http_req(p, UPLOAD("data", tok + "X-Filename: a.mp4\r\n")).status, 503); s.stop(); return; }
  CHECK_EQ(http_req(p, UPLOAD("data", tok + "X-Filename: notes.txt\r\n")).status, 415);          // not a video type
  CHECK_EQ(http_req(p, UPLOAD("", tok + "X-Filename: a.mp4\r\n")).status, 400);                  // empty file
  CHECK_EQ(http_req(p, POST("/api/videos/delete", "{\"id\":\"../etc\"}", tok)).status, 400);     // bad id
  json v = json::parse(http_req(p, GET("/api/videos")).body);
  CHECK(v["needs_token"].get<bool>()); CHECK(!v["can_manage"].get<bool>());
  CHECK_EQ(v["videos"].size(), (size_t)1);
  s.stop();
}

TEST(upload_converts_publishes_and_deletes) {
  if (!have_ffmpeg()) { std::cout << "[skip] ffmpeg is not installed\n"; return; }
  std::string root = make_root();
  setenv("FFMPEG_LOGLEVEL", "error", 1);                // keep the test output short
  CHECK_EQ(std::system("ffmpeg -nostdin -loglevel error -y -f lavfi -i testsrc=size=320x180:rate=25 -f lavfi -i sine=frequency=400 "
                       "-t 6 -c:v libx264 -pix_fmt yuv420p -c:a aac /tmp/streamx_test_clip.mp4"), 0);
  std::ifstream in("/tmp/streamx_test_clip.mp4", std::ios::binary);
  std::string clip((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(clip.size() > 1000);

  Config c = cfg_for(root, "/tmp/streamx_e2e_up2.db"); c.encode_script = encode_script_path();
  Server s(c);
  std::string err; CHECK(s.start(err));
  int p = s.port();
  std::string meta = "X-Filename: My%20Clip.mp4\r\nX-Title: Test%20Clip\r\nX-Genre: Testing\r\nX-Description: Made%20by%20a%20test\r\n";
  Resp up = http_req(p, UPLOAD(clip, meta));
  CHECK_EQ(up.status, 202);
  json r = json::parse(up.body);
  CHECK_EQ(r["id"].get<std::string>(), std::string("test-clip"));
  Resp up2 = http_req(p, UPLOAD(clip, meta));            // same title again must not overwrite: gets a new id
  CHECK_EQ(json::parse(up2.body)["id"].get<std::string>(), std::string("test-clip-2"));

  std::string state;                                    // wait until both conversions are finished
  for (int i = 0; i < 300; ++i) {
    json v = json::parse(http_req(p, GET("/api/videos")).body);
    int fin = 0; for (auto& j : v["jobs"]) if (j["state"] == "done" || j["state"] == "failed") ++fin;
    if (fin == 2) { state = v["jobs"][0]["state"].get<std::string>() + "/" + v["jobs"][1]["state"].get<std::string>(); break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  CHECK_EQ(state, std::string("done/done"));
  json v = json::parse(http_req(p, GET("/api/videos")).body);
  CHECK_EQ(v["videos"].size(), (size_t)3);              // t1 + the two uploads
  CHECK_EQ(v["videos"][1]["name"].get<std::string>(), std::string("Test Clip"));
  CHECK_EQ(v["videos"][1]["genre"].get<std::string>(), std::string("Testing"));
  CHECK_EQ(v["videos"][1]["duration"].get<std::string>(), std::string("0:06"));
  CHECK_EQ(http_req(p, GET("/hls/test-clip/master.m3u8")).status, 200);
  CHECK_EQ(http_req(p, GET("/hls/test-clip/720p/seg_000.ts"), false).status, 200);
  CHECK_EQ(http_req(p, GET("/posters/test-clip.jpg"), false).status, 200);
  CHECK(!fs::exists(root + "/source_videos/test-clip.mp4"));      // the original is removed after conversion
  CHECK_EQ(json::parse(http_req(p, GET("/api/titles")).body).size(), (size_t)3);   // the Overview page list is updated

  CHECK_EQ(http_req(p, POST("/api/videos/delete", "{\"id\":\"test-clip\"}")).status, 200);
  CHECK_EQ(http_req(p, GET("/hls/test-clip/master.m3u8")).status, 404);
  CHECK(!fs::exists(root + "/media/hls/test-clip"));
  CHECK_EQ(json::parse(http_req(p, GET("/api/videos")).body)["videos"].size(), (size_t)2);
  s.stop();
}

TEST(bad_video_file_fails_and_leaves_nothing_behind) {
  if (!have_ffmpeg()) { std::cout << "[skip] ffmpeg is not installed\n"; return; }
  std::string root = make_root();
  setenv("FFMPEG_LOGLEVEL", "error", 1);
  Config c = cfg_for(root, "/tmp/streamx_e2e_up3.db"); c.encode_script = encode_script_path();
  Server s(c);
  std::string err; CHECK(s.start(err));
  int p = s.port();
  CHECK_EQ(http_req(p, UPLOAD("this is not a video", "X-Filename: fake.mp4\r\nX-Title: Fake\r\n")).status, 202);
  std::string state;
  for (int i = 0; i < 100 && state != "failed"; ++i) {
    state = json::parse(http_req(p, GET("/api/videos")).body)["jobs"][0]["state"].get<std::string>();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  CHECK_EQ(state, std::string("failed"));
  CHECK(!fs::exists(root + "/media/hls/fake"));
  CHECK(!fs::exists(root + "/source_videos/fake.mp4"));
  CHECK_EQ(json::parse(http_req(p, GET("/api/titles")).body).size(), (size_t)1);   // library unchanged
  s.stop();
}


// ---------------------------------------------------------------- login and access control
#include "auth.hpp"
TEST(crypto_matches_standard_test_vectors) {
  auto h = auth::sha256("abc");
  CHECK_EQ(auth::to_hex(h.data(), 32), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  CHECK_EQ(auth::pbkdf2_hex("password", "salt", 1), std::string("120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"));
  CHECK_EQ(auth::pbkdf2_hex("password", "salt", 4096), std::string("c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a"));
  CHECK(auth::random_hex(16) != auth::random_hex(16));
  CHECK(auth::ct_equal("abc", "abc")); CHECK(!auth::ct_equal("abc", "abd")); CHECK(!auth::ct_equal("abc", "ab"));
}
static std::string token_of(const Resp& r) {
  auto it = r.h.find("set-cookie");
  if (it == r.h.end()) return "";
  size_t a = it->second.find("token="); if (a == std::string::npos) return "";
  return it->second.substr(a + 6, it->second.find(';', a) - a - 6);
}
TEST(login_protects_dashboards_and_data) {
  Config c = cfg_for(make_root(), "/tmp/streamx_e2e_auth.db");
  c.auth = true; c.admin_password = "adminpass1"; c.load_key = "k3y"; c.pbkdf2_iters = 1000;
  Server s(c);
  std::string err; CHECK(s.start(err));
  int p = s.port();
  auto wait_served = [&](uint64_t g, uint64_t sv) { for (int i = 0; i < 100 && !(s.stats().served_gold >= g && s.stats().served_silver >= sv); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20)); };
  // nothing is reachable without signing in (except health and the login endpoints)
  CHECK_EQ(http_req(p, GET("/api/health")).status, 200);
  CHECK_EQ(http_req(p, GET("/api/titles")).status, 401);
  CHECK_EQ(http_req(p, GET("/api/stats")).status, 401);
  CHECK_EQ(http_req(p, GET("/hls/t1/240p/seg_000.ts", "X-Plan: gold\r\n")).status, 401);   // claiming Gold in a header is worthless
  CHECK_EQ(http_req(p, GET("/hls/t1/240p/seg_000.ts", "Cookie: plan=gold; cid=1\r\n")).status, 401);
  auto r302 = http_req(p, GET("/admin.html"));
  CHECK_EQ(r302.status, 302); CHECK(r302.h["location"].find("/?next=/admin.html") == 0);
  CHECK_EQ(http_req(p, GET("/")).status, 200);                                               // the sign-in page itself is public
  // wrong and right passwords
  CHECK_EQ(http_req(p, POST("/api/login", "{\"username\":\"admin\",\"password\":\"nope\"}")).status, 401);
  CHECK_EQ(http_req(p, POST("/api/login", "{\"username\":\"ghost\",\"password\":\"whatever1\"}")).status, 401);
  auto la = http_req(p, POST("/api/login", "{\"username\":\"admin\",\"password\":\"adminpass1\"}"));
  CHECK_EQ(la.status, 200);
  CHECK(la.h["set-cookie"].find("HttpOnly") != std::string::npos);
  std::string admin = "Cookie: token=" + token_of(la) + "\r\n";
  CHECK_EQ(http_req(p, GET("/api/stats", admin)).status, 200);
  CHECK_EQ(http_req(p, GET("/api/users", admin)).status, 200);
  CHECK_EQ(http_req(p, GET("/admin.html", admin)).status, 404);                              // allowed (the file is not in the test root)
  // register: weak password, duplicate, then a normal viewer
  CHECK_EQ(http_req(p, POST("/api/register", "{\"username\":\"alice\",\"password\":\"short\"}")).status, 400);
  auto ra = http_req(p, POST("/api/register", "{\"username\":\"alice\",\"password\":\"alicepass1\"}"));
  CHECK_EQ(ra.status, 200);
  CHECK_EQ(json::parse(ra.body)["plan"].get<std::string>(), std::string("silver"));
  CHECK_EQ(http_req(p, POST("/api/register", "{\"username\":\"alice\",\"password\":\"alicepass1\"}")).status, 409);
  std::string alice = "Cookie: token=" + token_of(ra) + "\r\n";
  int alice_id = json::parse(ra.body)["cid"].get<int>();
  CHECK_EQ(http_req(p, GET("/api/titles", alice)).status, 200);
  CHECK_EQ(http_req(p, GET("/api/stats", alice)).status, 403);                               // a viewer is not an operator
  CHECK_EQ(http_req(p, GET("/api/users", alice)).status, 403);
  CHECK_EQ(http_req(p, POST("/api/network", "{\"profile\":\"edge\"}", alice)).status, 403);
  CHECK_EQ(http_req(p, GET("/admin.html", alice)).status, 302);
  CHECK_EQ(http_req(p, GET("/api/sessions?client_id=999", alice)).status, 403);              // cannot read other viewers' data
  CHECK_EQ(http_req(p, GET("/api/sessions?client_id=" + std::to_string(alice_id), alice)).status, 200);
  // the plan comes from the account, not from what the client says
  CHECK_EQ(http_req(p, GET("/hls/t1/240p/seg_000.ts", alice + "X-Plan: gold\r\n")).status, 200);
  wait_served(0, 1); CHECK_EQ(s.stats().served_gold.load(), (uint64_t)0); CHECK_EQ(s.stats().served_silver.load(), (uint64_t)1);
  CHECK_EQ(http_req(p, POST("/api/users/plan", "{\"username\":\"alice\",\"plan\":\"gold\"}", admin)).status, 200);
  CHECK_EQ(http_req(p, GET("/hls/t1/240p/seg_000.ts", alice)).status, 200);                  // upgrade works on the open session at once
  wait_served(1, 1); CHECK_EQ(s.stats().served_gold.load(), (uint64_t)1);
  // load tester key
  CHECK_EQ(http_req(p, GET("/api/stats", "X-Load-Key: k3y\r\n")).status, 200);
  CHECK_EQ(http_req(p, GET("/api/stats", "X-Load-Key: wrong\r\n")).status, 401);
  CHECK_EQ(http_req(p, GET("/hls/t1/240p/seg_000.ts", "X-Load-Key: k3y\r\nX-Plan: gold\r\nX-Client-Id: 77\r\n")).status, 200);
  CHECK_EQ(http_req(p, POST("/api/network", "{\"profile\":\"edge\"}", "X-Load-Key: k3y\r\n")).status, 403);   // the key is not an admin
  // logout kills the token
  CHECK_EQ(http_req(p, POST("/api/logout", "{}", alice)).status, 200);
  CHECK_EQ(http_req(p, GET("/api/titles", alice)).status, 401);
  // brute force: 5 wrong passwords lock the account for a while, even for the right password
  http_req(p, POST("/api/register", "{\"username\":\"bob\",\"password\":\"bobpass123\"}"));
  for (int i = 0; i < 5; ++i) CHECK_EQ(http_req(p, POST("/api/login", "{\"username\":\"bob\",\"password\":\"bad" + std::to_string(i) + "\"}")).status, 401);
  CHECK_EQ(http_req(p, POST("/api/login", "{\"username\":\"bob\",\"password\":\"bobpass123\"}")).status, 429);
  s.stop();
}

// ---------------------------------------------------------------- scale: many connections must not mean many threads
static int thread_count() {
  std::ifstream f("/proc/self/status"); std::string line;
  while (std::getline(f, line)) if (line.rfind("Threads:", 0) == 0) return std::atoi(line.c_str() + 8);
  return -1;
}
static int dial(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(fd, (sockaddr*)&a, sizeof a) < 0) { close(fd); return -1; }
  timeval tv{20, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  return fd;
}
TEST(thousand_connections_use_few_threads) {
  Config c = cfg_for(make_root(), "/tmp/streamx_e2e_scale.db"); c.max_conns = 4000;
  Server s(c);
  std::string err; CHECK(s.start(err));
  int p = s.port();
  int before = thread_count();
  const int N = 1000;
  std::vector<int> fds;
  for (int i = 0; i < N; ++i) { int fd = dial(p); CHECK(fd >= 0); fds.push_back(fd); }
  // every connection makes a keep-alive request and stays open
  std::string req = "GET /api/health HTTP/1.1\r\nHost: x\r\n\r\n";
  for (int fd : fds) send(fd, req.data(), req.size(), MSG_NOSIGNAL);
  int ok = 0;
  for (int fd : fds) { char b[512]; ssize_t n = recv(fd, b, sizeof b, 0); if (n > 12 && std::string(b, 12) == "HTTP/1.1 200") ++ok; }
  CHECK_EQ(ok, N);
  int during = thread_count();
  CHECK(s.stats().active_conns.load() >= N);
  CHECK(during - before < 30);                              // the old design would be ~1000 threads here
  // 40 of the open connections now download a chunk at the same time, and the server still answers new clients
  std::vector<std::thread> th; std::atomic<int> good{0};
  std::string creq = "GET /hls/t1/240p/seg_000.ts HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
  for (int i = 0; i < 40; ++i) th.emplace_back([&, i] {
    int fd = fds[i]; send(fd, creq.data(), creq.size(), MSG_NOSIGNAL);
    size_t got = 0; char b[65536]; ssize_t n;
    while ((n = recv(fd, b, sizeof b, 0)) > 0) { got += (size_t)n; if (got >= 200000) break; }
    if (got >= 200000) ++good;
  });
  CHECK_EQ(http_req(p, GET("/api/health")).status, 200);    // a brand-new client is served while 1000 connections are open
  for (auto& t : th) t.join();
  CHECK_EQ(good.load(), 40);
  for (int fd : fds) close(fd);
  for (int i = 0; i < 200 && s.stats().active_conns.load() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
  CHECK_EQ(s.stats().active_conns.load(), 0);               // all closed connections were noticed and cleaned up
  s.stop();
}
TEST(idle_connections_are_closed_after_the_timeout) {
  Config c = cfg_for(make_root(), "/tmp/streamx_e2e_idle.db"); c.read_timeout_s = 1;
  Server s(c);
  std::string err; CHECK(s.start(err));
  int fd = dial(s.port());
  std::this_thread::sleep_for(std::chrono::milliseconds(2600));
  char b[16]; CHECK_EQ(recv(fd, b, sizeof b, 0), (ssize_t)0);   // server closed it
  close(fd); s.stop();
}

TEST(packet_loss_emulation_slows_chunks_and_is_counted) {
  Config c = cfg_for(make_root(), "/tmp/streamx_e2e_loss.db"); c.loss_pct = 100; c.loss_rto_ms = 40;   // every slice loses a packet
  Server s(c);
  std::string err; CHECK(s.start(err));
  auto t0 = std::chrono::steady_clock::now();
  auto r = http_req(s.port(), GET("/hls/t1/240p/seg_000.ts"));
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK_EQ(r.status, 200); CHECK_EQ(r.body.size(), (size_t)200000);                       // data is still complete and correct
  CHECK(s.stats().loss_events.load() >= 12);                                              // 200000 bytes = 13 slices
  CHECK(ms >= 12 * 40 * 0.9);                                                             // and each loss cost one RTO
  s.stop();
}
MINITEST_MAIN
