#include "server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cmath>
#include <map>
#include <random>
#include <thread>

using json = nlohmann::json;

// The connection the current handler thread is working on (chunk requests need it to finish asynchronously).
static thread_local std::shared_ptr<void> tls_conn_;
static thread_local bool tls_async_ = false;
namespace fs = std::filesystem;

static bool send_all(int fd, const char* p, size_t n) {
  while (n) {
    ssize_t k = ::send(fd, p, n, MSG_NOSIGNAL);
    if (k < 0) { if (errno == EINTR) continue; return false; }
    p += k; n -= (size_t)k;
  }
  return true;
}

static BytesPtr read_file(const std::string& path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) return nullptr;
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) return nullptr;
  auto sz = f.tellg();
  if (sz < 0) return nullptr;
  auto v = std::make_shared<Bytes>((size_t)sz);
  f.seekg(0);
  f.read(v->data(), sz);
  if (!f) return nullptr;
  return v;
}

static int to_int(const std::string& s, int def = 0) {
  if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos) return def;
  return std::atoi(s.c_str());
}

static bool id_ok(const std::string& s, size_t max_len = 64) {
  if (s.empty() || s.size() > max_len) return false;
  for (unsigned char c : s) if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
  return true;
}

Server::Server(Config cfg)
    : cfg_(std::move(cfg)),
      sched_(cfg_.max_pending, cfg_.aging_ms, cfg_.gold_streak,
             cfg_.policy == "fifo" ? Policy::Fifo : Policy::GoldSilver),
      cache_((size_t)cfg_.cache_mb * 1024 * 1024, 8, cfg_.cache_policy == "arc" ? CachePolicy::Arc : cfg_.cache_policy == "lfu" ? CachePolicy::Lfu : CachePolicy::Lru),
      db_(cfg_.db),
      hub_("ffmpeg", cfg_.live_max_channels, cfg_.live_max_viewers) { hub_.set_allow_private_urls(cfg_.live_allow_private_urls); hub_.set_ytdlp(cfg_.ytdlp); }

Server::~Server() { stop(); }

bool Server::start(std::string& err) {
  ffmpeg_ok_ = std::system("ffmpeg -version >/dev/null 2>&1 && ffprobe -version >/dev/null 2>&1 && bash --version >/dev/null 2>&1") == 0;
  if (cfg_.encode_script.empty()) cfg_.encode_script = cfg_.root + "/tools/encode.sh";
  if (!ffmpeg_ok_) std::cerr << "[streamx] ffmpeg/ffprobe/bash not found: video upload is disabled (install ffmpeg to enable it)\n";
  live_ok_ = cfg_.live && ffmpeg_ok_;
  if (cfg_.live && !ffmpeg_ok_) std::cerr << "[streamx] live streaming is disabled: it needs ffmpeg\n";
  if (!db_.ok()) { err = "cannot open database " + cfg_.db; return false; }
  if (!cfg_.peers.empty()) {   // peer cache: every pod gets the same list; this pod must be in it
    if (cfg_.peer_secret.empty()) { err = "peer cache needs a secret (--peer-secret or STREAMX_PEER_KEY): the internal endpoint must not be open"; return false; }
    for (size_t i = 0; i < cfg_.peers.size(); ++i) {
      const std::string& e = cfg_.peers[i];
      size_t c = e.rfind(':');
      int port = c == std::string::npos ? 0 : std::atoi(e.c_str() + c + 1);
      if (c == std::string::npos || c == 0 || port < 1 || port > 65535) { err = "bad peer '" + e + "' (expected host:port)"; return false; }
      peer_host_.push_back(e.substr(0, c)); peer_port_.push_back(port);
      breakers_.push_back(std::make_unique<peer::Breaker>());
      if (e == cfg_.self) self_idx_ = (int)i;
    }
    if (self_idx_ < 0) { err = "--self '" + cfg_.self + "' is not in the --peers list"; return false; }
    ring_ = std::make_unique<peer::Ring>(cfg_.peers);
    std::cerr << "[streamx] peer cache on: " << cfg_.peers.size() << " pods, I am #" << self_idx_ << " (" << cfg_.self << ")\n";
  }
  if (cfg_.auth) {   // make sure the built-in administrator exists
    auth::User admin;
    if (!db_.user_get("admin", admin)) {
      std::string pw = cfg_.admin_password.empty() ? auth::random_hex(8) : cfg_.admin_password;
      admin.username = "admin"; admin.role = "admin"; admin.plan = "gold"; admin.iterations = cfg_.pbkdf2_iters;
      std::string salt = auth::random_bytes(16);
      admin.salt_hex = auth::to_hex((const uint8_t*)salt.data(), salt.size());
      admin.hash_hex = auth::pbkdf2_hex(pw, salt, admin.iterations);
      if (db_.user_create(admin) == 0) { err = "cannot create the admin account"; return false; }
      if (cfg_.admin_password.empty()) std::cerr << "[streamx] created account 'admin' with password: " << pw << "   (shown once; use --admin-password to choose one)\n";
      else std::cerr << "[streamx] created account 'admin'\n";
    }
    if (cfg_.demo_users) {   // two ready-made viewers so both priority classes can be shown without registering
      for (const char* nm : {"gold_demo", "silver_demo"}) {
        auth::User d;
        if (db_.user_get(nm, d)) continue;
        d.username = nm; d.role = "viewer"; d.plan = std::string(nm) == "gold_demo" ? "gold" : "silver"; d.iterations = cfg_.pbkdf2_iters;
        std::string salt = auth::random_bytes(16);
        d.salt_hex = auth::to_hex((const uint8_t*)salt.data(), salt.size());
        d.hash_hex = auth::pbkdf2_hex("demo1234", salt, d.iterations);
        db_.user_create(d);
      }
      std::cerr << "[streamx] demo accounts ready: gold_demo and silver_demo, password demo1234\n";
    }
  }
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ >= 0) ::fcntl(listen_fd_, F_SETFD, FD_CLOEXEC);   // ffmpeg (started for uploads) must not inherit sockets
  if (listen_fd_ < 0) { err = "socket() failed"; return false; }
  int one = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons((uint16_t)cfg_.port);
  if (::bind(listen_fd_, (sockaddr*)&a, sizeof a) < 0) { err = std::string("bind failed: ") + std::strerror(errno); return false; }
  if (::listen(listen_fd_, 1024) < 0) { err = "listen failed"; return false; }
  ::fcntl(listen_fd_, F_SETFL, ::fcntl(listen_fd_, F_GETFL) | O_NONBLOCK);
  { rlimit rl{}; if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) { rl.rlim_cur = rl.rlim_max; ::setrlimit(RLIMIT_NOFILE, &rl); } }   // many connections need many file descriptors
  socklen_t len = sizeof a;
  getsockname(listen_fd_, (sockaddr*)&a, &len);
  port_ = ntohs(a.sin_port);

  if (!cfg_.trace.empty()) {
    std::string p = cfg_.trace;
    if (!fs::exists(p)) p = cfg_.root + "/" + cfg_.trace;
    auto pts = load_trace(p);
    if (pts.empty()) { err = "cannot read trace " + cfg_.trace; return false; }
    trace_ = std::make_unique<TraceThread>(bucket_, std::move(pts), cfg_.trace_loop);
    trace_->start();
  }
  t_start_ = Clock::now();
  for (int i = 0; i < cfg_.workers; ++i) workers_.emplace_back([this] { worker_loop(); });
  epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
  wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (epfd_ < 0 || wake_fd_ < 0) { err = "epoll_create failed"; return false; }
  { epoll_event e{}; e.events = EPOLLIN; e.data.fd = listen_fd_; ::epoll_ctl(epfd_, EPOLL_CTL_ADD, listen_fd_, &e); }
  { epoll_event e{}; e.events = EPOLLIN; e.data.fd = wake_fd_; ::epoll_ctl(epfd_, EPOLL_CTL_ADD, wake_fd_, &e); }
  for (int i = 0; i < std::max(1, cfg_.handlers); ++i) handlers_.emplace_back([this] { handler_loop(); });
  timer_th_ = std::thread([this] { timer_loop(); });
  hist_th_ = std::thread([this] { hist_loop(); });
  epoll_th_ = std::thread([this] { epoll_loop(); });
  started_ = true;
  return true;
}

void Server::stop() {
  if (!started_.exchange(false)) {
    if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
    return;
  }
  stopping_ = true;
  hub_.stop_all();                                       // live encoders: kill and join (viewers get a close frame)
  if (int pid = enc_pid_.load()) ::kill(pid, SIGTERM);   // stop a running ffmpeg
  { uint64_t one = 1; (void)!::write(wake_fd_, &one, sizeof one); }
  if (epoll_th_.joinable()) epoll_th_.join();
  ::close(listen_fd_);
  listen_fd_ = -1;
  { std::lock_guard<std::mutex> lk(conn_m_); for (auto& kv : conns_) ::shutdown(kv.first, SHUT_RDWR); }   // wakes workers blocked in send()
  sched_.stop();
  for (auto& w : workers_) if (w.joinable()) w.join();
  workers_.clear();
  { std::lock_guard<std::mutex> lk(task_m_); handlers_stop_ = true; }
  task_cv_.notify_all(); timer_cv_.notify_all();
  for (auto& h : handlers_) if (h.joinable()) h.join();
  handlers_.clear();
  if (timer_th_.joinable()) timer_th_.join();
  { std::lock_guard<std::mutex> lk(hist_m_); hist_stop_ = true; }
  hist_cv_.notify_all();
  if (hist_th_.joinable()) hist_th_.join();
  { std::lock_guard<std::mutex> lk(conn_m_); conns_.clear(); }
  ::close(epfd_); ::close(wake_fd_); epfd_ = wake_fd_ = -1;
  if (trace_) trace_->stop();
  { std::vector<std::thread> t; { std::lock_guard<std::mutex> lk(jt_m_); t.swap(job_threads_); } for (auto& th : t) if (th.joinable()) th.join(); }
  db_.stop();
}

bool Server::reply(int fd, int code, const std::string& ctype, const std::string& body, bool ka, const std::string& extra) {
  std::string r = http::simple_response(code, ctype, body, ka, extra);
  return send_all(fd, r.data(), r.size());
}

bool Server::reply_json(int fd, int code, const json& j, bool ka, const std::string& extra) {
  return reply(fd, code, "application/json", j.dump(), ka, "Cache-Control: no-store\r\n" + extra);
}

// ================================================================ event-driven connection handling
void Server::post_task(std::function<void()> fn) {
  { std::lock_guard<std::mutex> lk(task_m_); if (handlers_stop_) return; tasks_.push_back(std::move(fn)); }
  task_cv_.notify_one();
}

void Server::handler_loop() {
  for (;;) {
    std::function<void()> fn;
    {
      std::unique_lock<std::mutex> lk(task_m_);
      task_cv_.wait(lk, [&] { return handlers_stop_ || !tasks_.empty(); });
      if (tasks_.empty()) return;     // stopping and nothing left
      fn = std::move(tasks_.front()); tasks_.pop_front();
    }
    fn();
  }
}

void Server::timer_after(int ms, std::function<void()> fn) {
  { std::lock_guard<std::mutex> lk(task_m_); timers_.emplace(Clock::now() + std::chrono::milliseconds(ms), std::move(fn)); }
  timer_cv_.notify_one();
}

// Keeps one stats snapshot per second for 5 minutes, so the dashboard charts are full as soon as the page opens
// (and survive a refresh) instead of only starting to fill when the page is opened.
void Server::hist_loop() {
  std::unique_lock<std::mutex> lk(hist_m_);
  while (!hist_stop_) {
    lk.unlock();
    json j = stats_json();
    lk.lock();
    hist_.push_back(std::move(j));
    if (hist_.size() > 300) hist_.pop_front();
    hist_cv_.wait_for(lk, std::chrono::seconds(1), [&] { return hist_stop_; });
  }
}

void Server::timer_loop() {   // runs delayed work (the emulated network delay) without blocking any other thread
  std::unique_lock<std::mutex> lk(task_m_);
  while (!handlers_stop_) {
    if (timers_.empty()) { timer_cv_.wait(lk); continue; }
    auto due = timers_.begin()->first;
    if (Clock::now() < due) { timer_cv_.wait_until(lk, due); continue; }
    auto fn = std::move(timers_.begin()->second);
    timers_.erase(timers_.begin());
    lk.unlock();
    post_task(std::move(fn));
    lk.lock();
  }
}

void Server::rearm(const ConnPtr& c) {
  if (c->closed) return;
  c->last_ms = (long long)now_ms();
  c->armed = true;
  epoll_event e{};
  e.events = EPOLLIN | EPOLLONESHOT | EPOLLRDHUP;   // ONESHOT: only one handler works on a connection at a time
  e.data.fd = c->fd;
  if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, c->fd, &e) < 0 && errno == ENOENT) ::epoll_ctl(epfd_, EPOLL_CTL_ADD, c->fd, &e);
}

void Server::close_conn(const ConnPtr& c) {
  if (c->closed.exchange(true)) return;
  if (c->on_close) c->on_close();                 // WebSocket: leave the live channel / detach the broadcaster
  ::epoll_ctl(epfd_, EPOLL_CTL_DEL, c->fd, nullptr);
  ::shutdown(c->fd, SHUT_RDWR);                   // the fd itself is closed when the last reference is dropped
  { std::lock_guard<std::mutex> lk(conn_m_); conns_.erase(c->fd); }
  --stats_.active_conns;
}

void Server::accept_ready() {
  for (;;) {
    int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) return;                           // EAGAIN: no more waiting connections (or a real error: try again on the next event)
    if (stats_.active_conns >= cfg_.max_conns) {
      std::string r = http::simple_response(503, "text/plain", "too many connections\n", false, "Retry-After: 1\r\n");
      ::send(fd, r.data(), r.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
      ::close(fd);
      ++stats_.rejected;
      continue;
    }
    timeval rv{cfg_.read_timeout_s, 0}, sv{30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rv, sizeof rv);   // only matters for the blocking reads of an upload
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sv, sizeof sv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    auto c = std::make_shared<Conn>(fd);
    ++stats_.active_conns;
    { std::lock_guard<std::mutex> lk(conn_m_); conns_[fd] = c; }
    rearm(c);
  }
}

void Server::epoll_loop() {
  epoll_event evs[64];
  auto last_sweep = Clock::now();
  while (!stopping_) {
    int n = ::epoll_wait(epfd_, evs, 64, 500);
    if (n < 0) { if (errno == EINTR) continue; break; }
    for (int i = 0; i < n; ++i) {
      int fd = evs[i].data.fd;
      if (fd == wake_fd_) continue;
      if (fd == listen_fd_) { accept_ready(); continue; }
      ConnPtr c;
      { std::lock_guard<std::mutex> lk(conn_m_); auto it = conns_.find(fd); if (it != conns_.end()) c = it->second; }
      if (!c) continue;
      c->armed = false;
      post_task([this, c] { conn_process(c); });
    }
    if (Clock::now() - last_sweep > std::chrono::seconds(1)) {   // close connections that have been idle too long
      last_sweep = Clock::now();
      std::vector<ConnPtr> idle, pings;
      {
        std::lock_guard<std::mutex> lk(conn_m_);
        long long now = (long long)now_ms();
        for (auto& kv : conns_) {
          auto& cc = kv.second;
          if (cc->wsmode.load()) {                    // WebSocket: ping every 20 s (the browser answers by itself); no pong/data for 60 s = dead
            if (cc->armed && now - cc->last_ms > 60000) idle.push_back(cc);
            else if (now - cc->last_ping_ms > 20000) { cc->last_ping_ms = now; pings.push_back(cc); }
          } else if (cc->armed && now - cc->last_ms > 1000LL * cfg_.read_timeout_s) idle.push_back(cc);
        }
      }
      for (auto& c : idle) close_conn(c);
      for (auto& c : pings) if (c->peer) c->peer->send_control(ws::encode(ws::Ping, ""), false);
    }
  }
}

void Server::conn_process(ConnPtr c) {
  struct Guard { ~Guard() { tls_conn_.reset(); } } guard;
  tls_conn_ = c;
  auto is_upload = [](const std::string& b) { return b.rfind("POST /api/videos/upload ", 0) == 0 && b.find("\r\n\r\n") != std::string::npos; };
  char tmp[16384];
  bool eof = false;
  while (!stopping_ && !c->closed) {
    if (c->wsmode.load()) { ws_process(c); return; }   // upgraded earlier: this is WebSocket traffic, not HTTP
    // 1. take whatever has arrived (never blocks)
    for (;;) {
      ssize_t n = ::recv(c->fd, tmp, sizeof tmp, MSG_DONTWAIT);
      if (n > 0) {
        c->buf.append(tmp, (size_t)n);
        if (is_upload(c->buf) || c->buf.size() > cfg_.max_header + cfg_.max_body + 4096) break;   // do not read an upload into memory
        continue;
      }
      if (n == 0) eof = true;
      else if (errno == EINTR) continue;
      else if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
      break;
    }
    // 2. uploads are far bigger than max_body: a dedicated thread streams them straight to disk
    if (is_upload(c->buf)) {
      std::lock_guard<std::mutex> lk(jt_m_);
      job_threads_.emplace_back([this, c] { handle_upload(c->fd, c->buf); close_conn(c); });
      return;
    }
    // 3. parse one request
    http::ParseResult pr = http::parse_request(c->buf, cfg_.max_header, cfg_.max_body);
    if (pr.status == http::ParseStatus::Incomplete) {
      if (eof) close_conn(c); else rearm(c);
      return;
    }
    switch (pr.status) {
      case http::ParseStatus::BadRequest: ++stats_.bad_requests; reply(c->fd, 400, "text/plain", "bad request\n", false); close_conn(c); return;
      case http::ParseStatus::TooLarge: ++stats_.bad_requests; reply(c->fd, 413, "text/plain", "request too large\n", false); close_conn(c); return;
      case http::ParseStatus::MethodNotAllowed: ++stats_.bad_requests; reply(c->fd, 405, "text/plain", "method not allowed\n", false, "Allow: GET, HEAD, POST\r\n"); close_conn(c); return;
      default: break;
    }
    c->buf.erase(0, pr.consumed);
    if (pr.req.path.rfind("/ws/", 0) == 0) {            // WebSocket handshake: on success the connection stays open in WebSocket mode
      if (ws_upgrade(c, pr.req)) { ws_process(c); return; }
      close_conn(c); return;
    }
    bool ka = pr.req.keep_alive();
    tls_async_ = false;
    bool ok = dispatch(c->fd, pr.req, ka);
    if (tls_async_) { tls_async_ = false; return; }   // a chunk request: a worker finishes it and hands the connection back (do not touch `c` now)
    if (!ok || !ka) { close_conn(c); return; }
    // loop: a pipelined request may already be in the buffer
  }
  if (c->closed) return;
  close_conn(c);
}

Server::Ident Server::identify(const http::Request& rq) const {
  Ident id;
  std::string sid = rq.header("x-session");
  if (sid.empty()) sid = rq.cookie("sid");
  id.session = id_ok(sid) ? sid : "";
  auto from_headers = [&] {
    std::string cid = rq.header("x-client-id");
    if (cid.empty()) cid = rq.cookie("cid");
    id.cid = to_int(cid);
    std::string plan = rq.header("x-plan");
    if (plan.empty()) plan = rq.cookie("plan");
    id.tier = (plan == "gold") ? Tier::Gold : Tier::Silver;
  };
  if (!cfg_.auth) { from_headers(); return id; }       // open demo mode: whatever the client claims
  id.role = "none";
  std::string tok = rq.cookie("token");
  if (auto s = sessions_.find(tok)) {                  // signed-in user: identity and plan come from the account, never from the client
    id.cid = s->uid; id.tier = s->plan == "gold" ? Tier::Gold : Tier::Silver; id.role = s->role; id.username = s->username; id.token = tok;
  } else if (!cfg_.load_key.empty() && auth::ct_equal(rq.header("x-load-key"), cfg_.load_key)) {
    id.role = "machine"; from_headers();               // the load tester simulates many clients and says who it is
  }
  return id;
}

bool Server::allow(int fd, const http::Request& rq, bool ka, int level) {
  if (!cfg_.auth) return true;
  Ident id = identify(rq);
  if (id.role == "none") { reply_json(fd, 401, {{"error", "login required"}}, ka); return false; }
  bool ok = level <= 1 || (level == 2 && (id.role == "admin" || id.role == "machine")) || (level >= 3 && id.role == "admin");
  if (!ok) reply_json(fd, 403, {{"error", level >= 3 ? "admin only" : "not allowed"}}, ka);
  return ok;
}

std::string Server::login_cookies(const std::string& token, int max_age, bool secure) const {
  // behind the HTTPS proxy (X-Forwarded-Proto: https) the cookie is also marked Secure: the browser never sends it over plain http
  return "Set-Cookie: token=" + token + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=" + std::to_string(max_age) + (secure ? "; Secure" : "") + "\r\n";
}

bool Server::serve_file(int fd, const std::string& fs_path, bool ka, const std::string& cache_ctl) {
  BytesPtr d = read_file(fs_path);
  if (!d) { ++stats_.not_found; return reply(fd, 404, "text/plain", "not found\n", ka); }
  std::string h = http::build_header(200, http::mime_for(fs_path), d->size(), ka, "Cache-Control: " + cache_ctl + "\r\n");
  return send_all(fd, h.data(), h.size()) && send_all(fd, d->data(), d->size());
}

// HEAD = same headers as GET but no body. Supported for files (pages, playlists, chunks, posters):
// it reports the size without reading the file, and it does not use the scheduler or the cache.
bool Server::dispatch_head(int fd, const http::Request& rq, bool ka) {
  const std::string& p = rq.path;
  auto head_only = [&](int code, const std::string& ct, size_t len, const std::string& extra = "") {
    std::string h = http::build_header(code, ct, len, ka, extra);   // header block only
    return send_all(fd, h.data(), h.size());
  };
  if (p.rfind("/api/", 0) == 0) return head_only(405, "text/plain", 0, "Allow: GET, POST\r\n");
  std::string fs_path;
  if (p.rfind("/hls/", 0) == 0 || p.rfind("/posters/", 0) == 0) fs_path = cfg_.root + "/media" + p;
  else fs_path = cfg_.root + "/web" + (p == "/" ? "/index.html" : p);
  if (!http::is_safe_static_path(p)) { ++stats_.bad_requests; return head_only(400, "text/plain", 0); }
  std::error_code ec;
  if (!fs::is_regular_file(fs_path, ec)) { ++stats_.not_found; return head_only(404, "text/plain", 0); }
  size_t len = (size_t)fs::file_size(fs_path, ec);
  bool is_chunk = p.rfind("/hls/", 0) == 0 && fs_path.size() > 3 && fs_path.compare(fs_path.size() - 3, 3, ".ts") == 0;
  return head_only(200, http::mime_for(fs_path), len, std::string("Cache-Control: ") + (is_chunk ? "no-store" : "no-cache") + "\r\n");
}

bool Server::dispatch(int fd, const http::Request& rq, bool ka) {
  if (rq.method == "HEAD") return dispatch_head(fd, rq, ka);
  const std::string& p = rq.path;
  const bool get = rq.method == "GET", post = rq.method == "POST";

  if (p.rfind("/internal/", 0) == 0) return get ? api_internal_chunk(fd, rq, ka) : reply(fd, 405, "text/plain", "method not allowed\n", ka);
  if (p == "/api/health") return get ? reply_json(fd, 200, {{"ok", true}}, ka) : reply(fd, 405, "text/plain", "method not allowed\n", ka);
  const char* kNo = "method not allowed\n";
  if (p == "/api/login") return post ? api_login(fd, rq, ka) : reply(fd, 405, "text/plain", kNo, ka);
  if (p == "/api/register") return post ? api_register(fd, rq, ka) : reply(fd, 405, "text/plain", kNo, ka);
  if (p == "/api/logout") return post ? api_logout(fd, rq, ka) : reply(fd, 405, "text/plain", kNo, ka);
  if (p == "/api/me") {
    Ident id = identify(rq);
    bool in = cfg_.auth ? (id.role != "none") : id.cid > 0;
    return reply_json(fd, 200, {{"logged_in", in}, {"cid", id.cid}, {"plan", id.tier == Tier::Gold ? "gold" : "silver"},
                                {"role", id.role}, {"username", id.username}, {"auth", cfg_.auth},
                                {"demo_users", cfg_.demo_users}, {"plan_choice", cfg_.plan_choice}}, ka);
  }
  if (p == "/api/users") return get ? api_users(fd, rq, ka) : reply(fd, 405, "text/plain", kNo, ka);
  if (p == "/api/users/plan") return post ? api_user_plan(fd, rq, ka) : reply(fd, 405, "text/plain", kNo, ka);
  if (p == "/api/metrics") { if (!post) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 1) ? api_metrics(fd, rq, ka) : true; }
  if (p == "/api/videos") { if (!get) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 3) ? api_videos(fd, rq, ka) : true; }
  if (p == "/api/videos/delete") return post ? api_video_delete(fd, rq, ka) : reply(fd, 405, "text/plain", kNo, ka);
  if (p == "/api/network") { if (!post) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 3) ? api_network(fd, rq, ka) : true; }
  if (p == "/api/history") {
    if (!get) return reply(fd, 405, "text/plain", kNo, ka);
    if (!allow(fd, rq, ka, 2)) return true;
    json arr = json::array();
    { std::lock_guard<std::mutex> lk(hist_m_); for (auto& j : hist_) arr.push_back(j); }
    return reply_json(fd, 200, arr, ka);
  }
  if (p == "/api/live") { if (!get) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 1) ? api_live(fd, rq, ka) : true; }
  if (p == "/api/live/start") { if (!post) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 3) ? api_live_start(fd, rq, ka) : true; }
  if (p == "/api/live/stop") { if (!post) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 3) ? api_live_stop(fd, rq, ka) : true; }
  if (p == "/api/stats") { if (!get) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 2) ? reply_json(fd, 200, stats_json(), ka) : true; }
  if (p == "/api/titles") {
    if (!get) return reply(fd, 405, "text/plain", kNo, ka);
    if (!allow(fd, rq, ka, 1)) return true;
    return serve_file(fd, cfg_.root + "/media/titles.json", ka, "no-store");
  }
  if (p == "/api/sessions" || p == "/api/session") { if (!get) return reply(fd, 405, "text/plain", kNo, ka); return allow(fd, rq, ka, 1) ? api_client(fd, rq, ka) : true; }
  if (p.rfind("/api/experiments", 0) == 0) return api_experiments(fd, rq, ka);
  if (p.rfind("/api/", 0) == 0) return reply(fd, 404, "text/plain", "not found\n", ka);

  if (!get) return reply(fd, 405, "text/plain", "method not allowed\n", ka);

  // Video data needs a signed-in user (or the load tester); dashboards are admin/user pages: not signed in -> back to the sign-in page.
  if (p.rfind("/hls/", 0) == 0 && !allow(fd, rq, ka, 1)) return true;
  if (cfg_.auth && (p == "/admin.html" || p == "/client.html" || p == "/watch.html" || p == "/live.html" || p == "/golive.html")) {
    Ident me = identify(rq);
    bool ok = (p == "/admin.html" || p == "/golive.html") ? me.role == "admin" : me.role != "none";
    if (!ok) return reply(fd, 302, "text/plain", "sign in first\n", ka, std::string("Location: /?next=") + p + "\r\nCache-Control: no-store\r\n");
  }
  http::SegmentRef ref;
  if (p.rfind("/hls/", 0) == 0 && http::parse_segment_path(p, ref)) return serve_chunk(fd, rq, ref, ka);

  if (p.rfind("/hls/", 0) == 0 || p.rfind("/posters/", 0) == 0) {
    if (!http::is_safe_static_path(p)) { ++stats_.bad_requests; return reply(fd, 400, "text/plain", "bad path\n", ka); }
    return serve_file(fd, cfg_.root + "/media" + p, ka);
  }
  std::string rel = (p == "/") ? "/index.html" : p;
  if (!http::is_safe_static_path(rel)) { ++stats_.bad_requests; return reply(fd, 400, "text/plain", "bad path\n", ka); }
  return serve_file(fd, cfg_.root + "/web" + rel, ka);
}

bool Server::serve_chunk(int fd, const http::Request& rq, const http::SegmentRef& ref, bool ka) {
  Ident id = identify(rq);
  Job job;
  job.tier = id.tier;
  job.client_id = id.cid;
  job.fd = fd;
  job.session = id.session;
  job.path = rq.path;
  job.rendition = ref.rendition;
  job.seg = ref.seg;
  job.keep_alive = ka;
  auto c = std::static_pointer_cast<Conn>(tls_conn_);
  job.cb = [this, c, ka](bool ok) {                    // called by the worker when the response was sent
    if (!ok || !ka || stopping_) close_conn(c);
    else post_task([this, c] { conn_process(c); });    // next request on this connection (maybe already buffered)
  };
  auto jp = std::make_shared<Job>(std::move(job));
  auto go = [this, jp] {
    if (sched_.submit(std::move(*jp))) return;
    ++stats_.rejected;
    bool ok = reply(jp->fd, 503, "application/json", "{\"error\":\"server busy\"}", jp->keep_alive, "Retry-After: 1\r\n");
    jp->cb(ok);
  };
  tls_async_ = true;                                   // the connection now belongs to the job
  if (cfg_.rtt_ms > 0) {   // emulate the network round trip BEFORE the request reaches the scheduler (a timer, not a blocked thread)
    thread_local std::mt19937 rng{std::random_device{}()};
    int j = cfg_.rtt_jitter_ms > 0 ? (int)(rng() % (2 * cfg_.rtt_jitter_ms + 1)) - cfg_.rtt_jitter_ms : 0;
    timer_after(std::max(1, cfg_.rtt_ms + j), go);
  } else go();
  return true;
}

// Packet loss model: a slice is ~n/1460 packets; if any is lost, TCP waits one retransmission timeout and the lost packet is sent
// again (it uses link bandwidth a second time). Throughput therefore falls as loss grows - like real TCP. Used by VOD chunks and live.
void Server::emulate_loss(size_t n, bool gold) {
  if (cfg_.loss_pct <= 0) return;
  thread_local std::mt19937 rng{std::random_device{}()};
  size_t pkts = (n + 1459) / 1460;
  double p_any = 1.0 - std::pow(1.0 - cfg_.loss_pct / 100.0, (double)pkts);
  if (std::uniform_real_distribution<double>(0.0, 1.0)(rng) < p_any) {
    ++stats_.loss_events;
    std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.loss_rto_ms));
    bucket_.consume(1460, gold);
  }
}

bool Server::send_chunk(const Job& job, const Bytes& data, const char* xcache) {
  std::string hdr = http::build_header(200, "video/mp2t", data.size(), job.keep_alive,
                                       std::string("X-Cache: ") + xcache + "\r\nCache-Control: no-store\r\n");
  if (!send_all(job.fd, hdr.data(), hdr.size())) return false;
  const size_t kSlice = 16384;
  // In fifo mode there is no priority at all, so Gold gets no bandwidth share either (fair baseline).
  bool gold = job.tier == Tier::Gold && sched_.policy() == Policy::GoldSilver;
  for (size_t off = 0; off < data.size(); off += kSlice) {
    size_t n = std::min(kSlice, data.size() - off);
    bucket_.consume(n, gold);  // E2: link speed follows the bandwidth trace
    emulate_loss(n, gold);
    if (!send_all(job.fd, data.data() + off, n)) return false;
  }
  return true;
}

// Ask the owner pod for a chunk. Returns null when we should read our own disk instead (we are the owner, the breaker is open,
// the owner timed out / failed, or it has no such file). owner_hit = the owner had it in RAM (false: it had to read its disk).
BytesPtr Server::peer_fetch(const std::string& path, bool& owner_hit) {
  int o = ring_->owner(path);
  if (o < 0 || o == self_idx_) return nullptr;
  if (!breakers_[o]->allow()) { ++stats_.peer_skipped; return nullptr; }
  peer::FetchResult r = peer::http_get(peer_host_[o], peer_port_[o], "/internal" + path, cfg_.peer_secret, cfg_.peer_timeout_ms);
  if (r.status == 200) {
    breakers_[o]->ok();
    owner_hit = r.xcache == "HIT";
    if (owner_hit) ++stats_.peer_hits; else ++stats_.peer_disk;
    return std::make_shared<Bytes>(std::move(r.body));
  }
  if (r.status == 404) { breakers_[o]->ok(); return nullptr; }   // the owner is healthy, it just has no such file
  ++stats_.peer_errors;                                         // timeout, refused, wrong key, garbage: count it, maybe open the breaker
  breakers_[o]->fail();
  return nullptr;
}

// Pod-to-pod endpoint. It answers ONLY from this pod's own cache/disk and never asks another pod, so requests cannot loop.
bool Server::api_internal_chunk(int fd, const http::Request& rq, bool ka) {
  if (!ring_) return reply(fd, 404, "text/plain", "not found\n", ka);
  if (!auth::ct_equal(rq.header("x-peer-key"), cfg_.peer_secret)) return reply(fd, 403, "text/plain", "forbidden\n", ka);
  std::string p = rq.path.substr(9);   // strip "/internal"
  http::SegmentRef ref;
  if (!http::parse_segment_path(p, ref)) return reply(fd, 400, "text/plain", "bad path\n", ka);
  BytesPtr d = cache_.get(p);
  bool hit = d != nullptr;
  if (!d) {
    d = read_file(cfg_.root + "/media" + p);
    ++stats_.disk_reads;
    if (d) cache_.put(p, d);
  }
  if (!d) return reply(fd, 404, "text/plain", "not found\n", ka);
  ++stats_.peer_served;
  std::string h = http::build_header(200, "video/mp2t", d->size(), ka, std::string("X-Cache: ") + (hit ? "HIT" : "MISS") + "\r\n");
  return send_all(fd, h.data(), h.size()) && send_all(fd, d->data(), d->size());
}

void Server::worker_loop() {
  while (auto job = sched_.next()) {
    if (job->run) {                              // a live send slice, not a chunk request
      ++stats_.busy_workers;
      double w = ms_between(job->enq, Clock::now());
      if (job->tier == Tier::Gold) { ++stats_.live_slices_gold; stats_.live_wait_gold.fetch_add(w); }
      else { ++stats_.live_slices_silver; stats_.live_wait_silver.fetch_add(w); }
      job->run();
      --stats_.busy_workers;
      continue;
    }
    ++stats_.busy_workers;
    double start_ms = now_ms();
    double queued_ms = ms_between(job->enq, Clock::now());
    BytesPtr data = cache_.get(job->path);
    bool hit = data != nullptr;                 // "hit" = found in RAM somewhere in the cluster (this pod or the owner pod)
    const char* xcache = hit ? "HIT" : "MISS";
    int status = 200;
    bool ok;
    long long bytes = 0;
    if (!data && ring_) {                       // peer cache: ask the pod that owns this chunk before touching the disk
      bool owner_hit = false;
      data = peer_fetch(job->path, owner_hit);
      if (data) {
        hit = owner_hit; xcache = owner_hit ? "PEER-HIT" : "PEER-MISS";
        if (cfg_.peer_keep_local) cache_.put(job->path, data);
      }
    }
    if (!data) {
      data = read_file(cfg_.root + "/media" + job->path);
      ++stats_.disk_reads;
      if (data) cache_.put(job->path, data);
    }
    if (!data) {
      status = 404;
      ++stats_.not_found;
      std::string r = http::simple_response(404, "text/plain", "not found\n", job->keep_alive);
      ok = send_all(job->fd, r.data(), r.size());
    } else {
      ok = send_chunk(*job, *data, xcache);
      bytes = (long long)data->size();
    }
    double end_ms = now_ms();
    stats_.add_wait(job->tier, queued_ms);
    if (job->tier == Tier::Gold) ++stats_.served_gold; else ++stats_.served_silver;
    ReqRow row;
    row.experiment_id = cur_exp_;
    row.session = job->session;
    row.client = job->client_id;
    row.tier = job->tier == Tier::Gold ? "gold" : "silver";
    row.rendition = job->rendition;
    row.seg = job->seg;
    row.queued_ms = queued_ms;
    row.start_ms = start_ms;
    row.end_ms = end_ms;
    row.cache_hit = hit ? 1 : 0;
    row.bytes = bytes;
    row.status = status;
    db_.push(std::move(row));
    --stats_.busy_workers;
    if (job->cb) job->cb(ok); else job->done.set_value(ok);
  }
}

bool Server::api_login(int fd, const http::Request& rq, bool ka) {
  json j = json::parse(rq.body, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return reply_json(fd, 400, {{"error", "bad json"}}, ka);
  if (cfg_.auth) {   // real login: username + password
    std::string user, pass;
    try { user = j.value("username", ""); pass = j.value("password", ""); } catch (const json::exception&) { return reply_json(fd, 400, {{"error", "bad json"}}, ka); }
    if (!auth::username_ok(user) || pass.empty() || pass.size() > 128) return reply_json(fd, 401, {{"error", "wrong username or password"}}, ka);
    if (throttle_.blocked(user)) return reply_json(fd, 429, {{"error", "too many failed attempts, try again in a minute"}}, ka, "Retry-After: 60\r\n");
    auth::User u;
    bool found = db_.user_get(user, u);
    // Always hash, even for an unknown user, so the response time does not reveal which usernames exist.
    std::string salt = found ? auth::from_hex(u.salt_hex) : std::string("0123456789abcdef");
    std::string h = auth::pbkdf2_hex(pass, salt, found ? u.iterations : cfg_.pbkdf2_iters);
    if (!found || !auth::ct_equal(h, u.hash_hex)) { throttle_.fail(user); return reply_json(fd, 401, {{"error", "wrong username or password"}}, ka); }
    throttle_.ok(user);
    std::string tok = sessions_.create(u);
    return reply_json(fd, 200, {{"cid", u.id}, {"username", u.username}, {"plan", u.plan}, {"role", u.role}}, ka, login_cookies(tok, sessions_.ttl_s(), rq.header("x-forwarded-proto") == "https"));
  }
  // open demo mode (no passwords): name + plan, as before
  std::string plan, name;
  try {
    plan = j.value("plan", "silver");
    name = j.value("name", "viewer");
  } catch (const json::exception&) { return reply_json(fd, 400, {{"error", "bad json"}}, ka); }
  if (plan != "gold" && plan != "silver") return reply_json(fd, 400, {{"error", "plan must be gold or silver"}}, ka);
  if (name.empty() || name.size() > 40) return reply_json(fd, 400, {{"error", "bad name"}}, ka);
  int cid = next_cid_++;
  std::string cookies = "Set-Cookie: plan=" + plan + "; Path=/; SameSite=Lax\r\n" +
                        "Set-Cookie: cid=" + std::to_string(cid) + "; Path=/; SameSite=Lax\r\n";
  return reply_json(fd, 200, {{"cid", cid}, {"plan", plan}, {"name", name}}, ka, cookies);
}

bool Server::api_register(int fd, const http::Request& rq, bool ka) {
  if (!cfg_.auth) return reply_json(fd, 400, {{"error", "accounts are off (server started with --no-auth)"}}, ka);
  json j = json::parse(rq.body, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return reply_json(fd, 400, {{"error", "bad json"}}, ka);
  std::string user, pass;
  try { user = j.value("username", ""); pass = j.value("password", ""); } catch (const json::exception&) { return reply_json(fd, 400, {{"error", "bad json"}}, ka); }
  if (!auth::username_ok(user)) return reply_json(fd, 400, {{"error", "username: 3-32 letters, digits, . _ -"}}, ka);
  if (!auth::password_ok(pass)) return reply_json(fd, 400, {{"error", "password must be 8-128 characters"}}, ka);
  auth::User u; u.username = user; u.role = "viewer"; u.plan = "silver"; u.iterations = cfg_.pbkdf2_iters;   // new accounts are Basic; an admin can upgrade them
  if (cfg_.plan_choice && j.contains("plan") && j["plan"].is_string() && (j["plan"] == "gold" || j["plan"] == "silver")) u.plan = j["plan"].get<std::string>();   // demo mode only
  std::string salt = auth::random_bytes(16);
  u.salt_hex = auth::to_hex((const uint8_t*)salt.data(), salt.size());
  u.hash_hex = auth::pbkdf2_hex(pass, salt, u.iterations);
  u.id = db_.user_create(u);
  if (u.id == 0) return reply_json(fd, 409, {{"error", "that username is taken"}}, ka);
  std::string tok = sessions_.create(u);
  return reply_json(fd, 200, {{"cid", u.id}, {"username", u.username}, {"plan", u.plan}, {"role", u.role}}, ka, login_cookies(tok, sessions_.ttl_s(), rq.header("x-forwarded-proto") == "https"));
}

bool Server::api_logout(int fd, const http::Request& rq, bool ka) {
  Ident id = identify(rq);
  if (!id.token.empty()) sessions_.remove(id.token);
  return reply_json(fd, 200, {{"ok", true}}, ka, login_cookies("", 0, rq.header("x-forwarded-proto") == "https"));
}

bool Server::api_users(int fd, const http::Request& rq, bool ka) {
  if (!allow(fd, rq, ka, 3)) return true;
  return reply(fd, 200, "application/json", db_.users_json(), ka, "Cache-Control: no-store\r\n");
}

bool Server::api_user_plan(int fd, const http::Request& rq, bool ka) {
  if (!allow(fd, rq, ka, 3)) return true;
  json j = json::parse(rq.body, nullptr, false);
  if (j.is_discarded() || !j.is_object() || !j.contains("username") || !j["username"].is_string() || !j.contains("plan") || !j["plan"].is_string())
    return reply_json(fd, 400, {{"error", "send {\"username\": \"..\", \"plan\": \"gold|silver\"}"}}, ka);
  std::string user = j["username"].get<std::string>(), plan = j["plan"].get<std::string>();
  if (plan != "gold" && plan != "silver") return reply_json(fd, 400, {{"error", "plan must be gold or silver"}}, ka);
  int uid = 0;
  if (!db_.user_set_plan(user, plan, &uid)) return reply_json(fd, 404, {{"error", "no such user"}}, ka);
  if (uid) sessions_.set_plan(uid, plan);   // takes effect for the user's open sessions at once
  return reply_json(fd, 200, {{"username", user}, {"plan", plan}}, ka);
}

bool Server::api_metrics(int fd, const http::Request& rq, bool ka) {
  json j = json::parse(rq.body, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return reply_json(fd, 400, {{"error", "bad json"}}, ka);
  try {
    int client = j.value("client_id", 0);
    std::string sid = j.value("session_id", "");
    std::string plan = j.value("plan", "silver");
    if (cfg_.auth) {   // a signed-in viewer can only report as themselves (the load tester may report for its simulated clients)
      Ident me = identify(rq);
      if (me.role == "viewer" || me.role == "admin") { client = me.cid; plan = me.tier == Tier::Gold ? "gold" : "silver"; }
    }
    std::string video = j.value("video", "");
    int exp = j.value("experiment_id", 0);
    if (exp <= 0) exp = cur_exp_;
    if (!id_ok(sid)) return reply_json(fd, 400, {{"error", "bad session_id"}}, ka);
    if (video.size() > 40) return reply_json(fd, 400, {{"error", "bad video"}}, ka);
    json events = j.value("events", json::array());
    if (!events.is_array() || events.size() > 2000) return reply_json(fd, 400, {{"error", "bad events"}}, ka);
    std::vector<Row> rows;
    for (const auto& ev : events) {
      EventRow r;
      r.type = ev.value("type", "");
      if (r.type != "seg" && r.type != "stall" && r.type != "switch" && r.type != "start")
        return reply_json(fd, 400, {{"error", "bad event type"}}, ka);
      r.session = sid; r.client = client; r.experiment_id = exp;
      r.t = ev.value("t", 0.0);
      r.seg = (ev.contains("seg") && ev["seg"].is_number_integer()) ? ev["seg"].get<int>() : -1;
      r.cache_hit = (ev.contains("cache") && ev["cache"].is_string() && ev["cache"].get<std::string>() == "HIT") ? 1 : 0;   // loadgen and the browser send "HIT" / "MISS" / "-"
      r.level = ev.value("level", ev.value("to", 0));
      r.kbps = ev.value("kbps", 0.0);
      r.buffer_s = ev.value("buffer_s", 0.0);
      r.value = r.type == "seg" ? ev.value("dl_ms", 0.0) : r.type == "stall" ? ev.value("dur_ms", 0.0) : ev.value("from", 0.0);
      if (r.level < 0 || r.level > 9 || r.kbps < 0 || r.kbps > 1e7 || r.seg < -1 || r.seg > 100000 || r.buffer_s < 0 || r.buffer_s > 600)
        return reply_json(fd, 400, {{"error", "value out of range"}}, ka);
      rows.push_back(std::move(r));
    }
    if (j.contains("summary") && j["summary"].is_object()) {
      const json& s = j["summary"];
      SessionRow r;
      r.session = sid; r.client = client; r.tier = plan == "gold" ? "gold" : "silver"; r.video = video;
      r.experiment_id = exp;
      r.qoe = s.value("qoe", 0.0); r.avg_kbps = s.value("avg_kbps", 0.0); r.rebuf_s = s.value("rebuf_s", 0.0);
      r.rebuf_ratio = s.value("rebuf_ratio", 0.0); r.startup_ms = s.value("startup_ms", 0.0);
      r.switches = s.value("switches", 0); r.segments = s.value("segments", 0);
      rows.push_back(std::move(r));
    }
    size_t n = rows.size();
    for (auto& r : rows) db_.push(std::move(r));
    return reply_json(fd, 200, {{"ok", true}, {"rows", n}}, ka);
  } catch (const json::exception&) {
    return reply_json(fd, 400, {{"error", "bad json fields"}}, ka);
  }
}

bool Server::api_experiments(int fd, const http::Request& rq, bool ka) {
  if (!allow(fd, rq, ka, rq.method == "GET" ? 3 : 2)) return true;
  if (rq.path == "/api/experiments" && rq.method == "GET") {
    db_.flush();
    return reply(fd, 200, "application/json", db_.experiments_json(), ka, "Cache-Control: no-store\r\n");
  }
  if (rq.path == "/api/experiments" && rq.method == "POST") {
    json j = json::parse(rq.body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return reply_json(fd, 400, {{"error", "bad json"}}, ka);
    try {
      int id = db_.begin_experiment(j.value("abr", ""), j.value("policy", cfg_.policy), j.value("n_clients", 0),
                                    j.value("trace", cfg_.trace), j.value("seed", 0));
      cur_exp_ = id;
      return reply_json(fd, 200, {{"id", id}}, ka);
    } catch (const json::exception&) { return reply_json(fd, 400, {{"error", "bad json fields"}}, ka); }
  }
  if (rq.path == "/api/experiments/end" && rq.method == "POST") {
    db_.flush();
    int id = cur_exp_.exchange(0);
    db_.end_experiment(id);
    return reply_json(fd, 200, {{"ended", id}}, ka);
  }
  return reply(fd, 404, "text/plain", "not found\n", ka);
}

// Network condition simulator: POST {"profile": "unlimited" | "4g" | "3g" | "poor3g" | "edge"} sets the shared link
// speed (the same TokenBucket the bandwidth trace drives). A running trace is stopped, otherwise it would
// overwrite the chosen speed a moment later. The current speed is always visible as "trace_kbps" in /api/stats.
bool Server::api_network(int fd, const http::Request& rq, bool ka) {
  static const std::map<std::string, double> kProfiles = {
      {"unlimited", 0}, {"4g", 8000}, {"3g", 2000}, {"poor3g", 700}, {"edge", 250}};
  json j = json::parse(rq.body, nullptr, false);
  if (j.is_discarded() || !j.is_object() || !j.contains("profile") || !j["profile"].is_string())
    return reply_json(fd, 400, {{"error", "send {\"profile\": \"unlimited|4g|3g|poor3g|edge\"}"}}, ka);
  auto it = kProfiles.find(j["profile"].get<std::string>());
  if (it == kProfiles.end()) return reply_json(fd, 400, {{"error", "unknown profile"}}, ka);
  if (trace_) trace_->stop();
  bucket_.set_rate_kbps(it->second);
  return reply_json(fd, 200, {{"profile", it->first}, {"kbps", it->second}}, ka);
}

// Client dashboard data. /api/sessions?client_id=N : the viewer's recent sessions (N defaults to the cid cookie).
//                        /api/session?id=SESSION   : the timeline of one session (chunks, stalls, quality switches).
// With login on (default) a viewer sees only their own sessions; admins and the load tester see all. With --no-auth anybody can.
bool Server::api_client(int fd, const http::Request& rq, bool ka) {
  db_.flush_for(800);   // include rows that are still waiting in the queue, but never wait long
  Ident me = identify(rq);
  const bool sees_all = !cfg_.auth || me.role == "admin" || me.role == "machine";   // a normal viewer sees only their own sessions
  if (rq.path == "/api/sessions") {
    std::string q = rq.query_param("client_id");
    int cid = q.empty() ? me.cid : to_int(q, -1);
    if (cid < 0) return reply_json(fd, 400, {{"error", "bad client_id"}}, ka);
    if (!sees_all && cid != me.cid) return reply_json(fd, 403, {{"error", "you can only see your own sessions"}}, ka);
    json out = {{"client_id", cid}, {"sessions", json::parse(db_.sessions_json(cid), nullptr, false)}};
    if (out["sessions"].is_discarded()) out["sessions"] = json::array();
    return reply_json(fd, 200, out, ka);
  }
  std::string sid = rq.query_param("id");
  if (!id_ok(sid)) return reply_json(fd, 400, {{"error", "bad session id"}}, ka);
  if (!sees_all && db_.session_client(sid) != me.cid) return reply_json(fd, 403, {{"error", "you can only see your own sessions"}}, ka);
  return reply(fd, 200, "application/json", db_.session_events_json(sid), ka, "Cache-Control: no-store\r\n");
}

json Server::stats_json() {
  auto avg = [](double s, uint64_t n) { return n ? s / (double)n : 0.0; };
  uint64_t h = cache_.hits(), m = cache_.misses();
  return {
      {"uptime_s", secs(Clock::now() - t_start_)},
      {"peer", {{"enabled", ring_ != nullptr}, {"pods", (int)cfg_.peers.size()}, {"self", cfg_.self},
                {"hits", stats_.peer_hits.load()}, {"disk", stats_.peer_disk.load()}, {"errors", stats_.peer_errors.load()},
                {"skipped", stats_.peer_skipped.load()}, {"served", stats_.peer_served.load()}}},
      {"disk_reads", stats_.disk_reads.load()},
      {"policy", cfg_.policy},
      {"rtt_ms", cfg_.rtt_ms},
      {"loss_pct", cfg_.loss_pct},
      {"loss_events", stats_.loss_events.load()},
      {"workers", cfg_.workers},
      {"busy_workers", stats_.busy_workers.load()},
      {"queue", {{"gold", sched_.gold_size()}, {"silver", sched_.silver_size()}, {"max", cfg_.max_pending}}},
      {"active_conns", stats_.active_conns.load()},
      {"served", {{"gold", stats_.served_gold.load()}, {"silver", stats_.served_silver.load()}}},
      {"rejected", stats_.rejected.load()},
      {"bad_requests", stats_.bad_requests.load()},
      {"not_found", stats_.not_found.load()},
      {"wait_ms", {{"gold", avg(stats_.wait_sum_gold, stats_.wait_n_gold)}, {"silver", avg(stats_.wait_sum_silver, stats_.wait_n_silver)}}},   // since server start
      {"wait_sum_ms", {{"gold", stats_.wait_sum_gold.load()}, {"silver", stats_.wait_sum_silver.load()}}},   // the dashboard turns these into a recent average
      {"wait_n", {{"gold", stats_.wait_n_gold.load()}, {"silver", stats_.wait_n_silver.load()}}},
      {"queue_age_ms", {{"gold", sched_.gold_oldest_ms()}, {"silver", sched_.silver_oldest_ms()}}},
      {"cache", {{"policy", cfg_.cache_policy}, {"evictions", cache_.evictions()}, {"hits", h}, {"misses", m}, {"hit_ratio", (h + m) ? (double)h / (double)(h + m) : 0.0},
                 {"bytes", cache_.bytes()}, {"capacity", cache_.capacity()}, {"items", cache_.items()},
                 {"ghost_hits", cache_.ghost_hits()}, {"arc_p_share", cfg_.cache_policy == "arc" ? cache_.arc_p_share() : 0.0}}},
      {"trace_kbps", bucket_.rate_kbps()},
      {"experiment", cur_exp_.load()},
      {"live", {{"enabled", live_ok_}, {"viewers", live_ok_ ? hub_.total_viewers() : 0}, {"dropped", stats_.live_dropped.load()},
                {"slices", {{"gold", stats_.live_slices_gold.load()}, {"silver", stats_.live_slices_silver.load()}}},
                {"avg_wait_ms", {{"gold", stats_.live_slices_gold ? stats_.live_wait_gold.load() / (double)stats_.live_slices_gold.load() : 0.0},
                                 {"silver", stats_.live_slices_silver ? stats_.live_wait_silver.load() / (double)stats_.live_slices_silver.load() : 0.0}}},
                {"deferred", stats_.live_deferred.load()}}},
      {"db", {{"written", db_.written()}, {"dropped", db_.dropped()}, {"failed", db_.failed()}}},
  };
}
