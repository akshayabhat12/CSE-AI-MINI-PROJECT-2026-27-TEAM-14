// loadgen - simulates N streaming clients (Gold + Silver mix) against the StreamX server.
// Every client: fetch playlists, then loop { choose bitrate with the ABR code, download a chunk,
// update a playback buffer } while a playback thread drains the buffer in real time.
// Reports QoE, bitrate, rebuffering and latency per tier, and can store everything in the server DB.
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <sstream>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "abr.hpp"
#include "nlohmann/json.hpp"
#include "util.hpp"

using json = nlohmann::json;

// ---------------------------------------------------------------- tiny blocking HTTP client
struct HttpResp {
  int status = 0;
  std::map<std::string, std::string> headers;
  std::string body;
  double ttfb_ms = 0;   // time from sending the request to receiving the response header (latency before data flows)
};

class HttpClient {
 public:
  HttpClient(std::string host, int port) : host_(std::move(host)), port_(port) {}
  ~HttpClient() { close_(); }

  bool request(const std::string& method, const std::string& path,
               const std::vector<std::pair<std::string, std::string>>& hdrs, const std::string& body,
               HttpResp& out) {
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (fd_ < 0 && !connect_()) return false;
      if (try_once(method, path, hdrs, body, out)) return true;
      close_();  // maybe the keep-alive connection was closed by the server: reconnect once
    }
    return false;
  }

 private:
  bool connect_() {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host_.c_str(), std::to_string(port_).c_str(), &hints, &res) != 0) return false;
    fd_ = ::socket(res->ai_family, res->ai_socktype, 0);
    if (fd_ < 0 || ::connect(fd_, res->ai_addr, res->ai_addrlen) < 0) { freeaddrinfo(res); close_(); return false; }
    freeaddrinfo(res);
    int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    timeval tv{60, 0};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return true;
  }
  void close_() { if (fd_ >= 0) { ::close(fd_); fd_ = -1; } buf_.clear(); }
  bool send_all(const std::string& s) {
    size_t off = 0;
    while (off < s.size()) {
      ssize_t k = ::send(fd_, s.data() + off, s.size() - off, MSG_NOSIGNAL);
      if (k <= 0) return false;
      off += (size_t)k;
    }
    return true;
  }
  bool fill() {
    char tmp[16384];
    ssize_t n = ::recv(fd_, tmp, sizeof tmp, 0);
    if (n <= 0) return false;
    buf_.append(tmp, (size_t)n);
    return true;
  }
  bool try_once(const std::string& method, const std::string& path,
                const std::vector<std::pair<std::string, std::string>>& hdrs, const std::string& body, HttpResp& out) {
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: " + host_ + "\r\nConnection: keep-alive\r\n";
    for (auto& h : hdrs) req += h.first + ": " + h.second + "\r\n";
    if (method == "POST") req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n" + body;
    auto t_req = std::chrono::steady_clock::now();
    if (!send_all(req)) return false;
    size_t he;
    while ((he = buf_.find("\r\n\r\n")) == std::string::npos) if (!fill()) return false;
    std::string head = buf_.substr(0, he);
    buf_.erase(0, he + 4);
    out = HttpResp{};
    out.ttfb_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_req).count();
    out.status = std::atoi(head.substr(9, 3).c_str());
    for (const auto& line : split(head, '\n')) {
      size_t c = line.find(':');
      if (c == std::string::npos) continue;
      out.headers[lower(trim(line.substr(0, c)))] = trim(line.substr(c + 1));
    }
    size_t len = out.headers.count("content-length") ? std::strtoull(out.headers["content-length"].c_str(), nullptr, 10) : 0;
    while (buf_.size() < len) if (!fill()) return false;
    out.body = buf_.substr(0, len);
    buf_.erase(0, len);
    if (lower(out.headers["connection"]) == "close") close_();
    return true;
  }
  std::string host_;
  int port_;
  int fd_ = -1;
  std::string buf_;
};

// ---------------------------------------------------------------- playback buffer (producer/consumer)
class PlaybackBuffer {
 public:
  PlaybackBuffer(double max_s, double start_s, double total_s) : max_(max_s), start_(start_s), total_(total_s) {}

  // Download thread: wait for room, then add a chunk (seconds of video).
  // `gen` is the generation the chunk was requested in. If the viewer sought meanwhile, the chunk is
  // stale: it is thrown away and false is returned.
  bool add(double seg_s, int gen) {
    std::unique_lock<std::mutex> lk(m_);
    not_full_.wait(lk, [&] { return gen != gen_ || level_ + seg_s <= max_ + 1e-9 || done_; });
    if (gen != gen_) return false;
    level_ += seg_s;
    added_ += seg_s;
    return true;
  }
  int generation() { std::lock_guard<std::mutex> lk(m_); return gen_; }
  bool finished() { std::lock_guard<std::mutex> lk(m_); return done_; }
  // Playback controls (like the buttons of a real player), triggered at a time since the client started:
  void schedule_pause(double at_s, double for_s) { std::lock_guard<std::mutex> lk(m_); pause_at_ = at_s; pause_for_ = for_s; }
  void schedule_seek(double at_s, double to_video_s) { std::lock_guard<std::mutex> lk(m_); seek_at_ = at_s; seek_to_ = to_video_s; }
  // Download thread: did a seek happen since the last call? Then it must restart at video second *to_s.
  bool take_seek(double* to_s) {
    std::lock_guard<std::mutex> lk(m_);
    if (!seek_flag_) return false;
    seek_flag_ = false; *to_s = seek_to_; return true;
  }
  double paused_s() { std::lock_guard<std::mutex> lk(m_); return paused_total_; }
  double seek_wait_ms() { std::lock_guard<std::mutex> lk(m_); return seek_wait_ms_; }
  int seeks() { std::lock_guard<std::mutex> lk(m_); return seeks_; }
  double level() { std::lock_guard<std::mutex> lk(m_); return level_; }

  // Playback thread: runs until all video has been played (or abort is set).
  void play_loop(std::atomic<bool>& abort) {
    auto last = Clock::now();
    auto t0 = last;
    bool started = false;
    double stall_began = 0;
    while (!abort) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      auto now = Clock::now();
      double dt = secs(now - last);
      last = now;
      bool notify = false;
      {
        std::unique_lock<std::mutex> lk(m_);
        double el = secs(now - t0);
        // PAUSE: the viewer pressed pause. Nothing is played and nothing counts as a freeze.
        if (pause_at_ >= 0 && el >= pause_at_ && el < pause_at_ + pause_for_) { paused_total_ += dt; continue; }
        // SEEK: the viewer jumped to another position. The buffer is emptied and all chunks that are
        // still on the way become stale (gen_ changes). Waiting for the new position is a "seek wait",
        // not a freeze.
        if (seek_at_ >= 0 && !seek_done_ && started && !done_ && el >= seek_at_) {
          seek_done_ = true; seek_flag_ = true; ++seeks_; ++gen_;
          level_ = 0; played_ = seek_to_; added_ = seek_to_;
          playing_ = false; seeking_ = true; seek_began_ = el; stall_began = 0;
          not_full_.notify_all();
        }
        if (!playing_) {
          bool all_downloaded = added_ >= total_ - 1e-6;
          if (level_ >= start_ || (all_downloaded && level_ > 0)) {
            playing_ = true;
            if (!started) { started = true; startup_ms_ = secs(now - t0) * 1000; }
            else if (seeking_) { seeking_ = false; seek_wait_ms_ += (el - seek_began_) * 1000; }
            else if (stall_began > 0) { events_.push_back({secs(now - t0), stall_began, secs(now - t0) - stall_began}); stall_began = 0; }
          } else {
            if (started && !seeking_) rebuf_s_ += dt;
            continue;
          }
        }
        double use = std::min(level_, dt);
        level_ -= use;
        played_ += use;
        notify = true;
        if (played_ >= total_ - 1e-6) { done_ = true; }
        else if (level_ <= 1e-9) {  // buffer ran dry: stall
          playing_ = false;
          ++stalls_;
          stall_began = secs(now - t0);
          rebuf_s_ += std::max(0.0, dt - use);
        }
      }
      if (notify) not_full_.notify_all();
      std::lock_guard<std::mutex> lk(m_);
      if (done_) break;
    }
    std::lock_guard<std::mutex> lk(m_);
    done_ = true;
    not_full_.notify_all();
  }
  struct Stall { double t, began, dur; };
  double rebuf_s() { std::lock_guard<std::mutex> lk(m_); return rebuf_s_; }
  double startup_ms() { std::lock_guard<std::mutex> lk(m_); return startup_ms_; }
  double played() { std::lock_guard<std::mutex> lk(m_); return played_; }
  int stalls() { std::lock_guard<std::mutex> lk(m_); return stalls_; }
  std::vector<Stall> stall_events() { std::lock_guard<std::mutex> lk(m_); return events_; }

 private:
  std::mutex m_;
  std::condition_variable not_full_;
  double level_ = 0, max_, start_, total_, added_ = 0, played_ = 0, rebuf_s_ = 0, startup_ms_ = 0;
  bool playing_ = false, done_ = false;
  int stalls_ = 0;
  // playback controls
  int gen_ = 0, seeks_ = 0;
  double pause_at_ = -1, pause_for_ = 0, paused_total_ = 0, seek_at_ = -1, seek_to_ = 0, seek_began_ = 0, seek_wait_ms_ = 0;
  bool seek_done_ = false, seek_flag_ = false, seeking_ = false;
  std::vector<Stall> events_;
};

// ---------------------------------------------------------------- one simulated client
struct Opts {
  std::string host = "127.0.0.1", video = "demo1", abr = "buffer", out, trace_label, load_key;
  std::vector<std::string> videos;   // several titles: every client picks one (popular titles more often)
  double zipf_s = 1.0;               // popularity skew of that choice (1 = classic Zipf)
  int spread_ms = 1200;              // clients start at a random moment within this time
  int port = 8080, clients = 5, gold = 0, seed = 1, max_segments = 0, exp_id = 0;
  double buffer_max = 20.0, start_buffer = 4.0;
  double pause_at = -1, pause_for = 0, seek_at = -1;   // playback controls (seconds since the client started)
  int seek_seg = -1;                                    // chunk number to jump to
  bool experiment = false, post_metrics = true;
};

struct ClientResult {
  int id = 0;
  bool gold = false, ok = false;
  std::string session;
  int segments = 0, switches = 0, stalls = 0, errors = 0, seeks = 0;
  double paused_s = 0, seek_wait_ms = 0;
  double avg_kbps = 0, rebuf_s = 0, rebuf_ratio = 0, startup_ms = 0, qoe = 0;
  std::vector<double> dl_ms;
  json events = json::array();
};

static void run_client(const Opts& o, int index, ClientResult& R) {
  R.id = 1000 + index;
  R.gold = index < o.gold;
  R.session = "lg-" + std::to_string(R.id) + "-" + std::to_string(o.exp_id) + "-" + std::to_string(o.seed);
  std::mt19937 rng(o.seed * 1000 + index);
  std::this_thread::sleep_for(std::chrono::milliseconds(std::uniform_int_distribution<int>(0, std::max(1, o.spread_ms))(rng)));
  std::string video = o.video;
  if (!o.videos.empty()) {   // pick a title with Zipf popularity: the first title in the list is the most popular
    std::vector<double> w;
    for (size_t k = 0; k < o.videos.size(); ++k) w.push_back(1.0 / std::pow((double)(k + 1), o.zipf_s));
    video = o.videos[std::discrete_distribution<int>(w.begin(), w.end())(rng)];
  }

  HttpClient http(o.host, o.port);
  std::vector<std::pair<std::string, std::string>> H = {
      {"X-Plan", R.gold ? "gold" : "silver"}, {"X-Client-Id", std::to_string(R.id)}, {"X-Session", R.session}, {"X-Load-Key", o.load_key}};
  HttpResp r;
  const std::string base = "/hls/" + video + "/";
  if (!http.request("GET", base + "master.m3u8", H, "", r) || r.status != 200) { R.errors++; return; }

  // parse master playlist: BANDWIDTH + next line = variant uri
  struct Level { int kbps; std::string dir; };
  std::vector<Level> levels;
  auto lines = split(r.body, '\n');
  for (size_t i = 0; i + 1 < lines.size(); ++i) {
    std::string l = trim(lines[i]);
    size_t b = l.find("BANDWIDTH=");
    if (l.rfind("#EXT-X-STREAM-INF", 0) == 0 && b != std::string::npos) {
      int bw = std::atoi(l.c_str() + b + 10);
      std::string uri = trim(lines[i + 1]);
      size_t slash = uri.find('/');
      levels.push_back({bw / 1000, slash == std::string::npos ? uri : uri.substr(0, slash)});
    }
  }
  if (levels.empty()) { R.errors++; return; }
  std::sort(levels.begin(), levels.end(), [](auto& a, auto& b) { return a.kbps < b.kbps; });
  std::vector<int> ladder;
  for (auto& l : levels) ladder.push_back(l.kbps);

  // parse first variant playlist: segment names and durations
  if (!http.request("GET", base + levels[0].dir + "/index.m3u8", H, "", r) || r.status != 200) { R.errors++; return; }
  std::vector<std::string> segs;
  std::vector<double> durs;
  auto pl = split(r.body, '\n');
  for (size_t i = 0; i < pl.size(); ++i) {
    std::string l = trim(pl[i]);
    if (l.rfind("#EXTINF:", 0) == 0) durs.push_back(std::atof(l.c_str() + 8));
    else if (!l.empty() && l[0] != '#') segs.push_back(l);
  }
  size_t n = std::min(segs.size(), durs.size());
  if (o.max_segments > 0) n = std::min<size_t>(n, (size_t)o.max_segments);
  if (n == 0) { R.errors++; return; }
  double total_s = 0;
  for (size_t i = 0; i < n; ++i) total_s += durs[i];

  PlaybackBuffer buf(o.buffer_max, o.start_buffer, total_s);
  if (o.pause_at >= 0 && o.pause_for > 0) buf.schedule_pause(o.pause_at, o.pause_for);
  if (o.seek_at >= 0 && o.seek_seg >= 0 && (size_t)o.seek_seg < n) {
    double to = 0;
    for (int k = 0; k < o.seek_seg; ++k) to += durs[k];
    buf.schedule_seek(o.seek_at, to);
  }
  std::atomic<bool> abort{false};
  std::thread player([&] { buf.play_loop(abort); });

  auto algo = abr::make(o.abr);
  abr::Ewma est(0.4);
  double last_sample_kbps = 0, rtt_est_ms = 0;   // raw speed of the last chunk (MPC needs it)
  auto t0 = Clock::now();
  int level = 0, last_level = -1, retries = 0;
  double sum_mbps = 0, sum_switch = 0, prev_mbps = -1, sum_kbps = 0;
  bool dl_failed = false;
  size_t i = 0;

  // Live reporting, like the browser player: every 2 s only the NEW events plus a fresh summary are sent, so the
  // dashboards fill while the video plays. The server stores the summary with INSERT OR REPLACE, so each report
  // simply updates the session row. One last report is sent at the end.
  size_t events_sent = 0, stalls_sent = 0;
  auto last_report = Clock::now();
  auto report = [&](bool final_report) {
    if (!o.post_metrics) return;
    json evs = json::array();
    for (; events_sent < R.events.size(); ++events_sent) evs.push_back(R.events[events_sent]);
    auto st = buf.stall_events();
    for (; stalls_sent < st.size(); ++stalls_sent)
      evs.push_back({{"t", st[stalls_sent].t}, {"type", "stall"}, {"dur_ms", st[stalls_sent].dur * 1000.0}});
    double rebuf = buf.rebuf_s(), played = std::max(1.0, buf.played());
    json body = {{"client_id", R.id}, {"session_id", R.session}, {"video", video}, {"experiment_id", o.exp_id},
                 {"plan", R.gold ? "gold" : "silver"}, {"events", evs},
                 {"summary", {{"qoe", sum_mbps - 4.3 * rebuf - 1.0 * sum_switch}, {"avg_kbps", R.segments ? sum_kbps / R.segments : 0.0},
                              {"rebuf_s", rebuf}, {"rebuf_ratio", rebuf / (played + rebuf)}, {"startup_ms", buf.startup_ms()},
                              {"switches", R.switches}, {"segments", R.segments}}}};
    HttpResp pr;
    http.request("POST", "/api/metrics", H, body.dump(), pr);
    last_report = Clock::now();
    (void)final_report;
  };

  while (!dl_failed) {
    if (secs(Clock::now() - last_report) >= 2.0 && R.segments > 0) report(false);
    double seek_to = 0;
    if (buf.take_seek(&seek_to)) {          // viewer seeked: restart the download at that chunk
      double c = 0; size_t k = 0;
      while (k < n && c + durs[k] <= seek_to + 1e-6) c += durs[k++];
      i = k;
    }
    if (i >= n) {                           // everything downloaded: wait for the end (or for a seek)
      if (buf.finished()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    const int gen = buf.generation();
    abr::Input in;
    in.buffer_s = buf.level();
    in.last_tput_kbps = est.value();
    in.sample_kbps = last_sample_kbps;
    in.rtt_s = rtt_est_ms / 1000.0;
    in.last_level = level;
    in.seg_dur_s = durs[i];
    level = i == 0 ? 0 : algo->choose(in, ladder);
    if (last_level >= 0 && level != last_level) {
      R.switches++;
      R.events.push_back({{"t", secs(Clock::now() - t0)}, {"type", "switch"}, {"from", last_level}, {"to", level}});
    }
    last_level = level;

    auto ts = Clock::now();
    bool ok = http.request("GET", base + levels[level].dir + "/" + segs[i], H, "", r);
    double dl_ms = ms_between(ts, Clock::now());
    if (!ok || r.status != 200) {
      R.errors++;
      if (ok && r.status == 503 && ++retries < 20) {  // server busy: back off and retry the same chunk
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        continue;                           // same chunk again
      }
      dl_failed = true;
      break;
    }
    retries = 0;
    double kbps = r.body.size() * 8.0 / std::max(1.0, dl_ms);  // bytes*8 / ms = kbit/s
    est.add(kbps);
    // transfer speed WITHOUT the waiting before the first byte (queue + round trip); the delay itself is tracked separately
    last_sample_kbps = r.body.size() * 8.0 / std::max(1.0, dl_ms - r.ttfb_ms);
    rtt_est_ms = rtt_est_ms > 0 ? 0.6 * rtt_est_ms + 0.4 * r.ttfb_ms : r.ttfb_ms;
    R.dl_ms.push_back(dl_ms);
    if (!buf.add(durs[i], gen)) continue;   // seek happened while this chunk was on the way: drop it
    ++R.segments;
    double mbps = ladder[level] / 1000.0;
    sum_mbps += mbps;
    sum_kbps += ladder[level];
    if (prev_mbps >= 0) sum_switch += std::abs(mbps - prev_mbps);
    prev_mbps = mbps;
    R.events.push_back({{"t", secs(Clock::now() - t0)}, {"type", "seg"}, {"seg", (int)i}, {"level", level},
                        {"kbps", kbps}, {"dl_ms", dl_ms}, {"ttfb_ms", r.ttfb_ms}, {"bytes", r.body.size()}, {"buffer_s", buf.level()},
                        {"cache", r.headers.count("x-cache") ? r.headers["x-cache"] : ""}});
    ++i;
  }
  // wait for the video to finish playing (or stop the player if the download loop failed)
  if (dl_failed) abort = true;
  player.join();

  R.stalls = buf.stalls();
  R.rebuf_s = buf.rebuf_s();
  R.startup_ms = buf.startup_ms();
  double played = std::max(1.0, buf.played());
  R.rebuf_ratio = R.rebuf_s / (played + R.rebuf_s);
  R.avg_kbps = R.segments ? sum_kbps / R.segments : 0;
  R.qoe = sum_mbps - 4.3 * R.rebuf_s - 1.0 * sum_switch;
  R.ok = !dl_failed;
  R.seeks = buf.seeks(); R.paused_s = buf.paused_s(); R.seek_wait_ms = buf.seek_wait_ms();

  report(true);
}

static double percentile(std::vector<double> v, double p) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  return v[std::min(v.size() - 1, (size_t)(p * (v.size() - 1) + 0.5))];
}

static void usage() {
  std::cout <<
R"(loadgen - simulated streaming clients

  --host H --port N       server (default 127.0.0.1:8080)
  --videos A,B,C          several titles; each client picks one by Zipf popularity (first = most popular)
  --zipf S                popularity skew for --videos (default 1.0)
  --spread-s N            clients start at a random time within N seconds (default 1.2)
  --video ID              video id from media/titles.json (default demo1)
  --clients N             number of clients (default 5)
  --gold G                how many of them are Gold (default 0)
  --abr A                 rate | buffer | hysteresis | bola | mpc | rmpc (default buffer)
  --seed S                random seed (start delays) (default 1)
  --segments N            play only the first N chunks (default: whole video)
  --buffer-max S          max buffer seconds (default 20)
  --experiment            register an experiment on the server and tag all data with its id
  --load-key K            secret matching the server's --load-key (needed when the server has login on)
  --trace-label NAME      label stored with the experiment (e.g. stepdown)
  --pause-at S            press pause S seconds after the client started ...
  --pause-for S           ... and resume after S seconds (no freeze is counted)
  --seek-at S             jump to another position S seconds after the client started ...
  --seek-to-seg K         ... to chunk number K (backward seeks hit the server cache)
  --no-post               do not send metrics to the server
  --out FILE.csv          write per-client results to CSV
)";
}

int main(int argc, char** argv) {
  Opts o;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto nx = [&]() -> std::string { if (i + 1 >= argc) { std::cerr << "missing value for " << a << "\n"; std::exit(2); } return argv[++i]; };
    if (a == "--help" || a == "-h") { usage(); return 0; }
    else if (a == "--host") o.host = nx();
    else if (a == "--port") o.port = std::atoi(nx().c_str());
    else if (a == "--video") o.video = nx();
    else if (a == "--videos") { std::stringstream ss(nx()); std::string t; while (std::getline(ss, t, ',')) if (!t.empty()) o.videos.push_back(t); }
    else if (a == "--zipf") o.zipf_s = std::atof(nx().c_str());
    else if (a == "--spread-s") o.spread_ms = (int)(1000 * std::atof(nx().c_str()));
    else if (a == "--clients") o.clients = std::max(1, std::atoi(nx().c_str()));
    else if (a == "--gold") o.gold = std::atoi(nx().c_str());
    else if (a == "--abr") o.abr = nx();
    else if (a == "--seed") o.seed = std::atoi(nx().c_str());
    else if (a == "--segments") o.max_segments = std::atoi(nx().c_str());
    else if (a == "--buffer-max") o.buffer_max = std::atof(nx().c_str());
    else if (a == "--experiment") o.experiment = true;
    else if (a == "--trace-label") o.trace_label = nx();
    else if (a == "--load-key") o.load_key = nx();
    else if (a == "--pause-at") o.pause_at = std::atof(nx().c_str());
    else if (a == "--pause-for") o.pause_for = std::atof(nx().c_str());
    else if (a == "--seek-at") o.seek_at = std::atof(nx().c_str());
    else if (a == "--seek-to-seg") o.seek_seg = std::atoi(nx().c_str());
    else if (a == "--no-post") o.post_metrics = false;
    else if (a == "--out") o.out = nx();
    else { std::cerr << "unknown option " << a << "\n"; usage(); return 2; }
  }
  if (!abr::make(o.abr)) { std::cerr << "unknown ABR '" << o.abr << "' (rate|buffer|hysteresis|bola|mpc|rmpc)\n"; return 2; }

  std::string policy = "unknown";
  {
    HttpClient c(o.host, o.port);
    const std::vector<std::pair<std::string, std::string>> KEY = {{"X-Load-Key", o.load_key}};   // lets the load tester talk to a server with login on
    HttpResp r;
    if (!c.request("GET", "/api/stats", KEY, "", r) || r.status != 200) { std::cerr << "cannot reach server at " << o.host << ":" << o.port << "\n"; return 1; }
    auto j = json::parse(r.body, nullptr, false);
    if (!j.is_discarded() && j.contains("policy")) policy = j["policy"].get<std::string>();
    if (o.experiment) {
      json b = {{"abr", o.abr}, {"policy", policy}, {"n_clients", o.clients}, {"trace", o.trace_label}, {"seed", o.seed}};
      if (c.request("POST", "/api/experiments", KEY, b.dump(), r) && r.status == 200) {
        o.exp_id = json::parse(r.body)["id"].get<int>();
        std::cout << "experiment id " << o.exp_id << "\n";
      }
    }
  }

  std::cout << "starting " << o.clients << " clients (" << o.gold << " gold, " << o.clients - o.gold << " silver), abr=" << o.abr
            << ", policy=" << policy << ", video=" << o.video << "\n" << std::flush;
  std::vector<ClientResult> res(o.clients);
  std::vector<std::thread> th;
  for (int i = 0; i < o.clients; ++i) th.emplace_back(run_client, std::cref(o), i, std::ref(res[i]));
  for (auto& t : th) t.join();

  if (o.experiment) {
    HttpClient c(o.host, o.port);
    HttpResp r;
    c.request("POST", "/api/experiments/end", {{"X-Load-Key", o.load_key}}, "{}", r);
  }

  auto line = [&](const char* name, bool gold) {
    int n = 0, ok = 0, sw = 0, st = 0, err = 0;
    double qoe = 0, kb = 0, rr = 0;
    std::vector<double> dl;
    for (auto& c : res) {
      if (c.gold != gold) continue;
      ++n; ok += c.ok; qoe += c.qoe; kb += c.avg_kbps; rr += c.rebuf_ratio; sw += c.switches; st += c.stalls; err += c.errors;
      dl.insert(dl.end(), c.dl_ms.begin(), c.dl_ms.end());
    }
    if (!n) return;
    std::printf("%-7s clients=%-3d finished=%-3d QoE=%7.2f  avg_kbps=%7.0f  rebuf=%5.2f%%  switches/client=%4.1f  stalls=%d  errors=%d  chunk_ms p50=%.0f p95=%.0f\n",
                name, n, ok, qoe / n, kb / n, 100.0 * rr / n, (double)sw / n, st, err, percentile(dl, 0.5), percentile(dl, 0.95));
  };
  std::cout << "\n=== results ===\n";
  line("gold", true);
  line("silver", false);
  {  // Jain's fairness index of the clients' average quality: 1 = equal, 1/n = one client gets everything
    double sx = 0, sxx = 0;
    for (auto& c : res) { sx += c.avg_kbps; sxx += c.avg_kbps * c.avg_kbps; }
    if (sxx > 0) std::printf("fairness (Jain index of average quality, all clients) = %.3f\n", sx * sx / ((double)res.size() * sxx));
  }
  if (o.pause_at >= 0 || o.seek_at >= 0) {
    int sk = 0; double pa = 0, sw = 0;
    for (auto& c : res) { sk += c.seeks; pa += c.paused_s; sw += c.seek_wait_ms; }
    std::printf("playback controls: seeks=%d  avg paused=%.1f s  avg seek wait=%.0f ms\n", sk, pa / res.size(), sw / std::max(1, sk));
  }

  if (!o.out.empty()) {
    std::ofstream f(o.out);
    f << "client,tier,finished,segments,qoe,avg_kbps,rebuf_s,rebuf_ratio,startup_ms,switches,stalls,errors\n";
    for (auto& c : res)
      f << c.id << "," << (c.gold ? "gold" : "silver") << "," << c.ok << "," << c.segments << "," << c.qoe << "," << c.avg_kbps << ","
        << c.rebuf_s << "," << c.rebuf_ratio << "," << c.startup_ms << "," << c.switches << "," << c.stalls << "," << c.errors << "\n";
    std::cout << "wrote " << o.out << "\n";
  }
  int failed = 0;
  for (auto& c : res) failed += c.ok ? 0 : 1;
  return failed ? 3 : 0;
}
