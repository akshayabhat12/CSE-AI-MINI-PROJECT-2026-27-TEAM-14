#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <thread>

#include "server.hpp"

static std::atomic<bool> g_stop{false};
static void on_signal(int) { g_stop = true; }

static void usage() {
  std::cout <<
R"(streamx - adaptive video streaming server

Usage: streamx [options]
  --port N            listen port (default 8080)
  --root DIR          project root with web/ and media/ (default .)
  --workers N         worker threads (default 8)
  --max-pending N     max queued chunk requests before 503 (default 64)
  --max-conns N       max open connections (default 4096)
  --handlers N        request-handling threads (default 8)
  --policy P          goldsilver | fifo (default goldsilver)
  --aging-ms N        a Silver request waiting longer than this is served first (default 2000)
  --gold-streak N     after N Gold requests in a row, serve one Silver (default 3)
  --cache-mb N        chunk cache size in MB, 0 = off (default 64)
  --demo-users        also create accounts gold_demo and silver_demo (password demo1234) with one-click sign-in buttons
  --plan-choice       let new accounts choose Basic or Premium themselves (ON by default, a demo setting)
  --no-plan-choice    new accounts are always Basic; only an admin can upgrade them (use this for real deployments)
  --admin-token T     password for uploading/deleting videos (without it only localhost may)
  --max-upload-mb N   largest video upload in MB (default 4096)
  --rtt-ms N          emulated round-trip delay per chunk request, ms (default 0)
  --loss-pct P        emulated packet loss in percent, e.g. 1 (default 0)
  --loss-rto-ms N     retransmission timeout used by the loss emulation (default 200)
  --rtt-jitter-ms N   random +/- jitter on that delay, ms (default 0)
  --no-auth           turn login OFF (open demo mode: anybody can use every page and API)
  --admin-password P  password for the built-in "admin" account (default: random, printed once at first start)
  --load-key K        secret that lets the load tester / scripts act without a login (header X-Load-Key)
  --cache-policy P    lru | lfu | arc (default lru)
  --trace FILE        bandwidth trace CSV (time_s,kbps); default = unlimited speed
  --trace-loop        repeat the trace
  --db FILE           SQLite file (default streamx.db)
  Live streaming over WebSocket (needs ffmpeg; put an HTTPS proxy in front for wss://, see deploy/):
  --no-live              turn live streaming off
  --yt-dlp PATH          yt-dlp program used for YouTube links (default: yt-dlp from PATH)
  --live-silver-max-level N  highest live quality for Silver viewers: 0 = 240p, 1 = 480p (default), 2 = 720p. Gold always gets all
  --live-max-channels N  simultaneous live channels, one ffmpeg each (default 4)
  --live-max-viewers N   viewers per channel (default 500)
  --live-queue-kb S G    how far a Silver / Gold viewer may fall behind before it skips ahead to the next keyframe (default 2048 4096)
  Peer cache (several servers share one cache; see README "Peer cache"):
  --peers LIST        comma-separated host:port of ALL servers, e.g. a:8080,b:8080,c:8080 (empty = off)
  --self HOST:PORT    this server's entry in --peers
  --peer-service S --peer-replicas N --peer-port P --self-name NAME
                      Kubernetes shortcut: builds the list NAME-0.S:P ... NAME-(N-1).S:P and self from the pod name
  --peer-secret KEY   shared secret for pod-to-pod calls (or env STREAMX_PEER_KEY). Required when peers are set
  --peer-timeout-ms N deadline for one peer fetch, then read own disk (default 250)
  --peer-keep-local   also keep chunks fetched from the owner in this server's cache
)";
}

int main(int argc, char** argv) {
  Config c;
  c.auth = true;                                   // login is ON by default; --no-auth gives the old open demo mode
  if (const char* e = std::getenv("STREAMX_ADMIN_PASSWORD")) c.admin_password = e;
  if (const char* e = std::getenv("STREAMX_LOAD_KEY")) c.load_key = e;
  if (const char* e = std::getenv("STREAMX_PEER_KEY")) c.peer_secret = e;
  std::string peer_service, self_name; int peer_replicas = 0, peer_port = 8080;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&](const char* name) -> std::string {
      if (i + 1 >= argc) { std::cerr << "missing value for " << name << "\n"; std::exit(2); }
      return argv[++i];
    };
    if (a == "--help" || a == "-h") { usage(); return 0; }
    else if (a == "--port") c.port = std::atoi(next("--port").c_str());
    else if (a == "--root") c.root = next("--root");
    else if (a == "--workers") c.workers = std::max(1, std::atoi(next("--workers").c_str()));
    else if (a == "--max-pending") c.max_pending = std::max(1, std::atoi(next("--max-pending").c_str()));
    else if (a == "--max-conns") c.max_conns = std::max(1, std::atoi(next("--max-conns").c_str()));
    else if (a == "--policy") c.policy = next("--policy");
    else if (a == "--aging-ms") c.aging_ms = std::atoi(next("--aging-ms").c_str());
    else if (a == "--gold-streak") c.gold_streak = std::max(1, std::atoi(next("--gold-streak").c_str()));
    else if (a == "--handlers") c.handlers = std::max(1, std::atoi(next("--handlers").c_str()));
    else if (a == "--no-auth") c.auth = false;
    else if (a == "--demo-users") c.demo_users = true;
    else if (a == "--plan-choice") c.plan_choice = true;
    else if (a == "--no-plan-choice") c.plan_choice = false;
    else if (a == "--admin-password") c.admin_password = next("--admin-password");
    else if (a == "--load-key") c.load_key = next("--load-key");
    else if (a == "--loss-pct") c.loss_pct = std::max(0.0, std::min(100.0, std::atof(next("--loss-pct").c_str())));
    else if (a == "--loss-rto-ms") c.loss_rto_ms = std::max(1, std::atoi(next("--loss-rto-ms").c_str()));
    else if (a == "--rtt-ms") c.rtt_ms = std::max(0, std::atoi(next("--rtt-ms").c_str()));
    else if (a == "--rtt-jitter-ms") c.rtt_jitter_ms = std::max(0, std::atoi(next("--rtt-jitter-ms").c_str()));
    else if (a == "--cache-mb") c.cache_mb = (size_t)std::max(0, std::atoi(next("--cache-mb").c_str()));
    else if (a == "--admin-token") c.admin_token = next("--admin-token");
    else if (a == "--max-upload-mb") c.max_upload_mb = (size_t)std::max(1, std::atoi(next("--max-upload-mb").c_str()));
    else if (a == "--cache-policy") c.cache_policy = next("--cache-policy");
    else if (a == "--trace") c.trace = next("--trace");
    else if (a == "--trace-loop") c.trace_loop = true;
    else if (a == "--db") c.db = next("--db");
    else if (a == "--no-live") c.live = false;
    else if (a == "--live-silver-max-level") c.live_silver_max_level = std::max(0, std::atoi(next("--live-silver-max-level").c_str()));
    else if (a == "--yt-dlp") c.ytdlp = next("--yt-dlp");
    else if (a == "--live-allow-private-urls") c.live_allow_private_urls = true;
    else if (a == "--live-max-channels") c.live_max_channels = std::max(1, std::atoi(next("--live-max-channels").c_str()));
    else if (a == "--live-max-viewers") c.live_max_viewers = std::max(1, std::atoi(next("--live-max-viewers").c_str()));
    else if (a == "--live-queue-kb") { c.live_queue_silver_kb = (size_t)std::max(64, std::atoi(next("--live-queue-kb").c_str())); c.live_queue_gold_kb = (size_t)std::max(64, std::atoi(next("--live-queue-kb").c_str())); }
    else if (a == "--peers") { std::string v = next("--peers"), t; std::stringstream ss(v); while (std::getline(ss, t, ',')) if (!t.empty()) c.peers.push_back(t); }
    else if (a == "--self") c.self = next("--self");
    else if (a == "--peer-secret") c.peer_secret = next("--peer-secret");
    else if (a == "--peer-timeout-ms") c.peer_timeout_ms = std::max(10, std::atoi(next("--peer-timeout-ms").c_str()));
    else if (a == "--peer-keep-local") c.peer_keep_local = true;
    else if (a == "--peer-service") peer_service = next("--peer-service");
    else if (a == "--peer-replicas") peer_replicas = std::atoi(next("--peer-replicas").c_str());
    else if (a == "--peer-port") peer_port = std::atoi(next("--peer-port").c_str());
    else if (a == "--self-name") self_name = next("--self-name");
    else { std::cerr << "unknown option " << a << "\n"; usage(); return 2; }
  }
  if (!peer_service.empty()) {   // Kubernetes StatefulSet: pod names are <prefix>-0, <prefix>-1 ... and DNS is <pod>.<service>
    size_t d = self_name.rfind('-');
    if (peer_replicas < 1 || d == std::string::npos || self_name.find_first_not_of("0123456789", d + 1) != std::string::npos) {
      std::cerr << "--peer-service needs --peer-replicas N and --self-name <prefix>-<number> (e.g. streamx-0)\n"; return 2;
    }
    std::string prefix = self_name.substr(0, d);
    int my_index = std::atoi(self_name.c_str() + d + 1);
    if (my_index >= peer_replicas) {   // a pod added later by the autoscaler: it is not in the ring, so it just runs with its own cache
      std::cerr << "[streamx] " << self_name << " is beyond --peer-replicas " << peer_replicas << ": running WITHOUT the peer cache\n";
      peer_service.clear();
    }
  }
  if (!peer_service.empty()) {
    size_t d2 = self_name.rfind('-');
    std::string prefix = self_name.substr(0, d2);
    c.peers.clear();
    for (int i = 0; i < peer_replicas; ++i) c.peers.push_back(prefix + "-" + std::to_string(i) + "." + peer_service + ":" + std::to_string(peer_port));
    c.self = self_name + "." + peer_service + ":" + std::to_string(peer_port);
  }
  if (c.policy != "goldsilver" && c.policy != "fifo") { std::cerr << "policy must be goldsilver or fifo\n"; return 2; }

  if (c.cache_policy != "lru" && c.cache_policy != "lfu" && c.cache_policy != "arc") { std::cerr << "cache-policy must be lru, lfu or arc\n"; return 2; }

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  std::signal(SIGPIPE, SIG_IGN);

  Server s(c);
  std::string err;
  if (!s.start(err)) { std::cerr << "error: " << err << "\n"; return 1; }
  std::cout << "StreamX listening on http://localhost:" << s.port() << "/   (workers=" << c.workers
            << ", policy=" << c.policy << ", cache=" << c.cache_mb << "MB " << c.cache_policy << ", trace="
            << (c.trace.empty() ? "none" : c.trace) << ")\n" << std::flush;
  while (!g_stop) std::this_thread::sleep_for(std::chrono::milliseconds(200));
  std::cout << "shutting down...\n";
  s.stop();
  return 0;
}
