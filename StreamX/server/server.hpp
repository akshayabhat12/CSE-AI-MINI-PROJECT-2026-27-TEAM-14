// The streaming server: TCP listener (E2), scheduler/workers/cache (E1), metrics writer (E4).
#pragma once
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <string>
#include <thread>
#include <vector>

#include "db.hpp"
#include "http.hpp"
#include "live.hpp"
#include "lru_cache.hpp"
#include "nlohmann/json.hpp"
#include "peer.hpp"
#include "auth.hpp"
#include "scheduler.hpp"
#include "stats.hpp"
#include "token_bucket.hpp"
#include "trace.hpp"
#include "ws.hpp"

struct Config {
  int port = 8080;
  int workers = 8;
  int max_pending = 64;
  int max_conns = 4096;               // open connections (cheap now: they are not threads)
  int handlers = 8;                   // threads that parse requests and run the quick API handlers
  std::string policy = "goldsilver";  // goldsilver | fifo
  int aging_ms = 2000;
  int gold_streak = 3;
  size_t cache_mb = 64;
  // ---- accounts and login (see auth.hpp). auth=false keeps the old open demo mode (used by most unit tests).
  bool auth = false;
  std::string load_key;               // secret for the load tester / scripts (header X-Load-Key); empty = machine access off
  std::string admin_password;         // password of the built-in "admin" account; empty = a random one is generated and printed
  bool demo_users = false;            // create accounts gold_demo / silver_demo (password demo1234) and show quick sign-in buttons
  bool plan_choice = true;            // let people pick Basic/Premium when they create an account (demo setting: anyone can pick Gold; turn off with --no-plan-choice)
  int pbkdf2_iters = 100000;          // password hashing cost
  double loss_pct = 0;                // emulated packet loss in percent (each lost packet = retransmission timeout + resent bytes)
  int loss_rto_ms = 200;              // how long TCP waits before resending a lost packet
  int rtt_ms = 0;                     // emulated network round-trip delay added to every chunk request (0 = off)
  int rtt_jitter_ms = 0;              // +/- random jitter on top of rtt_ms
  std::string cache_policy = "lru";   // lru | lfu | arc
  std::string root = ".";             // project root (contains web/ and media/)
  std::string db = "streamx.db";
  std::string trace;                  // CSV file; empty = unlimited speed
  bool trace_loop = false;
  int read_timeout_s = 10;
  size_t max_header = 8192;
  size_t max_body = 65536;
  // Video library (upload + ffmpeg encoding)
  std::string admin_token;            // if set, uploads/deletes need header X-Admin-Token; if empty only localhost may do it
  size_t max_upload_mb = 4096;        // largest accepted upload
  std::string encode_script;          // default: <root>/tools/encode.sh
  // ---- peer cache (see peer.hpp). Empty `peers` = off (single server, exactly the old behaviour).
  std::vector<std::string> peers;     // "host:port" of EVERY pod, including this one (same list, same names on all pods)
  std::string self;                   // this pod's entry in `peers`
  std::string peer_secret;            // shared secret for /internal/ (header X-Peer-Key); required when peers are set
  int peer_timeout_ms = 250;          // deadline for one peer fetch; after that we read our own disk
  bool peer_keep_local = false;       // also keep chunks fetched from the owner in OUR cache (faster repeats, but N copies)
  // ---- live streaming over WebSocket (see live.hpp). TLS (wss://) is done by the reverse proxy in front of this server.
  bool live = true;                   // --no-live turns the whole feature off
  int live_max_channels = 4;          // simultaneous live channels (one ffmpeg each)
  int live_max_viewers = 500;         // viewers per channel
  bool live_allow_private_urls = false; // let a "link" channel read from loopback/LAN addresses (tests only)
  std::string ytdlp = "yt-dlp";      // used to turn a YouTube page address into the stream address
  int live_silver_max_level = 1;      // highest ladder rung a Basic (Silver) viewer may use: 0 = 240p, 1 = 480p; Premium (Gold) gets 720p
  size_t live_queue_silver_kb = 2048; // how much a Basic (Silver) viewer may fall behind before it is skipped forward to the next keyframe
  size_t live_queue_gold_kb = 4096;   // Premium (Gold) viewers get a deeper queue: they are skipped later
};

// One upload and the ffmpeg run that turns it into HLS. Shown on the Server Dashboard.
struct VideoJob {
  int job = 0;
  std::string id, title, genre, description, src;
  std::string state = "queued";       // queued | encoding | done | failed
  std::string stage = "Waiting for the encoder";
  double percent = 0, duration_s = 0;
  std::string message;
  long long started_ms = 0;
};

class Server {
 public:
  explicit Server(Config cfg);
  ~Server();
  bool start(std::string& err);
  void stop();
  int port() const { return port_; }
  Stats& stats() { return stats_; }
  LruCache& cache() { return cache_; }
  DbWriter& db() { return db_; }
  Scheduler& sched() { return sched_; }

 private:
  struct Ident { int cid = 0; Tier tier = Tier::Silver; std::string session; std::string role = "admin"; std::string username; std::string token; };   // role: none | viewer | admin | machine

  struct WsPeer;
  // ---- event-driven connection handling: ONE epoll thread watches all sockets, a small pool of handler threads parses
  // requests, and chunk responses are sent by the worker pool, which then hands the connection back (no thread per connection).
  struct Conn {
    explicit Conn(int f) : fd(f) {}
    ~Conn() { ::close(fd); }              // the fd is closed only when the last holder lets go (no fd-reuse races)
    int fd;
    std::string buf;                      // received bytes not parsed yet; only the current handler touches it
    std::atomic<bool> closed{false}, armed{false};
    std::atomic<long long> last_ms{0};    // last activity (for the idle timeout)
    // WebSocket mode (after a successful Upgrade). Only the handler that owns the connection touches `parser`.
    std::atomic<int> wsmode{0};           // 0 = plain HTTP, 1 = live viewer, 2 = broadcaster (ingest)
    ws::Parser parser;
    std::shared_ptr<WsPeer> peer;         // outgoing queue
    std::string ws_channel;               // live channel this socket watches / feeds
    std::function<void()> on_close;       // runs once from close_conn (unsubscribe / detach broadcaster)
    std::atomic<long long> last_ping_ms{0};
    long long ws_win_start = 0; int ws_win_count = 0;   // handler only: viewer control messages per 10 s
  };
  using ConnPtr = std::shared_ptr<Conn>;

  // The send side of one WebSocket. Anybody may push() (the live hub's thread, a handler answering a ping); the bytes are written
  // by ws_drain() with non-blocking sends, so a slow viewer never blocks the hub or a handler. The queue is bounded: a viewer that
  // cannot keep up has its queued fragments dropped and resumes at the next keyframe (`skipping`). A new viewer starts in `skipping`
  // too, so it never decodes from the middle of a GOP.
  struct WsPeer : live::Subscriber, std::enable_shared_from_this<WsPeer> {
    Server* srv = nullptr;
    std::weak_ptr<Conn> conn;
    size_t limit = 0;                     // max queued bytes
    Tier tier = Tier::Silver;             // decides which scheduler queue its send slices wait in
    std::mutex m;
    std::deque<live::MsgPtr> q;
    size_t off = 0, qbytes = 0;           // bytes of q.front() already sent; total queued bytes
    bool scheduled = false, skipping = true, closing = false;
    std::atomic<uint64_t> dropped{0}, sent{0};
    void push(const live::MsgPtr& msg) override;
    void finish(const std::string& reason) override;
    void send_control(std::string frame, bool close_after);
    void kick();                          // make sure a drain task is queued (call with `scheduled` just set to true)
  };
  void epoll_loop();
  void accept_ready();
  void conn_process(ConnPtr c);           // runs on a handler thread when data arrived
  void rearm(const ConnPtr& c);
  void close_conn(const ConnPtr& c);
  void post_task(std::function<void()> fn);
  void handler_loop();
  void timer_after(int ms, std::function<void()> fn);
  void timer_loop();
  void worker_loop();
  bool dispatch(int fd, const http::Request& rq, bool ka);
  bool dispatch_head(int fd, const http::Request& rq, bool ka);   // HEAD: headers only, no body
  bool serve_chunk(int fd, const http::Request& rq, const http::SegmentRef& ref, bool ka);
  bool serve_file(int fd, const std::string& fs_path, bool ka, const std::string& cache_ctl = "no-cache");
  bool send_chunk(const Job& job, const Bytes& data, const char* xcache);
  BytesPtr peer_fetch(const std::string& path, bool& owner_hit);
  bool api_internal_chunk(int fd, const http::Request& rq, bool ka);   // pod-to-pod: GET /internal/hls/... (needs X-Peer-Key)
  bool reply(int fd, int code, const std::string& ctype, const std::string& body, bool ka, const std::string& extra = "");
  bool reply_json(int fd, int code, const nlohmann::json& j, bool ka, const std::string& extra = "");
  bool api_login(int fd, const http::Request& rq, bool ka);
  bool api_register(int fd, const http::Request& rq, bool ka);
  bool api_logout(int fd, const http::Request& rq, bool ka);
  bool api_users(int fd, const http::Request& rq, bool ka);       // GET list (admin)
  bool api_user_plan(int fd, const http::Request& rq, bool ka);   // POST {username, plan} (admin)
  // level 1 = any signed-in user or the load tester, 2 = admin or load tester, 3 = admin only. Replies 401/403 itself.
  bool allow(int fd, const http::Request& rq, bool ka, int level);
  std::string login_cookies(const std::string& token, int max_age, bool secure = false) const;
  // ---- live streaming (server/live_server.cpp)
  bool ws_upgrade(const ConnPtr& c, const http::Request& rq);        // true = the request was answered (101 or an error status)
  void ws_process(ConnPtr c);                                        // handler thread: frames arrived on a WebSocket
  void ws_submit(const ConnPtr& c, const std::shared_ptr<WsPeer>& p);   // queue one send slice in the Gold/Silver scheduler
  void ws_drain(const ConnPtr& c, const std::shared_ptr<WsPeer>& p);    // runs on a WORKER: token bucket, then a few non-blocking sends
  void emulate_loss(size_t n, bool gold);
  bool api_live(int fd, const http::Request& rq, bool ka);           // GET: channels
  bool api_live_start(int fd, const http::Request& rq, bool ka);     // POST {id,title,source} (admin)
  bool api_live_stop(int fd, const http::Request& rq, bool ka);      // POST {id} (admin)
  bool api_metrics(int fd, const http::Request& rq, bool ka);
  bool api_experiments(int fd, const http::Request& rq, bool ka);
  bool api_client(int fd, const http::Request& rq, bool ka);   // client dashboard data
  bool api_network(int fd, const http::Request& rq, bool ka);  // network condition simulator
  // ---- video library (server/videos.cpp)
  void handle_upload(int fd, std::string& buf);
  bool api_videos(int fd, const http::Request& rq, bool ka);          // GET: videos, jobs, settings
  bool api_video_delete(int fd, const http::Request& rq, bool ka);    // POST {"id": "..."}
  bool admin_ok(int fd, const http::Request& rq, bool ka);            // replies 403 itself when not allowed
  std::string admin_error(int fd, const http::Request& rq) const;     // "" = allowed
  void run_job(int job_id);
  void job_update(int job_id, const std::function<void(VideoJob&)>& f);
  bool titles_add(const nlohmann::json& entry);
  bool titles_remove(const std::string& id);
  std::string unique_video_id(const std::string& wanted);
  nlohmann::json stats_json();
  Ident identify(const http::Request& rq) const;

  Config cfg_;
  Stats stats_;
  Scheduler sched_;
  auth::SessionStore sessions_;
  auth::LoginThrottle throttle_;
  LruCache cache_;
  std::unique_ptr<peer::Ring> ring_;                 // null = peer cache off
  std::vector<std::string> peer_host_;               // parsed from cfg_.peers
  std::vector<int> peer_port_;
  std::vector<std::unique_ptr<peer::Breaker>> breakers_;
  int self_idx_ = -1;
  TokenBucket bucket_;
  DbWriter db_;
  live::Hub hub_;
  bool live_ok_ = false;                             // live feature on AND ffmpeg present
  std::unique_ptr<TraceThread> trace_;
  std::vector<std::thread> workers_;
  std::thread epoll_th_, timer_th_, hist_th_;
  std::mutex hist_m_; std::condition_variable hist_cv_; bool hist_stop_ = false; std::deque<nlohmann::json> hist_;   // 1 snapshot per second, last 5 minutes (for the dashboard charts)
  void hist_loop();
  std::vector<std::thread> handlers_;
  int epfd_ = -1, wake_fd_ = -1;
  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> started_{false};
  std::atomic<int> cur_exp_{0};
  std::atomic<int> next_cid_{1};
  Clock::time_point t_start_;

  std::mutex conn_m_;                                   // protects conns_
  std::unordered_map<int, ConnPtr> conns_;              // every open connection
  std::mutex task_m_;                                   // protects tasks_ and timers_
  std::condition_variable task_cv_, timer_cv_;
  std::deque<std::function<void()>> tasks_;
  std::multimap<Clock::time_point, std::function<void()>> timers_;
  bool handlers_stop_ = false;

  // video library state
  bool ffmpeg_ok_ = false;
  std::mutex jobs_m_, titles_m_, enc_m_, jt_m_;     // job list | titles.json | one encode at a time | job threads
  std::deque<VideoJob> jobs_;
  int next_job_ = 1;
  std::vector<std::thread> job_threads_;
  std::atomic<int> enc_pid_{0};                      // running ffmpeg wrapper (killed on shutdown)
};
