// SQLite metrics store (E4 - DBMS). All writes go through ONE writer thread:
// workers/handlers push rows into a bounded queue and never touch SQLite directly.
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "auth.hpp"

struct sqlite3;
struct sqlite3_stmt;

struct ReqRow {
  std::string session, tier;
  int client = 0, seg = 0, cache_hit = 0, status = 0, experiment_id = 0;
  std::string rendition;
  double queued_ms = 0, start_ms = 0, end_ms = 0;
  long long bytes = 0;
};
struct EventRow {
  std::string session, type;
  int client = 0, level = 0, experiment_id = 0;
  int seg = -1;        // chunk number (-1 = unknown / not a chunk event)
  int cache_hit = 0;   // 1 if the server answered this chunk from its cache
  double t = 0, kbps = 0, buffer_s = 0, value = 0;
};
struct SessionRow {
  std::string session, tier, video;
  int client = 0, experiment_id = 0, switches = 0, segments = 0;
  double qoe = 0, avg_kbps = 0, rebuf_s = 0, rebuf_ratio = 0, startup_ms = 0;
};
using Row = std::variant<ReqRow, EventRow, SessionRow>;

class DbWriter {
 public:
  explicit DbWriter(const std::string& path, size_t queue_cap = 20000);
  ~DbWriter();
  bool ok() const { return db_ != nullptr; }
  void push(Row r);   // never blocks: if the queue is full the oldest row is dropped
  void flush();       // wait until everything queued so far is committed
  bool flush_for(int timeout_ms);  // same, but gives up after the timeout (used by the web APIs)
  void stop();
  uint64_t dropped() const { return dropped_; }
  uint64_t written() const { return written_; }
  uint64_t failed() const { return failed_; }   // rows SQLite refused (for example an unknown experiment id)

  // Accounts (login). Passwords are stored only as salted PBKDF2 hashes.
  int user_create(const auth::User& u);                       // returns the new user id, 0 if the username exists
  bool user_get(const std::string& username, auth::User& out);
  bool user_set_plan(const std::string& username, const std::string& plan, int* uid = nullptr);
  std::string users_json();                                   // id, username, role, plan (never the hash)
  int session_client(const std::string& session_id);          // owner client id of a session, -1 if unknown

  int begin_experiment(const std::string& abr, const std::string& policy, int n_clients,
                       const std::string& trace, int seed);
  void end_experiment(int id);
  std::string experiments_json();
  // Client dashboard (read side): a viewer's recent sessions, and the timeline of one session.
  std::string sessions_json(int client_id, int limit = 30);
  std::string session_events_json(const std::string& session_id);

 private:
  void run();
  void write_batch(std::deque<Row>& batch);
  bool exec(const char* sql);

  sqlite3* db_ = nullptr;
  sqlite3_stmt *st_req_ = nullptr, *st_ev_ = nullptr, *st_ses_ = nullptr, *st_stub_ = nullptr;
  std::mutex dbm_;                         // protects the sqlite connection
  std::mutex qm_;                          // protects the queue
  std::condition_variable qcv_, flush_cv_;
  std::deque<Row> q_;
  size_t cap_;
  size_t inflight_ = 0;
  bool stop_ = false;
  std::atomic<uint64_t> dropped_{0}, written_{0}, failed_{0};
  std::thread th_;
};
