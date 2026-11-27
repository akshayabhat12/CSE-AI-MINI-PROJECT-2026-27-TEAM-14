// Server side of live streaming: the WebSocket upgrade, the per-viewer send queue and the /api/live endpoints.
// The encoder, fragment splitting and fan-out live in live.cpp; the frame format in ws.hpp.
#include <sys/socket.h>

#include <cerrno>

#include "server.hpp"

using json = nlohmann::json;

// ================================================================ WsPeer: bounded, non-blocking send queue
void Server::WsPeer::kick() {
  auto c = conn.lock();
  if (!c || !srv) return;
  auto self = shared_from_this();
  srv->ws_submit(c, self);
}

void Server::WsPeer::push(const live::MsgPtr& msg) {
  bool kickit = false;
  {
    std::lock_guard<std::mutex> lk(m);
    if (closing) return;
    if (msg->media) {
      if (skipping) { if (!msg->key) return; skipping = false; }          // wait for a keyframe: never start in the middle of a GOP
      else if (qbytes + msg->bytes.size() > limit) {                      // too slow: drop what has not started to go out, resume at a keyframe
        for (auto it = q.begin(); it != q.end();) {
          bool started = (it == q.begin() && off > 0);
          if ((*it)->media && !started) { qbytes -= (*it)->bytes.size(); it = q.erase(it); } else ++it;
        }
        ++dropped; ++srv->stats_.live_dropped;
        if (!msg->key) { skipping = true; return; }
      }
    }
    q.push_back(msg); qbytes += msg->bytes.size();
    if (!scheduled) { scheduled = true; kickit = true; }
  }
  if (kickit) kick();
}

void Server::WsPeer::send_control(std::string frame, bool close_after) {
  auto msg = std::make_shared<live::Msg>(); msg->bytes = std::move(frame);
  bool kickit = false;
  {
    std::lock_guard<std::mutex> lk(m);
    if (closing) return;
    if (close_after) closing = true;
    qbytes += msg->bytes.size(); q.push_back(std::move(msg));
    if (!scheduled) { scheduled = true; kickit = true; }
  }
  if (kickit) kick();
}

void Server::WsPeer::finish(const std::string& reason) { send_control(ws::encode_close(1001, reason), true); }

// ---- how live bytes reach the network (same path as a VOD chunk: scheduler -> worker -> token bucket -> socket)
// A viewer with something to send gets a "slice" job in the Gold/Silver scheduler. The worker that picks it up takes tokens from the
// shared bucket (so live obeys the bandwidth trace and the loss model like VOD does), writes up to 64 KB with NON-blocking sends and,
// if more is waiting, queues the next slice again. Re-queuing after every slice is what lets Gold viewers overtake Silver ones.
// If the socket is full the slice ends and a timer retries in 10 ms, so a stalled viewer never holds a worker.
void Server::ws_submit(const ConnPtr& c, const std::shared_ptr<WsPeer>& p) {
  Job j;
  j.tier = p->tier; j.fd = c->fd;
  j.run = [this, c, p] { ws_drain(c, p); };
  if (sched_.submit(std::move(j))) return;
  ++stats_.live_deferred;                                                  // scheduler queue full: try again shortly (`scheduled` stays true)
  post_task([this, c, p] { timer_after(10, [this, c, p] { if (!stopping_) ws_submit(c, p); }); });
}

void Server::ws_drain(const ConnPtr& c, const std::shared_ptr<WsPeer>& p) {
  const bool gold = p->tier == Tier::Gold && sched_.policy() == Policy::GoldSilver;
  const size_t kSlice = 16384;
  long budget = 64 * 1024;
  for (;;) {
    size_t want;
    {
      std::unique_lock<std::mutex> lk(p->m);
      if (c->closed) { p->scheduled = false; return; }
      if (p->q.empty()) {
        p->scheduled = false;
        bool cl = p->closing;
        lk.unlock();
        if (cl) close_conn(c);
        return;
      }
      want = std::min(kSlice, p->q.front()->bytes.size() - p->off);
    }
    bucket_.consume(want, gold);                                           // may wait: the link speed follows the bandwidth trace
    emulate_loss(want, gold);
    std::unique_lock<std::mutex> lk(p->m);
    if (p->q.empty()) continue;                                            // push() dropped the queue while we waited: look again
    const std::string& b = p->q.front()->bytes;
    size_t n = std::min(kSlice, b.size() - p->off);
    ssize_t k = ::send(c->fd, b.data() + p->off, n, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (k > 0) {
      p->off += (size_t)k; p->sent += (uint64_t)k; budget -= k;
      if (p->off == b.size()) { p->qbytes -= b.size(); p->q.pop_front(); p->off = 0; }
      if (budget <= 0) { lk.unlock(); ws_submit(c, p); return; }          // yield the worker: Gold may be waiting
      continue;
    }
    if (k < 0 && errno == EINTR) continue;
    lk.unlock();
    if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {              // the viewer's socket is full: retry in 10 ms, hold no worker
      post_task([this, c, p] { timer_after(10, [this, c, p] { if (!stopping_) ws_submit(c, p); }); });
      return;
    }
    { std::lock_guard<std::mutex> l2(p->m); p->scheduled = false; }
    close_conn(c);
    return;
  }
}

// ================================================================ upgrade
// Returns true if the connection is now a WebSocket. On false an HTTP error has already been sent and the caller closes.
bool Server::ws_upgrade(const ConnPtr& c, const http::Request& rq) {
  const int fd = c->fd;
  auto fail = [&](int code, const std::string& msg, const std::string& extra = "") { reply_json(fd, code, {{"error", msg}}, false, extra); return false; };
  if (!live_ok_) return fail(404, cfg_.live ? "live streaming needs ffmpeg on the server" : "live streaming is turned off");
  if (!ws::is_upgrade(rq)) return fail(426, "this address speaks WebSocket", "Upgrade: websocket\r\n");
  if (!ws::origin_ok(rq)) return fail(403, "cross-origin WebSocket refused");

  const std::string rest = rq.path.substr(4);                              // after "/ws/"
  const bool viewer = rest.rfind("live/", 0) == 0, ingest = rest.rfind("ingest/", 0) == 0;
  if (!viewer && !ingest) return fail(404, "not found");
  const std::string ch = rest.substr(viewer ? 5 : 7);
  if (!live::Hub::valid_id(ch)) return fail(404, "not found");

  Ident id = identify(rq);
  if (cfg_.auth) {
    if (id.role == "none") return fail(401, "login required");
    if (ingest && id.role != "admin" && id.role != "machine") return fail(403, "only an administrator can broadcast");
  }

  auto peer = std::make_shared<WsPeer>();
  peer->srv = this; peer->conn = c;
  const std::string accept = ws::handshake_response(rq.header("sec-websocket-key"));

  if (viewer) {
    live::ChannelInfo ci;
    if (!hub_.info(ch, ci) || ci.state == "ended") return fail(404, "no such live channel");
    if (ci.state != "live") return fail(409, "the stream is starting, try again in a moment", "Retry-After: 2\r\n");
    peer->tier = id.tier;
    peer->limit = (id.tier == Tier::Gold ? cfg_.live_queue_gold_kb : cfg_.live_queue_silver_kb) * 1024;
    c->parser = ws::Parser(4096);                                          // viewers only send pongs and close frames
    int sb = 256 * 1024;                                                   // keep the kernel buffer small: OUR queue decides what a slow viewer misses
    ::setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);
    c->peer = peer; c->ws_channel = ch; c->wsmode = 1;
    c->on_close = [this, ch, peer] { hub_.unsubscribe(ch, peer.get()); };
    peer->send_control(accept, false);                                     // the 101 must be the first bytes on the wire
    auto r = hub_.subscribe(ch, peer, id.tier == Tier::Gold ? 1000 : cfg_.live_silver_max_level, 0);   // every viewer starts on the lowest rung; its ABR moves it
    if (r != live::Hub::Join::Ok)
      peer->send_control(ws::encode_close(1013, r == live::Hub::Join::Full ? "channel is full" : "stream not available"), true);
  } else {
    std::string err;
    if (!hub_.attach_ingest(ch, err)) return fail(409, err);
    peer->tier = Tier::Gold;                                               // the broadcaster only gets small control frames back
    peer->limit = 64 * 1024;
    c->parser = ws::Parser(4u << 20);                                      // MediaRecorder chunks (250 ms of video) are far smaller
    c->peer = peer; c->ws_channel = ch; c->wsmode = 2;
    c->on_close = [this, ch] { hub_.detach_ingest(ch); };
    peer->send_control(accept, false);
  }
  c->last_ping_ms = (long long)now_ms();
  if (!c->buf.empty()) { c->parser.feed(c->buf.data(), c->buf.size()); c->buf.clear(); }
  return true;
}

// ================================================================ frames from the client
void Server::ws_process(ConnPtr c) {
  auto peer = c->peer;
  if (!peer) { close_conn(c); return; }
  char tmp[65536];
  bool eof = false;
  ws::Parser::Message m;
  for (;;) {
    // 1. frames already buffered (also the ones that came with the handshake)
    for (;;) {
      auto r = c->parser.next(m);
      if (r == ws::Parser::Result::NeedMore) break;
      if (r == ws::Parser::Result::Error) {
        ++stats_.bad_requests;
        peer->send_control(ws::encode_close(c->parser.error_code(), c->parser.error_code() == 1009 ? "message too big" : "protocol error"), true);
        return;
      }
      switch (m.opcode) {
        case ws::Ping: peer->send_control(ws::encode(ws::Pong, m.payload), false); break;
        case ws::Pong: break;
        case ws::Close: peer->send_control(ws::encode_close(1000), true); return;
        case ws::Binary:
          if (c->wsmode == 2 && !hub_.ingest(c->ws_channel, std::move(m.payload))) {
            peer->send_control(ws::encode_close(1013, "encoder cannot keep up"), true);
            return;
          }
          break;
        case ws::Text:
          if (c->wsmode == 1) {                                              // a viewer's ABR talking: {"type":"level","level":n} or {"type":"ping","t":x}
            long long now = (long long)now_ms();
            if (now - c->ws_win_start > 10000) { c->ws_win_start = now; c->ws_win_count = 0; }
            if (++c->ws_win_count > 100) { peer->send_control(ws::encode_close(1008, "too many messages"), true); return; }
            json j = json::parse(m.payload, nullptr, false);
            if (!j.is_object() || !j.contains("type") || !j["type"].is_string()) break;
            const std::string type = j["type"];
            if (type == "level" && j.contains("level") && j["level"].is_number_integer()) hub_.request_level(c->ws_channel, peer.get(), j["level"].get<int>());
            else if (type == "ping" && j.contains("t") && j["t"].is_number()) peer->send_control(ws::encode(ws::Text, json({{"type", "pong"}, {"t", j["t"]}}).dump()), false);
          }
          break;
        default: break;                                                    // anything else is ignored
      }
    }
    // 2. more bytes from the socket (never blocks)
    ssize_t n = ::recv(c->fd, tmp, sizeof tmp, MSG_DONTWAIT);
    if (n > 0) { c->parser.feed(tmp, (size_t)n); continue; }
    if (n == 0) eof = true;
    else if (errno == EINTR) continue;
    else if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
    break;
  }
  if (eof || stopping_) { close_conn(c); return; }
  rearm(c);
}

// ================================================================ /api/live
static json channel_json(const live::ChannelInfo& i) {
  return {{"id", i.id}, {"title", i.title}, {"source", i.source}, {"state", i.state}, {"viewers", i.viewers},
          {"started_ms", i.started_ms}, {"bytes", i.bytes}, {"fragments", i.fragments}, {"error", i.error}, {"viewers_by_level", i.viewers_by_level}};
}

bool Server::api_live(int fd, const http::Request&, bool ka) {
  json arr = json::array();
  if (live_ok_) for (auto& i : hub_.list()) arr.push_back(channel_json(i));
  json lad = json::array();
  for (auto& g : live::ladder()) lad.push_back({{"height", g.height}, {"kbps", g.kbps}});
  return reply_json(fd, 200, {{"enabled", live_ok_}, {"ffmpeg", ffmpeg_ok_}, {"ladder", lad}, {"silver_max_level", cfg_.live_silver_max_level}, {"channels", arr}}, ka);
}

bool Server::api_live_start(int fd, const http::Request& rq, bool ka) {
  if (!live_ok_) return reply_json(fd, 503, {{"error", cfg_.live ? "live streaming needs ffmpeg on the server" : "live streaming is turned off"}}, ka);
  json j = json::parse(rq.body, nullptr, false);
  if (!j.is_object() || !j.contains("id") || !j["id"].is_string()) return reply_json(fd, 400, {{"error", "need {\"id\", \"title\", \"source\"}"}}, ka);
  std::string id = j["id"], title = j.value("title", std::string()), source = j.value("source", std::string("test")), url = j.value("url", std::string()), err;
  if (!hub_.start(id, title, source, err, url)) return reply_json(fd, err.find("already") != std::string::npos ? 409 : 400, {{"error", err}}, ka);
  live::ChannelInfo ci; hub_.info(id, ci);
  return reply_json(fd, 200, channel_json(ci), ka);
}

bool Server::api_live_stop(int fd, const http::Request& rq, bool ka) {
  json j = json::parse(rq.body, nullptr, false);
  if (!j.is_object() || !j.contains("id") || !j["id"].is_string()) return reply_json(fd, 400, {{"error", "need {\"id\"}"}}, ka);
  if (!hub_.stop(j["id"])) return reply_json(fd, 404, {{"error", "no such channel"}}, ka);
  return reply_json(fd, 200, {{"ok", true}}, ka);
}
