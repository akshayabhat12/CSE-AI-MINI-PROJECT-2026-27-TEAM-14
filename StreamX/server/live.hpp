// Live streaming hub (E1 Operating Systems + E2 Networks).
//
//   source (browser MediaRecorder over wss, or a server test pattern)
//        -> ffmpeg (H.264/AAC, a keyframe every second, fragmented MP4 on stdout)
//        -> Mp4Splitter cuts the byte stream into  [init segment]  and  [moof+mdat fragments]
//        -> Channel keeps "init" and the current GOP (everything since the last video keyframe)
//        -> every fragment is framed ONCE as a WebSocket message and pushed to each Subscriber (viewer)
//
// A late viewer receives hello + init + the current GOP, so its decoder starts at a keyframe. A Subscriber's push() must never
// block: the server gives each viewer a bounded queue and drops it forward to the next keyframe when it cannot keep up.
#pragma once
#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace live {

// ------------------------------------------------------------------ fragmented-MP4 splitter (pure, unit-tested)
struct Piece {
  enum Kind { Init, Fragment } kind = Init;
  std::string data;        // Init: ftyp+moov. Fragment: one moof+mdat pair, byte-exact
  bool key = false;        // Fragment only: it is the video track and starts with a sync (key) sample
};

class Mp4Splitter {
 public:
  // Feed bytes as they arrive; complete pieces are appended to `out`. Returns false if the stream is not valid fragmented MP4
  // (then error() says why and nothing more is accepted).
  bool feed(const char* p, size_t n, std::vector<Piece>& out);
  const std::string& error() const { return err_; }
  const std::string& codecs() const { return codecs_; }     // e.g. "avc1.4d401f,mp4a.40.2" once the init segment is complete
  int video_track() const { return video_track_; }
 private:
  bool fail(const std::string& m) { err_ = m; return false; }
  void parse_init();
  bool moof_is_key(const std::string& moof, int& track) const;
  std::string buf_, init_, moof_, err_, codecs_;
  bool have_init_ = false;
  int video_track_ = -1;
};

// ------------------------------------------------------------------ hub
struct Msg {                    // one WebSocket message, already framed (shared by every viewer)
  std::string bytes;            // a fragment is [text "announce" frame][binary fragment frame]: one write, always in this order
  bool media = false;           // droppable fragment (control messages and the init segment are never dropped)
  bool key = false;             // fragment that starts a GOP: a viewer that fell behind may resume here
  int rend = -1, gop = -1;      // which ladder rung it belongs to, and its GOP number (the same number on every rung: keyframes are aligned)
};

// The quality ladder: one ffmpeg makes every rung from the same source, with the same keyframe times, so a viewer can change rung
// at any keyframe. Level 0 is the lowest (this is the order the ABR code expects: ascending bitrate).
struct Rung { int height; int kbps; };
const std::vector<Rung>& ladder();
using MsgPtr = std::shared_ptr<const Msg>;

struct Subscriber {
  virtual ~Subscriber() = default;
  virtual void push(const MsgPtr& m) = 0;                    // must not block
  virtual void finish(const std::string& reason) = 0;        // the channel ended: send a close frame
};

struct ChannelInfo {
  std::string id, title, source, state, error, mime;         // state: starting | live | ended
  int viewers = 0;
  std::vector<int> viewers_by_level;                         // how many viewers watch each rung
  long long started_ms = 0;                                  // unix ms
  uint64_t bytes = 0, fragments = 0;
};

class Hub {
 public:
  Hub(std::string ffmpeg = "ffmpeg", int max_channels = 4, int max_viewers = 500);
  ~Hub();
  // source: "test" (moving test pattern + tone made by ffmpeg), "browser" (waits for a broadcaster on /ws/ingest/<id>) or
  // "url" (pull a live link: an http(s) HLS/MP4 address, or a YouTube page address that yt-dlp turns into one)
  bool start(const std::string& id, const std::string& title, const std::string& source, std::string& err, const std::string& url = "");
  void set_ytdlp(std::string path) { ytdlp_ = std::move(path); }
  void set_allow_private_urls(bool v) { allow_private_ = v; }   // tests only: links to loopback / LAN addresses are refused by default
  bool stop(const std::string& id);
  void stop_all();                                           // shutdown: kill every encoder, join every thread
  std::vector<ChannelInfo> list();
  bool info(const std::string& id, ChannelInfo& out);
  int total_viewers();

  enum class Join { Ok, NoChannel, NotLive, Full };
  // max_level: highest rung this viewer may use (plan limit); start_level: rung it starts on.
  Join subscribe(const std::string& id, const std::shared_ptr<Subscriber>& s, int max_level = 1000, int start_level = 0);
  // The viewer's ABR asks for another rung. The change happens at the next keyframe of the new rung (clamped to max_level).
  bool request_level(const std::string& id, const Subscriber* s, int level);
  void unsubscribe(const std::string& id, const Subscriber* s);

  // browser ingest: one broadcaster per channel; its disconnect ends the stream
  bool attach_ingest(const std::string& id, std::string& err);
  void detach_ingest(const std::string& id);
  bool ingest(const std::string& id, std::string&& data);    // false = encoder cannot keep up / channel gone

  static bool valid_id(const std::string& id);

 private:
  struct Channel;
  std::shared_ptr<Channel> find(const std::string& id);
  void reap(bool all);
  void reader_loop(std::shared_ptr<Channel> ch, int rend);
  void writer_loop(std::shared_ptr<Channel> ch);
  void start_readers(const std::shared_ptr<Channel>& ch);
  void join_channel(Channel& ch);
  void url_loop(std::shared_ptr<Channel> ch);                // "url" source: resolve, start ffmpeg, then read like any other source
  bool spawn_ffmpeg(Channel& ch, std::string& err);
  bool resolve_url(Channel& ch, std::string& media_url, std::string& err);
  bool host_allowed(const std::string& host, std::string& err) const;
  void fail_channel(Channel& ch, const std::string& why);
  void on_piece(Channel& ch, int rend, Piece& p);
  std::vector<std::string> ffmpeg_args(const Channel& ch) const;

  std::string ffmpeg_, ytdlp_ = "yt-dlp";
  bool allow_private_ = false;
  int max_channels_, max_viewers_;
  std::mutex m_;
  std::map<std::string, std::shared_ptr<Channel>> channels_;
  std::vector<std::shared_ptr<Channel>> graveyard_;          // finished channels waiting for their threads to be joined
};

}  // namespace live
