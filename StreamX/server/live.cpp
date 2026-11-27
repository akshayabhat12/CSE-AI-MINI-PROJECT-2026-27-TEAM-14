#include "live.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "nlohmann/json.hpp"
#include "ws.hpp"

extern char** environ;

namespace live {
namespace {

// ---- bounds-checked big-endian reads (the stream comes from ffmpeg, but a parser should never trust its input)
struct Rd {
  const uint8_t* p; size_t n;
  bool ok(size_t off, size_t len) const { return off <= n && len <= n - off; }
  uint32_t u32(size_t off) const { return ok(off, 4) ? ((uint32_t)p[off] << 24) | ((uint32_t)p[off + 1] << 16) | ((uint32_t)p[off + 2] << 8) | p[off + 3] : 0; }
  uint32_t u24(size_t off) const { return ok(off, 3) ? ((uint32_t)p[off] << 16) | ((uint32_t)p[off + 1] << 8) | p[off + 2] : 0; }
};

// Visit the child boxes of a box payload.
template <class F>
void each_child(const uint8_t* p, size_t n, F f) {
  size_t off = 0;
  while (off + 8 <= n) {
    Rd r{p, n};
    uint64_t sz = r.u32(off);
    size_t hdr = 8;
    if (sz == 1) { if (off + 16 > n) return; sz = ((uint64_t)r.u32(off + 8) << 32) | r.u32(off + 12); hdr = 16; }
    else if (sz == 0) sz = n - off;
    if (sz < hdr || sz > n - off) return;
    f(std::string((const char*)p + off + 4, 4), p + off + hdr, (size_t)sz - hdr);
    off += (size_t)sz;
  }
}

constexpr size_t kMaxBox = 32u << 20;          // one fragment is ~1 s of video; anything near this is a broken stream
constexpr size_t kGopCap = 24u << 20;          // stop remembering a GOP beyond this (a viewer then waits for the next keyframe)
constexpr size_t kIngestCap = 8u << 20;        // bytes queued for the encoder's stdin before the broadcaster is told to slow down
constexpr long long kEndedKeepMs = 30000;

long long unix_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

}  // namespace

// ------------------------------------------------------------------ Mp4Splitter
void Mp4Splitter::parse_init() {
  const uint8_t* p = (const uint8_t*)init_.data();
  video_track_ = -1;
  bool audio = false;
  // moov -> trak -> { tkhd (track id), mdia -> hdlr (handler type) }
  each_child(p, init_.size(), [&](const std::string& t, const uint8_t* q, size_t n) {
    if (t != "moov") return;
    each_child(q, n, [&](const std::string& t2, const uint8_t* q2, size_t n2) {
      if (t2 != "trak") return;
      int id = -1; std::string handler;
      each_child(q2, n2, [&](const std::string& t3, const uint8_t* q3, size_t n3) {
        Rd r{q3, n3};
        if (t3 == "tkhd" && n3 >= 24) id = (int)r.u32(r.p[0] == 1 ? 20 : 12);
        else if (t3 == "mdia") each_child(q3, n3, [&](const std::string& t4, const uint8_t* q4, size_t n4) {
          if (t4 == "hdlr" && n4 >= 12) handler.assign((const char*)q4 + 8, 4);
        });
      });
      if (handler == "vide" && video_track_ < 0) video_track_ = id;
      if (handler == "soun") audio = true;
    });
  });
  // RFC 6381 codec string for the browser's MediaSource: avc1.<profile><compat><level> from the avcC box, AAC-LC for audio
  std::string c;
  size_t a = init_.find("avcC");
  if (a != std::string::npos && a + 8 <= init_.size()) {
    char b[16]; std::snprintf(b, sizeof b, "avc1.%02X%02X%02X", (uint8_t)init_[a + 5], (uint8_t)init_[a + 6], (uint8_t)init_[a + 7]);
    c = b;
  }
  if (audio) c += std::string(c.empty() ? "" : ",") + "mp4a.40.2";
  codecs_ = c;
}

// A moof is a "key" fragment if it belongs to the video track and its first sample is a sync sample.
bool Mp4Splitter::moof_is_key(const std::string& moof, int& track) const {
  const uint8_t* p = (const uint8_t*)moof.data();
  bool key = false; track = -1;
  each_child(p, moof.size(), [&](const std::string& t, const uint8_t* q, size_t n) {
    if (t != "moof") return;
    each_child(q, n, [&](const std::string& t2, const uint8_t* q2, size_t n2) {
      if (t2 != "traf") return;
      uint32_t def_flags = 0; bool have_def = false; int tid = -1;
      each_child(q2, n2, [&](const std::string& t3, const uint8_t* q3, size_t n3) {
        Rd r{q3, n3};
        if (t3 == "tfhd") {
          uint32_t fl = r.u24(1); tid = (int)r.u32(4); size_t off = 8;
          if (fl & 0x1) off += 8;
          if (fl & 0x2) off += 4;
          if (fl & 0x8) off += 4;
          if (fl & 0x10) off += 4;
          if (fl & 0x20) { def_flags = r.u32(off); have_def = true; }
        } else if (t3 == "trun" && tid == video_track_) {
          uint32_t fl = r.u24(1), count = r.u32(4); size_t off = 8;
          if (count == 0) return;
          if (fl & 0x1) off += 4;
          uint32_t first;
          if (fl & 0x4) first = r.u32(off);                                          // first_sample_flags
          else if (fl & 0x400) first = r.u32(off + ((fl & 0x100) ? 4 : 0) + ((fl & 0x200) ? 4 : 0));   // flags of sample 0
          else if (have_def) first = def_flags;
          else first = 0;                                                             // unknown: ISO default is "sync"
          track = tid;
          key = (first & 0x00010000) == 0;                                            // sample_is_non_sync_sample bit
        }
      });
    });
  });
  return key && track == video_track_;
}

bool Mp4Splitter::feed(const char* d, size_t n, std::vector<Piece>& out) {
  if (!err_.empty()) return false;
  buf_.append(d, n);
  for (;;) {
    if (buf_.size() < 8) return true;
    Rd r{(const uint8_t*)buf_.data(), buf_.size()};
    uint64_t size = r.u32(0);
    size_t hdr = 8;
    std::string type = buf_.substr(4, 4);
    if (size == 1) { if (buf_.size() < 16) return true; size = ((uint64_t)r.u32(8) << 32) | r.u32(12); hdr = 16; }
    if (size == 0 || size < hdr) return fail("box with unsupported size");
    if (size > kMaxBox) return fail("box too large (" + type + ")");
    if (buf_.size() < size) return true;                                            // wait for the rest of this box
    std::string box = buf_.substr(0, (size_t)size);
    buf_.erase(0, (size_t)size);
    if (type == "ftyp") { init_ = box; have_init_ = false; }
    else if (type == "moov") {
      if (init_.empty()) return fail("moov before ftyp");
      init_ += box; have_init_ = true; parse_init();
      if (video_track_ < 0) return fail("no video track in the encoder output");
      Piece p; p.kind = Piece::Init; p.data = init_; out.push_back(std::move(p));
    } else if (type == "moof") {
      if (!have_init_) return fail("moof before moov");
      moof_ = box;
    } else if (type == "mdat") {
      if (moof_.empty()) continue;                                                  // stray mdat: ignore
      Piece p; p.kind = Piece::Fragment; int tr = -1;
      p.key = moof_is_key(moof_, tr);
      p.data = std::move(moof_); p.data += box; moof_.clear();
      out.push_back(std::move(p));
    }
    // styp, sidx, free, skip, mfra ...: not needed for MSE
  }
}

// ------------------------------------------------------------------ Channel
const std::vector<Rung>& ladder() {
  static const std::vector<Rung> l = {{240, 400}, {480, 1200}, {720, 2500}};
  return l;
}
static int fd_for(int rend) { return rend == 0 ? 1 : rend + 2; }          // ffmpeg writes rung 0 to fd 1, then fds 3, 4, ... (fd 2 stays stderr)

struct Hub::Channel {
  struct Rend {                                       // one rung of the ladder
    int out_fd = -1;
    std::thread reader;
    Mp4Splitter split;                                // that rung's reader thread only
    std::string mime;                                 // under Channel::m from here on
    MsgPtr init;
    std::vector<MsgPtr> gop;                          // messages since the last keyframe
    size_t gop_bytes = 0;
    int gop_idx = -1;                                 // number of the current GOP (counts keyframes)
    bool inited = false;
  };
  struct Sub {                                        // one viewer
    std::shared_ptr<Subscriber> s;
    int level = 0, max_level = 0;
    int pending = -1;                                 // rung the viewer asked for; the switch happens at that rung's next keyframe
    bool hold = false;                                // current rung reached its next keyframe: wait for the new rung's one
    int cur_gop = -1;                                 // GOP number of the last keyframe sent: never go back in time
  };

  std::string id, title, source, error;
  std::atomic<int> state{0};                         // 0 starting, 1 live (every rung has its init segment), 2 ended
  long long started_ms = 0;                           // set before the threads start
  std::atomic<long long> ended_ms{0};                 // written by the finishing thread, read by reap()
  std::atomic<pid_t> pid{-1}, aux_pid{-1};            // ffmpeg; and yt-dlp while a link is being resolved
  std::atomic<bool> cancel{false};
  std::string url, media_url;                         // "url" source: what the admin gave, and what ffmpeg opens
  int in_fd = -1;
  std::thread resolver, writer;                       // resolver: "url" source only (yt-dlp, then starts ffmpeg and the readers)
  std::vector<Rend> rends{ladder().size()};
  std::atomic<int> readers_left{0}, inited{0};

  std::mutex m;                                       // protects subs, error and the Rend fields marked above
  std::vector<Sub> subs;
  bool ingest_attached = false;
  std::atomic<uint64_t> bytes{0}, fragments{0};

  std::mutex im;                                      // browser source: queue of bytes for ffmpeg's stdin
  std::condition_variable icv;
  std::deque<std::string> iq;
  size_t iq_bytes = 0;
  bool iclosed = false;
};

Hub::Hub(std::string ffmpeg, int max_channels, int max_viewers) : ffmpeg_(std::move(ffmpeg)), max_channels_(max_channels), max_viewers_(max_viewers) {}
Hub::~Hub() { stop_all(); }

bool Hub::valid_id(const std::string& id) {
  if (id.empty() || id.size() > 32) return false;
  for (unsigned char c : id) if (!(std::islower(c) || std::isdigit(c) || c == '-' || c == '_')) return false;
  return true;
}

std::shared_ptr<Hub::Channel> Hub::find(const std::string& id) {
  std::lock_guard<std::mutex> lk(m_);
  auto it = channels_.find(id);
  return it == channels_.end() ? nullptr : it->second;
}

std::vector<std::string> Hub::ffmpeg_args(const Channel& ch) const {
  std::vector<std::string> a = {ffmpeg_, "-hide_banner", "-loglevel", "error", "-nostdin"};
  std::string audio = "0:a:0?";
  if (ch.source == "browser") {
    a.erase(std::find(a.begin(), a.end(), "-nostdin"));
    for (auto s : {"-fflags", "nobuffer+genpts", "-probesize", "1000000", "-analyzeduration", "1000000", "-i", "pipe:0"}) a.push_back(s);
  } else if (ch.source == "url") {
    // only http(s) may be opened (no file:, no concat:), and a dropped connection is retried; -re paces a recorded file like a live one
    for (auto s : {"-protocol_whitelist", "http,https,tcp,tls,crypto", "-reconnect", "1", "-reconnect_streamed", "1", "-reconnect_delay_max", "5", "-re", "-i"}) a.push_back(s);
    a.push_back(ch.media_url);
  } else {   // "test": a moving pattern with a clock, plus a tone, paced in real time
    for (auto s : {"-re", "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000"}) a.push_back(s);
    audio = "1:a:0";
  }
  // ONE decode, constant 30 fps, split into the rungs: every rung sees the same frames, so a keyframe every 30 frames falls on the same
  // instant in all of them (that is what lets a viewer switch rung without a repeated or missing second). Never scale up past the source.
  const auto& L = ladder();
  std::string fg = "[0:v:0]fps=30,split=" + std::to_string(L.size());
  for (size_t i = 0; i < L.size(); ++i) fg += "[s" + std::to_string(i) + "]";
  for (size_t i = 0; i < L.size(); ++i) fg += ";[s" + std::to_string(i) + "]scale=-2:'min(" + std::to_string(L[i].height) + ",ih)'[v" + std::to_string(i) + "]";
  a.push_back("-filter_complex"); a.push_back(fg);
  for (size_t i = 0; i < L.size(); ++i) {
    const std::string k = std::to_string(L[i].kbps);
    for (auto s : {"-map"}) a.push_back(s);
    a.push_back("[v" + std::to_string(i) + "]");
    a.push_back("-map"); a.push_back(audio);
    // same profile and level on every rung: the codec string (and so the browser's SourceBuffer) is identical for all of them
    for (auto s : {"-c:v", "libx264", "-preset", "veryfast", "-tune", "zerolatency", "-pix_fmt", "yuv420p", "-profile:v", "main", "-level:v", "4.0"}) a.push_back(s);
    a.push_back("-b:v"); a.push_back(k + "k"); a.push_back("-maxrate"); a.push_back(k + "k"); a.push_back("-bufsize"); a.push_back(std::to_string(L[i].kbps * 2) + "k");
    for (auto s : {"-g", "30", "-keyint_min", "30", "-sc_threshold", "0", "-c:a", "aac", "-b:a", "96k", "-ar", "48000", "-ac", "2",
                   "-f", "mp4", "-movflags", "+frag_keyframe+empty_moov+default_base_moof", "-flush_packets", "1"}) a.push_back(s);
    a.push_back("pipe:" + std::to_string(fd_for((int)i)));
  }
  return a;
}

bool Hub::start(const std::string& id, const std::string& title, const std::string& source, std::string& err, const std::string& url) {
  if (!valid_id(id)) { err = "channel id must be 1-32 characters: a-z 0-9 - _"; return false; }
  if (source != "test" && source != "browser" && source != "url") { err = "source must be test, browser or url"; return false; }
  if (source == "url") {
    bool scheme = url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
    bool clean = url.size() <= 2000 && std::none_of(url.begin(), url.end(), [](unsigned char c) { return c <= 32 || c == 127; });
    if (!scheme || !clean) { err = "the link must be an http:// or https:// address"; return false; }
  }
  reap(false);
  auto ch = std::make_shared<Channel>();
  ch->id = id; ch->title = title.empty() ? id : title.substr(0, 80); ch->source = source; ch->url = url; ch->started_ms = unix_ms();
  {
    std::lock_guard<std::mutex> lk(m_);
    int running = 0;
    for (auto& kv : channels_) if (kv.second->state.load() != 2) ++running;
    auto it = channels_.find(id);
    if (it != channels_.end() && it->second->state.load() != 2) { err = "channel '" + id + "' is already running"; return false; }
    if (running >= max_channels_) { err = "too many live channels (limit " + std::to_string(max_channels_) + ")"; return false; }
    if (it != channels_.end()) { graveyard_.push_back(it->second); channels_.erase(it); }
    if (source == "url") {                                           // resolving a link can take seconds: do it on the channel's own thread
      channels_[id] = ch;
      ch->resolver = std::thread([this, ch] { url_loop(ch); });
      return true;
    }
    if (!spawn_ffmpeg(*ch, err)) return false;
    channels_[id] = ch;
    start_readers(ch);
    if (source == "browser") ch->writer = std::thread([this, ch] { writer_loop(ch); });
  }
  return true;
}

// Start ffmpeg: stdin = pipe (browser) or /dev/null, one output pipe per rung (fds 1, 3, 4), stderr = ours. Our ends are close-on-exec.
bool Hub::spawn_ffmpeg(Channel& ch, std::string& err) {
  const int n = (int)ch.rends.size();
  const bool browser = ch.source == "browser";
  std::vector<std::array<int, 2>> out(n, std::array<int, 2>{-1, -1});
  int in_p[2] = {-1, -1};
  std::vector<int> high(n, -1);                      // write ends copied to high fd numbers so that dup2 onto fd 3/4 cannot clobber a source
  auto cleanup = [&] { for (auto& o : out) for (int f : o) if (f >= 0) ::close(f); for (int f : high) if (f >= 0) ::close(f); for (int f : in_p) if (f >= 0) ::close(f); };
  for (int i = 0; i < n; ++i) if (::pipe2(out[i].data(), O_CLOEXEC) < 0) { cleanup(); err = "pipe failed"; return false; }
  if (browser && ::pipe2(in_p, O_CLOEXEC) < 0) { cleanup(); err = "pipe failed"; return false; }
  for (int i = 0; i < n; ++i) if ((high[i] = ::fcntl(out[i][1], F_DUPFD_CLOEXEC, 100)) < 0) { cleanup(); err = "fcntl failed"; return false; }
  posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
  if (browser) posix_spawn_file_actions_adddup2(&fa, in_p[0], 0);
  else posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  for (int i = 0; i < n; ++i) posix_spawn_file_actions_adddup2(&fa, high[i], fd_for(i));
  auto args = ffmpeg_args(ch);
  std::vector<char*> argv; for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str())); argv.push_back(nullptr);
  pid_t pid = -1;
  int rc = ::posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  for (int i = 0; i < n; ++i) { ::close(out[i][1]); out[i][1] = -1; ::close(high[i]); high[i] = -1; }
  if (browser) { ::close(in_p[0]); in_p[0] = -1; }
  if (rc != 0) { cleanup(); err = std::string("cannot start ffmpeg: ") + std::strerror(rc); return false; }
  ch.pid = pid; ch.in_fd = in_p[1];
  for (int i = 0; i < n; ++i) ch.rends[i].out_fd = out[i][0];
  return true;
}

void Hub::start_readers(const std::shared_ptr<Channel>& ch) {
  ch->readers_left = (int)ch->rends.size();
  for (int i = 0; i < (int)ch->rends.size(); ++i) ch->rends[i].reader = std::thread([this, ch, i] { reader_loop(ch, i); });
}

// ---- "url" source
static std::string url_host(const std::string& url) {          // host of an http(s) URL, "" if it has credentials or is malformed
  size_t b = url.find("://"); if (b == std::string::npos) return "";
  b += 3;
  size_t e = url.find_first_of("/?#", b); if (e == std::string::npos) e = url.size();
  std::string a = url.substr(b, e - b);
  if (a.find('@') != std::string::npos || a.empty()) return "";
  if (a[0] == '[') { size_t r = a.find(']'); return r == std::string::npos ? "" : a.substr(1, r - 1); }
  size_t c = a.rfind(':'); if (c != std::string::npos) a.erase(c);
  for (auto& ch : a) ch = (char)std::tolower((unsigned char)ch);
  return a;
}
static bool is_youtube(const std::string& h) {
  auto ends = [&](const char* d) { std::string s = d; return h == s || (h.size() > s.size() && h.compare(h.size() - s.size() - 1, s.size() + 1, "." + s) == 0); };
  return ends("youtube.com") || ends("youtu.be") || ends("youtube-nocookie.com");
}

// Refuse links that point inside our own network (a server-side request must not be a way to reach loopback, the LAN or cloud metadata).
bool Hub::host_allowed(const std::string& host, std::string& err) const {
  if (host.empty()) { err = "the link has no valid host name"; return false; }
  if (allow_private_) return true;
  addrinfo hints{}; hints.ai_socktype = SOCK_STREAM; addrinfo* res = nullptr;
  if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) { err = "cannot resolve " + host; return false; }
  bool ok = true;
  for (addrinfo* a = res; a && ok; a = a->ai_next) {
    if (a->ai_family == AF_INET) {
      uint32_t ip = ntohl(((sockaddr_in*)a->ai_addr)->sin_addr.s_addr);
      uint8_t b0 = ip >> 24, b1 = (ip >> 16) & 255;
      if (b0 == 0 || b0 == 10 || b0 == 127 || (b0 == 169 && b1 == 254) || (b0 == 172 && b1 >= 16 && b1 <= 31) || (b0 == 192 && b1 == 168) || (b0 == 100 && b1 >= 64 && b1 <= 127) || b0 >= 224) ok = false;
    } else if (a->ai_family == AF_INET6) {
      const uint8_t* q = ((sockaddr_in6*)a->ai_addr)->sin6_addr.s6_addr;
      bool loop = true; for (int i = 0; i < 15; ++i) loop = loop && q[i] == 0;
      bool v4mapped = true; for (int i = 0; i < 10; ++i) v4mapped = v4mapped && q[i] == 0;
      if ((loop && (q[15] == 1 || q[15] == 0)) || (q[0] & 0xFE) == 0xFC || (q[0] == 0xFE && (q[1] & 0xC0) == 0x80) || (v4mapped && q[10] == 0xFF && q[11] == 0xFF)) ok = false;
    }
  }
  ::freeaddrinfo(res);
  if (!ok) err = host + " is a private or local address; only public streams can be bridged";
  return ok;
}

bool Hub::resolve_url(Channel& ch, std::string& media_url, std::string& err) {
  const std::string host = url_host(ch.url);
  if (host.empty()) { err = "the link must not contain a user name or password"; return false; }
  if (!is_youtube(host)) {
    if (!host_allowed(host, err)) return false;
    media_url = ch.url; return true;
  }
  // YouTube page address -> the stream's own HLS address, found by yt-dlp (it must be installed; YouTube changes often, so keep it updated)
  int p[2]; if (::pipe2(p, O_CLOEXEC) < 0) { err = "pipe failed"; return false; }
  posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, p[1], 1);
  posix_spawn_file_actions_adddup2(&fa, p[1], 2);
  std::vector<std::string> args = {ytdlp_, "-g", "-f", "best[protocol^=m3u8]/best", "--no-playlist", "--no-warnings", "--socket-timeout", "15", "--", ch.url};
  std::vector<char*> argv; for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str())); argv.push_back(nullptr);
  pid_t pid = -1;
  int rc = ::posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  ::close(p[1]);
  if (rc != 0) { ::close(p[0]); err = "yt-dlp is not installed on the server (needed for YouTube links)"; return false; }
  ch.aux_pid = pid;
  std::string out; char buf[4096];
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  for (;;) {
    int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (left <= 0 || ch.cancel.load()) { ::kill(pid, SIGKILL); break; }
    pollfd pf{p[0], POLLIN, 0};
    int r = ::poll(&pf, 1, std::min(left, 500));
    if (r > 0) { ssize_t n = ::read(p[0], buf, sizeof buf); if (n <= 0) break; if (out.size() < 65536) out.append(buf, (size_t)n); }
  }
  ::close(p[0]);
  int status = 0; ::waitpid(pid, &status, 0); ch.aux_pid = -1;
  if (ch.cancel.load()) { err = "stopped"; return false; }
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  size_t nl = out.find('\n');
  std::string first = out.substr(0, nl), last = out.substr(out.rfind('\n') == std::string::npos ? 0 : out.rfind('\n') + 1);
  if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0) || first.rfind("http", 0) != 0) {
    err = "yt-dlp could not open this link: " + (last.empty() ? std::string("no answer (timeout?)") : last.substr(0, 200)); return false;
  }
  if (!host_allowed(url_host(first), err)) return false;
  media_url = first; return true;
}

void Hub::fail_channel(Channel& ch, const std::string& why) {
  std::vector<std::shared_ptr<Subscriber>> subs;
  {
    std::lock_guard<std::mutex> lk(ch.m);
    if (ch.error.empty()) ch.error = why;
    ch.state = 2; ch.ended_ms = unix_ms();
    for (auto& sb : ch.subs) subs.push_back(sb.s);
    ch.subs.clear();
    for (auto& r : ch.rends) { r.gop.clear(); r.gop_bytes = 0; }
  }
  { std::lock_guard<std::mutex> lk(ch.im); ch.iclosed = true; }
  ch.icv.notify_all();
  for (auto& s : subs) s->finish("stream ended");
}

void Hub::url_loop(std::shared_ptr<Channel> ch) {
  std::string media, err;
  if (!resolve_url(*ch, media, err)) { fail_channel(*ch, err); return; }
  ch->media_url = media;
  if (ch->cancel.load()) { fail_channel(*ch, "stopped"); return; }
  if (!spawn_ffmpeg(*ch, err)) { fail_channel(*ch, err); return; }
  if (ch->cancel.load()) ::kill(ch->pid, SIGKILL);                  // stop() arrived while ffmpeg was starting
  start_readers(ch);
}

// One reader per rung: reads that rung's fragmented MP4, splits it, publishes the pieces. The last reader to see EOF ends the channel.
void Hub::reader_loop(std::shared_ptr<Channel> ch, int r) {
  auto& rd = ch->rends[r];
  char buf[65536];
  std::vector<Piece> pieces;
  for (;;) {
    ssize_t n = ::read(rd.out_fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    pieces.clear();
    bool ok = rd.split.feed(buf, (size_t)n, pieces);
    for (auto& p : pieces) on_piece(*ch, r, p);
    if (!ok) {
      { std::lock_guard<std::mutex> lk(ch->m); if (ch->error.empty()) ch->error = "bad encoder output (" + std::to_string(ladder()[r].height) + "p): " + rd.split.error(); }
      ::kill(ch->pid, SIGKILL); break;
    }
  }
  if (--ch->readers_left > 0) return;
  int status = 0;
  ::waitpid(ch->pid, &status, 0);
  std::vector<std::shared_ptr<Subscriber>> subs;
  {
    std::lock_guard<std::mutex> lk(ch->m);
    if (ch->error.empty() && ch->state.load() == 0) ch->error = "the encoder stopped before producing video" + (WIFEXITED(status) ? " (exit " + std::to_string(WEXITSTATUS(status)) + ")" : std::string());
    ch->state = 2; ch->ended_ms = unix_ms();
    for (auto& sb : ch->subs) subs.push_back(sb.s);
    ch->subs.clear();
    for (auto& x : ch->rends) { x.gop.clear(); x.gop_bytes = 0; }
  }
  { std::lock_guard<std::mutex> lk(ch->im); ch->iclosed = true; ch->iq.clear(); ch->iq_bytes = 0; }
  ch->icv.notify_all();
  for (auto& s : subs) s->finish("stream ended");
}

static std::shared_ptr<Msg> text_msg(const nlohmann::json& j) {
  auto m = std::make_shared<Msg>(); m->bytes = ws::encode(ws::Text, j.dump()); return m;
}

void Hub::on_piece(Channel& ch, int r, Piece& p) {
  std::lock_guard<std::mutex> lk(ch.m);
  auto& rd = ch.rends[r];
  if (p.kind == Piece::Init) {
    rd.mime = std::string("video/mp4; codecs=\"") + rd.split.codecs() + "\"";
    auto init = std::make_shared<Msg>(); init->bytes = ws::encode(ws::Binary, p.data); init->rend = r;
    rd.init = init;
    for (auto& o : ch.rends)                                          // one SourceBuffer plays every rung, so every rung must announce the same codecs
      if (&o != &rd && !o.mime.empty() && o.mime != rd.mime && ch.error.empty()) ch.error = "warning: rungs use different codec strings, quality switching may fail (" + o.mime + " vs " + rd.mime + ")";
    if (!rd.inited) { rd.inited = true; if (++ch.inited == (int)ch.rends.size()) ch.state = 1; }   // live once EVERY rung can start
    return;
  }
  if (p.key) ++rd.gop_idx;
  // announce frame + fragment frame in ONE message: the player times announce -> end of fragment = this fragment's transfer time (its ABR input)
  nlohmann::json ann = {{"t", "frag"}, {"n", p.data.size()}, {"l", r}, {"k", p.key ? 1 : 0}};
  auto m = std::make_shared<Msg>();
  m->bytes = ws::encode(ws::Text, ann.dump()) + ws::encode(ws::Binary, p.data);
  m->media = true; m->key = p.key; m->rend = r; m->gop = rd.gop_idx;
  ch.bytes += p.data.size();
  if (r == 0) ++ch.fragments;
  if (p.key) { rd.gop.clear(); rd.gop_bytes = 0; }
  if (rd.gop_bytes + m->bytes.size() > kGopCap) { rd.gop.clear(); rd.gop_bytes = 0; }   // pathological stream: late joiners wait for the next keyframe
  else { rd.gop.push_back(m); rd.gop_bytes += m->bytes.size(); }

  for (auto& sb : ch.subs) {
    if (sb.pending >= 0 && sb.pending != sb.level) {                 // a rung change is under way
      if (r == sb.level) {
        if (p.key && m->gop > sb.cur_gop) sb.hold = true;            // the old rung reached the next GOP: send nothing more of it ...
        if (sb.hold) continue;
      } else if (r == sb.pending) {                                  // ... and start the new rung at ITS keyframe of that same GOP
        if (p.key && m->gop > sb.cur_gop && ch.rends[r].init) {
          sb.s->push(text_msg({{"type", "level"}, {"level", r}}));
          sb.s->push(ch.rends[r].init);                              // new init segment: the player appends it, then the fragments follow
          sb.level = r; sb.pending = -1; sb.hold = false; sb.cur_gop = m->gop;
          sb.s->push(m);
        }
        continue;
      } else continue;
    } else {
      if (r != sb.level) continue;
      if (p.key) sb.cur_gop = m->gop;
    }
    sb.s->push(m);
  }
}

// ---- browser ingest: bytes from the broadcaster's WebSocket go through a bounded queue to ffmpeg's stdin
void Hub::writer_loop(std::shared_ptr<Channel> ch) {
  for (;;) {
    std::string chunk;
    {
      std::unique_lock<std::mutex> lk(ch->im);
      ch->icv.wait(lk, [&] { return !ch->iq.empty() || ch->iclosed; });
      if (ch->iq.empty()) break;                                    // closed and drained
      chunk = std::move(ch->iq.front()); ch->iq.pop_front(); ch->iq_bytes -= chunk.size();
    }
    size_t off = 0;
    while (off < chunk.size()) {
      ssize_t n = ::write(ch->in_fd, chunk.data() + off, chunk.size() - off);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { off = chunk.size(); { std::lock_guard<std::mutex> lk(ch->im); ch->iclosed = true; ch->iq.clear(); ch->iq_bytes = 0; } break; }   // ffmpeg is gone
      off += (size_t)n;
    }
  }
  ::close(ch->in_fd); ch->in_fd = -1;                               // EOF to ffmpeg: it flushes the last fragment and exits
}

bool Hub::attach_ingest(const std::string& id, std::string& err) {
  auto ch = find(id);
  if (!ch || ch->state.load() == 2) { err = "no such channel"; return false; }
  if (ch->source != "browser") { err = "this channel is not a browser channel"; return false; }
  std::lock_guard<std::mutex> lk(ch->m);
  if (ch->ingest_attached) { err = "a broadcaster is already connected"; return false; }
  ch->ingest_attached = true;
  return true;
}

void Hub::detach_ingest(const std::string& id) {
  auto ch = find(id);
  if (!ch) return;
  { std::lock_guard<std::mutex> lk(ch->m); ch->ingest_attached = false; }
  { std::lock_guard<std::mutex> lk(ch->im); ch->iclosed = true; }
  ch->icv.notify_all();
}

bool Hub::ingest(const std::string& id, std::string&& data) {
  auto ch = find(id);
  if (!ch) return false;
  {
    std::lock_guard<std::mutex> lk(ch->im);
    if (ch->iclosed || ch->iq_bytes + data.size() > kIngestCap) return false;
    ch->iq_bytes += data.size(); ch->iq.push_back(std::move(data));
  }
  ch->icv.notify_one();
  return true;
}

// ---- viewers
Hub::Join Hub::subscribe(const std::string& id, const std::shared_ptr<Subscriber>& s, int max_level, int start_level) {
  auto ch = find(id);
  if (!ch) return Join::NoChannel;
  std::lock_guard<std::mutex> lk(ch->m);
  if (ch->state.load() != 1) return Join::NotLive;
  if ((int)ch->subs.size() >= max_viewers_) return Join::Full;
  const int top = (int)ch->rends.size() - 1;
  const int cap = std::clamp(max_level, 0, top), level = std::clamp(start_level, 0, cap);
  nlohmann::json lad = nlohmann::json::array();
  for (auto& g : ladder()) lad.push_back({{"height", g.height}, {"kbps", g.kbps}});
  s->push(text_msg({{"type", "hello"}, {"channel", ch->id}, {"title", ch->title}, {"mime", ch->rends[0].mime}, {"ladder", lad},
                    {"level", level}, {"max_level", cap}, {"seg_s", 1.0}}));
  auto& rd = ch->rends[level];
  s->push(rd.init);
  for (auto& g : rd.gop) s->push(g);                                // replay from the last keyframe: the decoder can start at once
  Channel::Sub sb; sb.s = s; sb.level = level; sb.max_level = cap; sb.cur_gop = rd.gop_idx;
  ch->subs.push_back(std::move(sb));                                // same lock as publishing: no fragment is missed or reordered
  return Join::Ok;
}

bool Hub::request_level(const std::string& id, const Subscriber* s, int level) {
  auto ch = find(id);
  if (!ch) return false;
  std::lock_guard<std::mutex> lk(ch->m);
  for (auto& sb : ch->subs) {
    if (sb.s.get() != s) continue;
    level = std::clamp(level, 0, std::min(sb.max_level, (int)ch->rends.size() - 1));
    if (level == sb.level) { sb.pending = -1; sb.hold = false; }    // asked to stay (or to go back): cancel any change under way
    else sb.pending = level;
    return true;
  }
  return false;
}

void Hub::unsubscribe(const std::string& id, const Subscriber* s) {
  auto ch = find(id);
  if (!ch) return;
  std::lock_guard<std::mutex> lk(ch->m);
  ch->subs.erase(std::remove_if(ch->subs.begin(), ch->subs.end(), [&](const Channel::Sub& x) { return x.s.get() == s; }), ch->subs.end());
}

// ---- control
bool Hub::stop(const std::string& id) {
  auto ch = find(id);
  if (!ch) return false;
  if (ch->state.load() != 2) {
    ch->cancel = true;
    { std::lock_guard<std::mutex> lk(ch->im); ch->iclosed = true; }
    ch->icv.notify_all();
    if (ch->aux_pid > 0) ::kill(ch->aux_pid, SIGKILL);
    if (ch->pid > 0) ::kill(ch->pid, SIGTERM);
  }
  return true;
}

std::vector<ChannelInfo> Hub::list() {
  reap(false);
  std::vector<std::shared_ptr<Channel>> all;
  { std::lock_guard<std::mutex> lk(m_); for (auto& kv : channels_) all.push_back(kv.second); }
  std::vector<ChannelInfo> out;
  for (auto& ch : all) {
    ChannelInfo i; i.id = ch->id; i.title = ch->title; i.source = ch->source; i.started_ms = ch->started_ms;
    int st = ch->state.load();
    i.state = st == 0 ? "starting" : st == 1 ? "live" : "ended";
    i.bytes = ch->bytes; i.fragments = ch->fragments;
    {
      std::lock_guard<std::mutex> lk(ch->m);
      i.viewers = (int)ch->subs.size(); i.mime = ch->rends[0].mime; i.error = ch->error;
      i.viewers_by_level.assign(ch->rends.size(), 0);
      for (auto& sb : ch->subs) ++i.viewers_by_level[sb.level];
    }
    out.push_back(std::move(i));
  }
  return out;
}

bool Hub::info(const std::string& id, ChannelInfo& out) {
  for (auto& i : list()) if (i.id == id) { out = i; return true; }
  return false;
}

int Hub::total_viewers() { int n = 0; for (auto& i : list()) n += i.viewers; return n; }

// Join in this order: resolver (it starts the readers), writer, readers; then close the pipes.
void Hub::join_channel(Channel& ch) {
  if (ch.resolver.joinable()) ch.resolver.join();
  if (ch.writer.joinable()) ch.writer.join();
  for (auto& r : ch.rends) { if (r.reader.joinable()) r.reader.join(); if (r.out_fd >= 0) { ::close(r.out_fd); r.out_fd = -1; } }
}

// Join the threads of channels that ended (kept visible for a while so the admin can read the error).
void Hub::reap(bool all) {
  std::vector<std::shared_ptr<Channel>> dead;
  {
    std::lock_guard<std::mutex> lk(m_);
    long long now = unix_ms();
    for (auto it = channels_.begin(); it != channels_.end();) {
      auto& ch = it->second;
      if (ch->state.load() == 2 && (all || now - ch->ended_ms.load() > kEndedKeepMs)) { dead.push_back(ch); it = channels_.erase(it); } else ++it;
    }
    for (auto& g : graveyard_) dead.push_back(g);
    graveyard_.clear();
  }
  for (auto& ch : dead) join_channel(*ch);
}

void Hub::stop_all() {
  std::vector<std::shared_ptr<Channel>> all;
  {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& kv : channels_) all.push_back(kv.second);
    for (auto& g : graveyard_) all.push_back(g);
  }
  for (auto& ch : all) {
    { std::lock_guard<std::mutex> lk(ch->im); ch->iclosed = true; }
    ch->icv.notify_all();
    ch->cancel = true;
    if (ch->aux_pid > 0) ::kill(ch->aux_pid, SIGKILL);
    if (ch->state.load() != 2 && ch->pid > 0) ::kill(ch->pid, SIGKILL);   // shutting down: no need to flush
  }
  for (auto& ch : all) join_channel(*ch);
  std::lock_guard<std::mutex> lk(m_);
  channels_.clear(); graveyard_.clear();
}

}  // namespace live
