// Video library: add new videos from the Server Dashboard.
//
//   browser --POST /api/videos/upload (raw file, streamed to disk)--> source_videos/<id>.<ext>
//   server  --runs tools/encode.sh (ffmpeg)--> media/hls/<id>/... + media/posters/<id>.jpg
//           ffmpeg's own output is copied live to THIS terminal (stderr) and also read for the progress bar
//   server  --adds the video to media/titles.json--> it appears on the Overview page
//
// Safety: only localhost may upload (or anybody with --admin-token), file types are whitelisted, the id is
// a plain slug, ffmpeg is started with an argument list (no shell string), one encode runs at a time.
#include "server.hpp"

#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

extern char** environ;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

bool send_all_fd(int fd, const char* p, size_t n) {
  while (n) {
    ssize_t k = ::send(fd, p, n, MSG_NOSIGNAL);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    p += k; n -= (size_t)k;
  }
  return true;
}

std::string url_decode(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
      o += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16); i += 2;
    } else o += s[i];
  }
  return o;
}

std::string clean_text(const std::string& in, size_t max_len) {
  std::string o;
  for (unsigned char c : in) o += (c < 0x20 || c == 0x7f) ? ' ' : (char)c;      // no control characters
  size_t a = o.find_first_not_of(' '), b = o.find_last_not_of(' ');
  o = a == std::string::npos ? "" : o.substr(a, b - a + 1);
  if (o.size() > max_len) {                                                      // cut, but never in the middle of a UTF-8 character
    o.resize(max_len);
    while (!o.empty() && ((unsigned char)o.back() & 0xC0) == 0x80) o.pop_back();
    if (!o.empty() && (unsigned char)o.back() >= 0xC0) o.pop_back();
  }
  return o;
}

std::string slugify(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) && c < 128) o += (char)std::tolower(c);
    else if (!o.empty() && o.back() != '-') o += '-';
  }
  while (!o.empty() && o.back() == '-') o.pop_back();
  if (o.size() > 40) o.resize(40);
  while (!o.empty() && o.back() == '-') o.pop_back();
  return o.empty() ? "video" : o;
}

bool vid_ok(const std::string& id) {
  if (id.empty() || id.size() > 40) return false;
  for (unsigned char c : id) if (!(std::islower(c) || std::isdigit(c) || c == '-' || c == '_')) return false;
  return true;
}

bool ext_ok(const std::string& e) {
  static const char* ok[] = {"mp4", "mkv", "mov", "avi", "webm", "m4v", "mpg", "mpeg", "flv", "wmv", "ts"};
  for (auto* x : ok) if (e == x) return true;
  return false;
}

long long epoch_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// titles.json helpers. A missing file is an empty list; a file that exists but is not a JSON list is an error
// (we never overwrite it, so a typo in a hand-edited file cannot wipe the library).
bool read_titles(const std::string& path, json& out) {
  std::ifstream f(path);
  if (!f) { out = json::array(); return true; }
  json j = json::parse(f, nullptr, false);
  if (j.is_discarded() || !j.is_array()) return false;
  out = std::move(j);
  return true;
}
bool write_json_atomic(const std::string& path, const json& j) {
  std::string tmp = path + ".tmp";
  { std::ofstream f(tmp, std::ios::trunc); if (!f) return false; f << j.dump(1) << "\n"; if (!f) return false; }
  std::error_code ec; fs::rename(tmp, path, ec);
  return !ec;
}

}  // namespace

// ------------------------------------------------------------------ access control
std::string Server::admin_error(int fd, const http::Request& rq) const {
  if (cfg_.auth) {   // login on: only a signed-in admin (or the admin token if one is set) may change the library, never "localhost"
    if (identify(rq).role == "admin") return "";
    if (!cfg_.admin_token.empty() && auth::ct_equal(rq.header("x-admin-token"), cfg_.admin_token)) return "";
    return "sign in as admin to manage videos";
  }
  if (!cfg_.admin_token.empty()) {
    std::string t = rq.header("x-admin-token");
    unsigned diff = t.size() == cfg_.admin_token.size() ? 0 : 1;                // constant-time compare
    for (size_t i = 0; i < t.size() && i < cfg_.admin_token.size(); ++i) diff |= (unsigned char)(t[i] ^ cfg_.admin_token[i]);
    return diff == 0 ? "" : "wrong or missing admin token";
  }
  sockaddr_in a{}; socklen_t l = sizeof a;
  if (::getpeername(fd, (sockaddr*)&a, &l) == 0 && a.sin_family == AF_INET && (ntohl(a.sin_addr.s_addr) >> 24) == 127) return "";
  return "adding videos is allowed from this computer only; start the server with --admin-token to allow others";
}
bool Server::admin_ok(int fd, const http::Request& rq, bool ka) {
  std::string e = admin_error(fd, rq);
  if (e.empty()) return true;
  reply_json(fd, 403, {{"error", e}}, ka);
  return false;
}

// ------------------------------------------------------------------ small helpers on shared state
void Server::job_update(int job_id, const std::function<void(VideoJob&)>& f) {
  std::lock_guard<std::mutex> lk(jobs_m_);
  for (auto& j : jobs_) if (j.job == job_id) { f(j); return; }
}

// Caller holds jobs_m_. Returns an id that is not used by a video, a folder or a running job.
std::string Server::unique_video_id(const std::string& wanted) {
  json titles = json::array();
  { std::lock_guard<std::mutex> lk(titles_m_); read_titles(cfg_.root + "/media/titles.json", titles); }
  auto taken = [&](const std::string& id) {
    if (fs::exists(cfg_.root + "/media/hls/" + id)) return true;
    for (auto& t : titles) if (t.value("id", "") == id) return true;
    for (auto& j : jobs_) if (j.id == id && j.state != "failed") return true;
    return false;
  };
  std::string id = wanted;
  for (int n = 2; taken(id) && n < 1000; ++n) {
    std::string suffix = "-" + std::to_string(n);
    id = wanted.substr(0, 40 - suffix.size()) + suffix;
  }
  return id;
}

bool Server::titles_add(const json& entry) {
  std::lock_guard<std::mutex> lk(titles_m_);
  std::string path = cfg_.root + "/media/titles.json";
  json t;
  if (!read_titles(path, t)) return false;
  t.push_back(entry);
  return write_json_atomic(path, t);
}

bool Server::titles_remove(const std::string& id) {
  std::lock_guard<std::mutex> lk(titles_m_);
  std::string path = cfg_.root + "/media/titles.json";
  json t;
  if (!read_titles(path, t)) return false;
  json keep = json::array();
  for (auto& e : t) if (e.value("id", "") != id) keep.push_back(e);
  return write_json_atomic(path, keep);
}

// ------------------------------------------------------------------ GET /api/videos
bool Server::api_videos(int fd, const http::Request& rq, bool ka) {
  json titles = json::array();
  { std::lock_guard<std::mutex> lk(titles_m_); read_titles(cfg_.root + "/media/titles.json", titles); }
  json jobs = json::array();
  {
    std::lock_guard<std::mutex> lk(jobs_m_);
    for (auto it = jobs_.rbegin(); it != jobs_.rend(); ++it)
      jobs.push_back({{"job", it->job}, {"id", it->id}, {"title", it->title}, {"state", it->state}, {"stage", it->stage},
                      {"percent", it->percent}, {"message", it->message}, {"started_ms", it->started_ms}});
  }
  return reply_json(fd, 200, {{"videos", titles}, {"jobs", jobs}, {"ffmpeg", ffmpeg_ok_}, {"needs_token", !cfg_.admin_token.empty()},
                              {"can_manage", admin_error(fd, rq).empty()}, {"max_upload_mb", cfg_.max_upload_mb}}, ka);
}

// ------------------------------------------------------------------ POST /api/videos/delete
bool Server::api_video_delete(int fd, const http::Request& rq, bool ka) {
  if (!admin_ok(fd, rq, ka)) return true;
  json j = json::parse(rq.body, nullptr, false);
  std::string id = (j.is_object() && j.contains("id") && j["id"].is_string()) ? j["id"].get<std::string>() : "";
  if (!vid_ok(id)) return reply_json(fd, 400, {{"error", "bad video id"}}, ka);
  {
    std::lock_guard<std::mutex> lk(jobs_m_);
    for (auto& jb : jobs_) if (jb.id == id && (jb.state == "uploading" || jb.state == "queued" || jb.state == "encoding"))
      return reply_json(fd, 409, {{"error", "this video is still being processed"}}, ka);
  }
  std::error_code ec;
  bool had_dir = fs::exists(cfg_.root + "/media/hls/" + id, ec);
  if (!titles_remove(id)) return reply_json(fd, 500, {{"error", "media/titles.json could not be updated"}}, ka);
  fs::remove_all(cfg_.root + "/media/hls/" + id, ec);
  fs::remove(cfg_.root + "/media/posters/" + id + ".jpg", ec);
  size_t dropped = cache_.erase_prefix("/hls/" + id + "/");
  std::cerr << "[streamx] video '" << id << "' deleted" << (had_dir ? "" : " (it had no files)") << ", " << dropped << " cached chunks dropped\n";
  return reply_json(fd, 200, {{"deleted", id}}, ka);
}

// ------------------------------------------------------------------ POST /api/videos/upload
// The body is the raw video file. Metadata comes in headers (URL-encoded): X-Filename, X-Title, X-Genre, X-Description.
void Server::handle_upload(int fd, std::string& buf) {
  auto fail = [&](int code, const std::string& msg) {
    reply_json(fd, code, {{"error", msg}}, false);
    ::shutdown(fd, SHUT_WR);                       // let the browser finish sending (bounded), so it can read our answer
    char t[65536]; size_t drained = 0;
    while (drained < (32u << 20)) { ssize_t n = ::recv(fd, t, sizeof t, 0); if (n <= 0) break; drained += (size_t)n; }
  };
  auto pr = http::parse_request(buf, cfg_.max_header, 0, true);
  if (pr.status != http::ParseStatus::Ok) { ++stats_.bad_requests; fail(400, "bad request"); return; }
  const http::Request& rq = pr.req;
  if (std::string e = admin_error(fd, rq); !e.empty()) { fail(403, e); return; }
  if (!ffmpeg_ok_) { fail(503, "ffmpeg is not installed on the server"); return; }
  if (rq.content_length == 0) { fail(400, "the file is empty"); return; }
  if (rq.content_length > (size_t)cfg_.max_upload_mb * 1024 * 1024) { fail(413, "the file is larger than the limit of " + std::to_string(cfg_.max_upload_mb) + " MB"); return; }

  std::string fname = url_decode(rq.header("x-filename"));
  size_t sl = fname.find_last_of("/\\");
  if (sl != std::string::npos) fname = fname.substr(sl + 1);
  size_t dot = fname.find_last_of('.');
  std::string ext = dot == std::string::npos ? "" : fname.substr(dot + 1), stem = dot == std::string::npos ? fname : fname.substr(0, dot);
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
  if (!ext_ok(ext)) { fail(415, "unsupported file type (use mp4, mkv, mov, avi, webm, m4v, mpg, flv or wmv)"); return; }

  std::string title = clean_text(url_decode(rq.header("x-title")), 80);
  if (title.empty()) title = clean_text(stem, 80);
  if (title.empty()) title = "Untitled video";
  std::string genre = clean_text(url_decode(rq.header("x-genre")), 40);
  if (genre.empty()) genre = "Uploads";
  std::string desc = clean_text(url_decode(rq.header("x-description")), 300);

  VideoJob job;
  job.title = title; job.genre = genre; job.description = desc; job.state = "uploading"; job.stage = "Uploading";
  job.started_ms = epoch_ms();
  {
    std::lock_guard<std::mutex> lk(jobs_m_);
    job.id = unique_video_id(slugify(title));
    job.job = next_job_++;
    job.src = cfg_.root + "/source_videos/" + job.id + "." + ext;
    jobs_.push_back(job);
    while (jobs_.size() > 20) {                      // keep only the latest 20 jobs
      auto it = std::find_if(jobs_.begin(), jobs_.end(), [](const VideoJob& j) { return j.state == "done" || j.state == "failed"; });
      if (it == jobs_.end()) break;
      jobs_.erase(it);
    }
  }
  const int jid = job.job;
  std::error_code ec;
  fs::create_directories(cfg_.root + "/source_videos", ec);
  std::string part = job.src + ".part";
  std::ofstream out(part, std::ios::binary | std::ios::trunc);
  if (!out) { job_update(jid, [](VideoJob& j) { j.state = "failed"; j.message = "cannot write to source_videos/"; }); fail(500, "the server cannot write to source_videos/"); return; }

  if (rq.header("expect") == "100-continue") send_all_fd(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
  std::cerr << "[streamx] upload started: '" << title << "' (" << rq.content_length / 1024 / 1024 << " MB) -> id '" << job.id << "'\n";

  size_t got = 0, want = rq.content_length;
  auto give_up = [&](const std::string& why) {
    out.close(); fs::remove(part, ec);
    job_update(jid, [&](VideoJob& j) { j.state = "failed"; j.message = why; });
    std::cerr << "[streamx] upload '" << job.id << "' failed: " << why << "\n";
  };
  {
    size_t have = std::min(buf.size() - pr.consumed, want);   // body bytes that arrived together with the headers
    out.write(buf.data() + pr.consumed, (std::streamsize)have); got += have;
    buf.clear(); buf.shrink_to_fit();
  }
  std::vector<char> tmp(1 << 16);
  size_t last_pct = 101;
  while (got < want) {
    if (stopping_) { give_up("server is shutting down"); return; }
    ssize_t n = ::recv(fd, tmp.data(), std::min(tmp.size(), want - got), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { give_up(n == 0 ? "connection closed before the upload finished" : "upload stalled (no data for 10 seconds)"); return; }
    out.write(tmp.data(), n); got += (size_t)n;
    if (!out) { give_up("disk full or not writable"); fail(507, "the server ran out of disk space"); return; }
    size_t pct = got * 100 / want;
    if (pct != last_pct && pct % 10 == 0) { last_pct = pct; std::cerr << "[streamx] upload '" << job.id << "': " << pct << "%\n"; }
  }
  out.close();
  fs::rename(part, job.src, ec);
  if (ec) { give_up("could not store the file"); fail(500, "could not store the file"); return; }
  job_update(jid, [](VideoJob& j) { j.state = "queued"; j.stage = "Waiting for the encoder"; });
  std::cerr << "[streamx] upload finished: " << job.src << "\n";

  { std::lock_guard<std::mutex> lk(jt_m_); job_threads_.emplace_back([this, jid] { run_job(jid); }); }
  reply_json(fd, 202, {{"job", jid}, {"id", job.id}, {"title", title}}, false);
}

// ------------------------------------------------------------------ the ffmpeg run
void Server::run_job(int jid) {
  std::lock_guard<std::mutex> one_at_a_time(enc_m_);   // ffmpeg uses all CPU cores: encode one video at a time
  VideoJob j;
  { std::lock_guard<std::mutex> lk(jobs_m_); bool f = false; for (auto& x : jobs_) if (x.job == jid) { j = x; f = true; } if (!f) return; }
  std::error_code ec;
  auto fail_job = [&](const std::string& why) {
    fs::remove_all(cfg_.root + "/media/hls/" + j.id, ec);
    fs::remove(cfg_.root + "/media/posters/" + j.id + ".jpg", ec);
    fs::remove(j.src, ec);
    job_update(jid, [&](VideoJob& x) { x.state = "failed"; x.message = why; x.stage = "Failed"; });
    std::cerr << "[streamx] video '" << j.id << "' FAILED: " << why << "\n";
  };
  if (stopping_) { fail_job("server is shutting down"); return; }

  job_update(jid, [](VideoJob& x) { x.state = "encoding"; x.stage = "Starting ffmpeg"; x.percent = 1; });
  std::cerr << "[streamx] ---- encoding '" << j.id << "' with ffmpeg (output below) ----\n";

  int pfd[2];
  if (::pipe(pfd) != 0) { fail_job("cannot create a pipe"); return; }
  ::fcntl(pfd[0], F_SETFD, FD_CLOEXEC); ::fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

  std::string root = fs::absolute(cfg_.root, ec).lexically_normal().string();
  while (root.size() > 1 && root.back() == '/') root.pop_back();
  std::vector<std::string> env;
  for (char** e = environ; *e; ++e) if (std::strncmp(*e, "STREAMX_ROOT=", 13) != 0) env.push_back(*e);
  env.push_back("STREAMX_ROOT=" + root);
  std::vector<char*> envp; for (auto& e : env) envp.push_back(e.data()); envp.push_back(nullptr);

  posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);      // the script's stdout and stderr (ffmpeg writes progress to stderr)
  posix_spawn_file_actions_adddup2(&fa, pfd[1], 2);      // go into our pipe; we copy everything to the terminal
  std::string script = cfg_.encode_script;
  const char* argv[] = {"bash", script.c_str(), j.src.c_str(), j.id.c_str(), nullptr};
  pid_t pid = 0;
  int rc = ::posix_spawnp(&pid, "bash", &fa, nullptr, (char* const*)argv, envp.data());
  posix_spawn_file_actions_destroy(&fa);
  ::close(pfd[1]);
  if (rc != 0) { ::close(pfd[0]); fail_job(std::string("cannot start ffmpeg: ") + std::strerror(rc)); return; }
  enc_pid_ = pid;

  // Copy ffmpeg's output byte-for-byte to the terminal (so its live "frame= ... time= ... speed=" line works) and
  // read it line by line for the progress bar.
  double dur = 0, t_in_stage = 0; int stage = 0;
  std::string line;
  auto handle_line = [&](const std::string& l) {
    if (l.rfind("[streamx] duration=", 0) == 0) { dur = std::atof(l.c_str() + 19); job_update(jid, [&](VideoJob& x) { x.duration_s = dur; }); return; }
    if (l.rfind("[streamx] stage=poster", 0) == 0) { job_update(jid, [](VideoJob& x) { x.stage = "Creating the poster image"; x.percent = 97; }); return; }
    if (l.rfind("[streamx] stage=", 0) == 0) {
      int k = std::atoi(l.c_str() + 16); stage = k; t_in_stage = 0;
      std::string q = l.size() > 20 ? l.substr(20) : "";
      job_update(jid, [&](VideoJob& x) { x.stage = "Encoding " + q + " (" + std::to_string(k) + " of 4)"; x.percent = std::max(x.percent, (k - 1) * 24.0 + 1); });
      return;
    }
    size_t p = l.find("time=");
    if (p != std::string::npos && stage > 0) {
      int h = 0, m = 0; double s = 0;
      if (std::sscanf(l.c_str() + p + 5, "%d:%d:%lf", &h, &m, &s) == 3) {
        t_in_stage = h * 3600.0 + m * 60.0 + s;
        double frac = dur > 0 ? std::min(1.0, t_in_stage / dur) : 0;
        job_update(jid, [&](VideoJob& x) { x.percent = std::max(x.percent, std::min(96.0, ((stage - 1) + frac) * 24.0)); });
      }
    }
  };
  char b[4096];
  for (;;) {
    ssize_t n = ::read(pfd[0], b, sizeof b);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    ssize_t off = 0;
    while (off < n) { ssize_t w = ::write(STDERR_FILENO, b + off, (size_t)(n - off)); if (w <= 0) break; off += w; }
    for (ssize_t i = 0; i < n; ++i) {
      if (b[i] == '\n' || b[i] == '\r') { if (!line.empty()) handle_line(line); line.clear(); }
      else if (line.size() < 4096) line += b[i];
    }
  }
  ::close(pfd[0]);
  int st = 0;
  while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  enc_pid_ = 0;
  int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
  std::cerr << "\n[streamx] ---- ffmpeg finished with exit code " << code << " ----\n";

  if (code != 0) { fail_job(stopping_ ? "server shut down during encoding" : "ffmpeg failed (exit code " + std::to_string(code) + "). Is this a valid video file?"); return; }
  if (!fs::exists(cfg_.root + "/media/hls/" + j.id + "/master.m3u8", ec)) { fail_job("encoding finished but no playlist was created"); return; }

  cache_.erase_prefix("/hls/" + j.id + "/");           // never serve chunks of an older video that had this id
  int secs = (int)(dur + 0.5);
  char dstr[32]; std::snprintf(dstr, sizeof dstr, "%d:%02d", secs / 60, secs % 60);
  if (secs >= 3600) std::snprintf(dstr, sizeof dstr, "%d:%02d:%02d", secs / 3600, (secs / 60) % 60, secs % 60);
  std::time_t tt = std::time(nullptr); std::tm lt{}; ::localtime_r(&tt, &lt);
  bool has_poster = fs::exists(cfg_.root + "/media/posters/" + j.id + ".jpg", ec);
  json entry = {{"id", j.id}, {"name", j.title}, {"genre", j.genre}, {"year", lt.tm_year + 1900}, {"duration", dstr},
                {"description", j.description.empty() ? "Uploaded video." : j.description},
                {"poster", has_poster ? "/posters/" + j.id + ".jpg" : ""}};
  if (!titles_add(entry)) { fail_job("media/titles.json could not be updated (is it valid JSON?)"); return; }
  fs::remove(j.src, ec);                                // the HLS copy is what gets played; free the disk space
  job_update(jid, [](VideoJob& x) { x.state = "done"; x.stage = "Ready to watch"; x.percent = 100; });
  std::cerr << "[streamx] video '" << j.id << "' is ready: http://localhost:" << port_ << "/watch.html?v=" << j.id << "\n";
}
