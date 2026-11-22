#include "db.hpp"

#include <sqlite3.h>

#include <ctime>

#include "nlohmann/json.hpp"

static const char* kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS experiments(
  experiment_id INTEGER PRIMARY KEY AUTOINCREMENT, abr TEXT, policy TEXT, n_clients INT,
  trace TEXT, seed INT, started_at TEXT, finished_at TEXT);
CREATE TABLE IF NOT EXISTS sessions(
  session_id TEXT PRIMARY KEY, client_id INT, tier TEXT, video TEXT,
  experiment_id INT REFERENCES experiments(experiment_id),
  qoe REAL, avg_kbps REAL, rebuf_s REAL, rebuf_ratio REAL, startup_ms REAL,
  switches INT, segments INT, created_at TEXT);
CREATE TABLE IF NOT EXISTS requests(
  id INTEGER PRIMARY KEY AUTOINCREMENT, experiment_id INT REFERENCES experiments(experiment_id),
  session_id TEXT REFERENCES sessions(session_id), client_id INT, tier TEXT, rendition TEXT, seg INT, queued_ms REAL, start_ms REAL, end_ms REAL,
  cache_hit INT, bytes INT, status INT);
CREATE TABLE IF NOT EXISTS playback_events(
  id INTEGER PRIMARY KEY AUTOINCREMENT, experiment_id INT REFERENCES experiments(experiment_id),
  session_id TEXT REFERENCES sessions(session_id), client_id INT, t REAL, type TEXT, level INT, kbps REAL, buffer_s REAL, value REAL,
  seg INT, cache_hit INT);
CREATE TABLE IF NOT EXISTS users(
  user_id INTEGER PRIMARY KEY AUTOINCREMENT, username TEXT NOT NULL UNIQUE, salt TEXT NOT NULL, hash TEXT NOT NULL,
  iterations INT NOT NULL, role TEXT NOT NULL CHECK(role IN ('viewer','admin')), plan TEXT NOT NULL CHECK(plan IN ('gold','silver')), created_at TEXT);
CREATE INDEX IF NOT EXISTS idx_req_exp ON requests(experiment_id);
CREATE INDEX IF NOT EXISTS idx_req_exp_tier ON requests(experiment_id, tier, start_ms);
CREATE INDEX IF NOT EXISTS idx_ev_session ON playback_events(session_id);
CREATE INDEX IF NOT EXISTS idx_ses_exp ON sessions(experiment_id);
CREATE INDEX IF NOT EXISTS idx_ses_client ON sessions(client_id);
)SQL";

static std::string iso_now() {
  char buf[32];
  std::time_t t = std::time(nullptr);
  std::tm tmv;
  gmtime_r(&t, &tmv);
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tmv);
  return buf;
}

DbWriter::DbWriter(const std::string& path, size_t queue_cap) : cap_(queue_cap) {
  if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
    if (db_) sqlite3_close(db_);
    db_ = nullptr;
    return;
  }
  exec("PRAGMA journal_mode=WAL;");
  exec("PRAGMA synchronous=NORMAL;");
  exec("PRAGMA foreign_keys=ON;");     // SQLite checks foreign keys only when this is on (per connection)
  if (!exec(kSchema)) { sqlite3_close(db_); db_ = nullptr; return; }
  // Old database files (made before seg/cache_hit existed): add the columns. Fails harmlessly if they exist.
  exec("ALTER TABLE playback_events ADD COLUMN seg INT;");
  exec("ALTER TABLE playback_events ADD COLUMN cache_hit INT;");
  sqlite3_prepare_v2(db_, "INSERT INTO requests(experiment_id,session_id,client_id,tier,rendition,seg,queued_ms,start_ms,end_ms,cache_hit,bytes,status) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)", -1, &st_req_, nullptr);
  sqlite3_prepare_v2(db_, "INSERT INTO playback_events(experiment_id,session_id,client_id,t,type,level,kbps,buffer_s,value,seg,cache_hit) VALUES(?,?,?,?,?,?,?,?,?,?,?)", -1, &st_ev_, nullptr);
  sqlite3_prepare_v2(db_, "INSERT INTO sessions(session_id,client_id,tier,video,experiment_id,qoe,avg_kbps,rebuf_s,rebuf_ratio,startup_ms,switches,segments,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?) "
      "ON CONFLICT(session_id) DO UPDATE SET client_id=excluded.client_id, tier=excluded.tier, video=excluded.video, experiment_id=excluded.experiment_id, "
      "qoe=excluded.qoe, avg_kbps=excluded.avg_kbps, rebuf_s=excluded.rebuf_s, rebuf_ratio=excluded.rebuf_ratio, startup_ms=excluded.startup_ms, "
      "switches=excluded.switches, segments=excluded.segments", -1, &st_ses_, nullptr);
  // A chunk request or event can arrive before the viewer's first summary: insert a placeholder session row so the foreign key
  // (requests.session_id / playback_events.session_id -> sessions.session_id) always holds. The summary later fills it in (UPSERT above).
  sqlite3_prepare_v2(db_, "INSERT OR IGNORE INTO sessions(session_id,client_id,tier,video,experiment_id,created_at) VALUES(?,?,?,?,?,?)", -1, &st_stub_, nullptr);
  th_ = std::thread([this] { run(); });
}

DbWriter::~DbWriter() { stop(); }

bool DbWriter::exec(const char* sql) {
  char* err = nullptr;
  int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
  if (err) sqlite3_free(err);
  return rc == SQLITE_OK;
}

void DbWriter::push(Row r) {
  if (!db_) return;
  {
    std::lock_guard<std::mutex> lk(qm_);
    if (q_.size() >= cap_) { q_.pop_front(); ++dropped_; }
    q_.push_back(std::move(r));
  }
  qcv_.notify_one();
}

void DbWriter::flush() {
  std::unique_lock<std::mutex> lk(qm_);
  qcv_.notify_one();
  flush_cv_.wait(lk, [&] { return q_.empty() && inflight_ == 0; });
}

bool DbWriter::flush_for(int timeout_ms) {
  std::unique_lock<std::mutex> lk(qm_);
  qcv_.notify_one();
  return flush_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return q_.empty() && inflight_ == 0; });
}

void DbWriter::stop() {
  {
    std::lock_guard<std::mutex> lk(qm_);
    if (stop_) return;
    stop_ = true;
  }
  qcv_.notify_all();
  if (th_.joinable()) th_.join();
  std::lock_guard<std::mutex> lk(dbm_);
  if (st_req_) sqlite3_finalize(st_req_);
  if (st_ev_) sqlite3_finalize(st_ev_);
  if (st_ses_) sqlite3_finalize(st_ses_);
  if (st_stub_) sqlite3_finalize(st_stub_);
  st_req_ = st_ev_ = st_ses_ = st_stub_ = nullptr;
  if (db_) { sqlite3_close(db_); db_ = nullptr; }
}

void DbWriter::run() {
  using namespace std::chrono_literals;
  for (;;) {
    std::deque<Row> batch;
    {
      std::unique_lock<std::mutex> lk(qm_);
      qcv_.wait_for(lk, 100ms, [&] { return stop_ || !q_.empty(); });
      while (!q_.empty() && batch.size() < 200) { batch.push_back(std::move(q_.front())); q_.pop_front(); }
      inflight_ = batch.size();
      if (batch.empty() && stop_) { flush_cv_.notify_all(); return; }
    }
    if (!batch.empty()) write_batch(batch);
    {
      std::lock_guard<std::mutex> lk(qm_);
      inflight_ = 0;
    }
    flush_cv_.notify_all();
  }
}

template <class... Ts> struct Overloaded : Ts... { using Ts::operator()...; };
template <class... Ts> Overloaded(Ts...) -> Overloaded<Ts...>;

void DbWriter::write_batch(std::deque<Row>& batch) {
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return;
  exec("BEGIN;");
  auto T = [](sqlite3_stmt* s, int i, const std::string& v) { sqlite3_bind_text(s, i, v.c_str(), -1, SQLITE_TRANSIENT); };
  // experiment_id 0 means "no experiment": store NULL, because a foreign key may be NULL but not 0.
  auto E = [](sqlite3_stmt* s, int i, int id) { if (id > 0) sqlite3_bind_int(s, i, id); else sqlite3_bind_null(s, i); };
  // session reference: empty id -> NULL; otherwise make sure the session row exists first
  auto S = [&](sqlite3_stmt* s, int i, const std::string& sid, int client, const std::string& tier, int exp) {
    if (sid.empty()) { sqlite3_bind_null(s, i); return; }
    sqlite3_reset(st_stub_);
    T(st_stub_, 1, sid); sqlite3_bind_int(st_stub_, 2, client); T(st_stub_, 3, tier); T(st_stub_, 4, "");
    E(st_stub_, 5, exp); T(st_stub_, 6, iso_now());
    sqlite3_step(st_stub_);
    T(s, i, sid);
  };
  auto run = [&](sqlite3_stmt* s) { if (sqlite3_step(s) == SQLITE_DONE) ++written_; else ++failed_; };
  for (auto& row : batch) {
    std::visit(Overloaded{
      [&](const ReqRow& r) {
        sqlite3_stmt* s = st_req_;
        sqlite3_reset(s);
        E(s, 1, r.experiment_id); S(s, 2, r.session, r.client, r.tier, r.experiment_id); sqlite3_bind_int(s, 3, r.client);
        T(s, 4, r.tier); T(s, 5, r.rendition); sqlite3_bind_int(s, 6, r.seg);
        sqlite3_bind_double(s, 7, r.queued_ms); sqlite3_bind_double(s, 8, r.start_ms); sqlite3_bind_double(s, 9, r.end_ms);
        sqlite3_bind_int(s, 10, r.cache_hit); sqlite3_bind_int64(s, 11, r.bytes); sqlite3_bind_int(s, 12, r.status);
        run(s);
      },
      [&](const EventRow& r) {
        sqlite3_stmt* s = st_ev_;
        sqlite3_reset(s);
        E(s, 1, r.experiment_id); S(s, 2, r.session, r.client, "", r.experiment_id); sqlite3_bind_int(s, 3, r.client);
        sqlite3_bind_double(s, 4, r.t); T(s, 5, r.type); sqlite3_bind_int(s, 6, r.level);
        sqlite3_bind_double(s, 7, r.kbps); sqlite3_bind_double(s, 8, r.buffer_s); sqlite3_bind_double(s, 9, r.value);
        if (r.seg >= 0) sqlite3_bind_int(s, 10, r.seg); else sqlite3_bind_null(s, 10);
        sqlite3_bind_int(s, 11, r.cache_hit);
        run(s);
      },
      [&](const SessionRow& r) {
        sqlite3_stmt* s = st_ses_;
        sqlite3_reset(s);
        T(s, 1, r.session); sqlite3_bind_int(s, 2, r.client); T(s, 3, r.tier); T(s, 4, r.video);
        E(s, 5, r.experiment_id); sqlite3_bind_double(s, 6, r.qoe); sqlite3_bind_double(s, 7, r.avg_kbps);
        sqlite3_bind_double(s, 8, r.rebuf_s); sqlite3_bind_double(s, 9, r.rebuf_ratio); sqlite3_bind_double(s, 10, r.startup_ms);
        sqlite3_bind_int(s, 11, r.switches); sqlite3_bind_int(s, 12, r.segments); T(s, 13, iso_now());
        run(s);
      }}, row);
  }
  exec("COMMIT;");
}

int DbWriter::begin_experiment(const std::string& abr, const std::string& policy, int n_clients,
                               const std::string& trace, int seed) {
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return 0;
  sqlite3_stmt* s = nullptr;
  sqlite3_prepare_v2(db_, "INSERT INTO experiments(abr,policy,n_clients,trace,seed,started_at) VALUES(?,?,?,?,?,?)", -1, &s, nullptr);
  sqlite3_bind_text(s, 1, abr.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(s, 2, policy.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(s, 3, n_clients);
  sqlite3_bind_text(s, 4, trace.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(s, 5, seed);
  sqlite3_bind_text(s, 6, iso_now().c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(s);
  sqlite3_finalize(s);
  return (int)sqlite3_last_insert_rowid(db_);
}

void DbWriter::end_experiment(int id) {
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_ || id <= 0) return;
  sqlite3_stmt* s = nullptr;
  sqlite3_prepare_v2(db_, "UPDATE experiments SET finished_at=? WHERE experiment_id=?", -1, &s, nullptr);
  sqlite3_bind_text(s, 1, iso_now().c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(s, 2, id);
  sqlite3_step(s);
  sqlite3_finalize(s);
}

// "time when the first of the two classes sent its last request" for experiment e (if only one class exists: that class's last request)
#define XCUT \
  "MIN(COALESCE((SELECT MAX(start_ms) FROM requests WHERE experiment_id=e.experiment_id AND tier='gold'),(SELECT MAX(start_ms) FROM requests WHERE experiment_id=e.experiment_id AND tier='silver')),"\
  "COALESCE((SELECT MAX(start_ms) FROM requests WHERE experiment_id=e.experiment_id AND tier='silver'),(SELECT MAX(start_ms) FROM requests WHERE experiment_id=e.experiment_id AND tier='gold')))"
std::string DbWriter::experiments_json() {
  nlohmann::json arr = nlohmann::json::array();
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return arr.dump();
  const char* sql =
      "SELECT e.experiment_id,e.abr,e.policy,e.n_clients,e.trace,e.seed,e.started_at,"
      " (SELECT COUNT(*) FROM sessions s WHERE s.experiment_id=e.experiment_id),"
      " (SELECT AVG(qoe) FROM sessions s WHERE s.experiment_id=e.experiment_id),"
      " (SELECT AVG(avg_kbps) FROM sessions s WHERE s.experiment_id=e.experiment_id),"
      " (SELECT AVG(rebuf_ratio) FROM sessions s WHERE s.experiment_id=e.experiment_id),"
      " (SELECT AVG(switches) FROM sessions s WHERE s.experiment_id=e.experiment_id),"
      // Gold/Silver wait is averaged only over the period in which BOTH classes were still sending requests (up to the last request of
      // the class that finished first). Otherwise the end of a run, when one class has finished and the queue drains, makes that
      // class's average wait look much better than it was under real competition.
      " (SELECT AVG(queued_ms) FROM requests r WHERE r.experiment_id=e.experiment_id AND r.tier='gold' AND r.start_ms <= " XCUT "),"
      " (SELECT AVG(queued_ms) FROM requests r WHERE r.experiment_id=e.experiment_id AND r.tier='silver' AND r.start_ms <= " XCUT "),"
      " (SELECT AVG(cache_hit)*1.0 FROM requests r WHERE r.experiment_id=e.experiment_id),"
      // Jain's fairness index of the clients' average quality: (sum x)^2 / (n * sum x^2); 1 = equal, 1/n = one client gets everything
      " (SELECT CASE WHEN SUM(avg_kbps*avg_kbps) > 0 THEN SUM(avg_kbps)*SUM(avg_kbps)/(COUNT(*)*SUM(avg_kbps*avg_kbps)) END"
      "  FROM sessions s WHERE s.experiment_id=e.experiment_id)"
      " FROM experiments e ORDER BY e.experiment_id DESC LIMIT 200";
  sqlite3_stmt* s = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &s, nullptr) != SQLITE_OK) return arr.dump();
  auto txt = [&](int c) { const unsigned char* p = sqlite3_column_text(s, c); return std::string(p ? (const char*)p : ""); };
  auto num = [&](int c) -> nlohmann::json { return sqlite3_column_type(s, c) == SQLITE_NULL ? nlohmann::json(nullptr) : nlohmann::json(sqlite3_column_double(s, c)); };
  while (sqlite3_step(s) == SQLITE_ROW) {
    arr.push_back({{"id", sqlite3_column_int(s, 0)}, {"abr", txt(1)}, {"policy", txt(2)},
                   {"n_clients", sqlite3_column_int(s, 3)}, {"trace", txt(4)}, {"seed", sqlite3_column_int(s, 5)},
                   {"started_at", txt(6)}, {"sessions", sqlite3_column_int(s, 7)}, {"avg_qoe", num(8)},
                   {"avg_kbps", num(9)}, {"rebuf_ratio", num(10)}, {"switches", num(11)},
                   {"gold_wait_ms", num(12)}, {"silver_wait_ms", num(13)}, {"cache_hit_ratio", num(14)}, {"jain_fairness", num(15)}});
  }
  sqlite3_finalize(s);
  return arr.dump();
}

static nlohmann::json session_row_json(sqlite3_stmt* s) {
  auto txt = [&](int i) { const unsigned char* p = sqlite3_column_text(s, i); return std::string(p ? (const char*)p : ""); };
  return {{"session_id", txt(0)}, {"client_id", sqlite3_column_int(s, 1)}, {"tier", txt(2)}, {"video", txt(3)},
          {"experiment_id", sqlite3_column_int(s, 4)}, {"qoe", sqlite3_column_double(s, 5)}, {"avg_kbps", sqlite3_column_double(s, 6)},
          {"rebuf_s", sqlite3_column_double(s, 7)}, {"rebuf_ratio", sqlite3_column_double(s, 8)}, {"startup_ms", sqlite3_column_double(s, 9)},
          {"switches", sqlite3_column_int(s, 10)}, {"segments", sqlite3_column_int(s, 11)}, {"updated_at", txt(12)}};
}
static const char* kSessionCols = "session_id,client_id,tier,video,experiment_id,qoe,avg_kbps,rebuf_s,rebuf_ratio,startup_ms,switches,segments,created_at";

std::string DbWriter::sessions_json(int client_id, int limit) {
  nlohmann::json arr = nlohmann::json::array();
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return arr.dump();
  std::string sql = std::string("SELECT ") + kSessionCols + " FROM sessions WHERE client_id=? ORDER BY created_at DESC, rowid DESC LIMIT ?";
  sqlite3_stmt* s = nullptr;
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return arr.dump();
  sqlite3_bind_int(s, 1, client_id);
  sqlite3_bind_int(s, 2, limit);
  while (sqlite3_step(s) == SQLITE_ROW) arr.push_back(session_row_json(s));
  sqlite3_finalize(s);
  return arr.dump();
}

std::string DbWriter::session_events_json(const std::string& session_id) {
  nlohmann::json out = {{"session", nullptr}, {"events", nlohmann::json::array()}};
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return out.dump();
  sqlite3_stmt* s = nullptr;
  std::string sql = std::string("SELECT ") + kSessionCols + " FROM sessions WHERE session_id=?";
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &s, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(s, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) == SQLITE_ROW) out["session"] = session_row_json(s);
    sqlite3_finalize(s);
  }
  if (sqlite3_prepare_v2(db_, "SELECT t,type,level,kbps,buffer_s,value,seg,cache_hit FROM playback_events WHERE session_id=? ORDER BY t, id LIMIT 3000", -1, &s, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(s, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(s) == SQLITE_ROW) {
      const unsigned char* ty = sqlite3_column_text(s, 1);
      out["events"].push_back({{"t", sqlite3_column_double(s, 0)}, {"type", std::string(ty ? (const char*)ty : "")}, {"level", sqlite3_column_int(s, 2)},
                               {"kbps", sqlite3_column_double(s, 3)}, {"buffer_s", sqlite3_column_double(s, 4)}, {"value", sqlite3_column_double(s, 5)},
                               {"seg", sqlite3_column_type(s, 6) == SQLITE_NULL ? -1 : sqlite3_column_int(s, 6)}, {"cache_hit", sqlite3_column_int(s, 7)}});
    }
    sqlite3_finalize(s);
  }
  return out.dump();
}

// ------------------------------------------------------------------ accounts
int DbWriter::user_create(const auth::User& u) {
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return 0;
  sqlite3_stmt* s = nullptr;
  sqlite3_prepare_v2(db_, "INSERT INTO users(username,salt,hash,iterations,role,plan,created_at) VALUES(?,?,?,?,?,?,?)", -1, &s, nullptr);
  sqlite3_bind_text(s, 1, u.username.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(s, 2, u.salt_hex.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(s, 3, u.hash_hex.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(s, 4, u.iterations);
  sqlite3_bind_text(s, 5, u.role.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(s, 6, u.plan.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(s, 7, iso_now().c_str(), -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(s);
  sqlite3_finalize(s);
  return rc == SQLITE_DONE ? (int)sqlite3_last_insert_rowid(db_) : 0;
}

bool DbWriter::user_get(const std::string& username, auth::User& out) {
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return false;
  sqlite3_stmt* s = nullptr;
  sqlite3_prepare_v2(db_, "SELECT user_id,username,salt,hash,iterations,role,plan FROM users WHERE username=?", -1, &s, nullptr);
  sqlite3_bind_text(s, 1, username.c_str(), -1, SQLITE_TRANSIENT);
  bool found = sqlite3_step(s) == SQLITE_ROW;
  if (found) {
    auto txt = [&](int i) { const unsigned char* t = sqlite3_column_text(s, i); return std::string(t ? (const char*)t : ""); };
    out.id = sqlite3_column_int(s, 0); out.username = txt(1); out.salt_hex = txt(2); out.hash_hex = txt(3);
    out.iterations = sqlite3_column_int(s, 4); out.role = txt(5); out.plan = txt(6);
  }
  sqlite3_finalize(s);
  return found;
}

bool DbWriter::user_set_plan(const std::string& username, const std::string& plan, int* uid) {
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return false;
  sqlite3_stmt* s = nullptr;
  sqlite3_prepare_v2(db_, "UPDATE users SET plan=? WHERE username=?", -1, &s, nullptr);
  sqlite3_bind_text(s, 1, plan.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(s, 2, username.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(s);
  sqlite3_finalize(s);
  bool changed = sqlite3_changes(db_) > 0;
  if (changed && uid) {
    sqlite3_prepare_v2(db_, "SELECT user_id FROM users WHERE username=?", -1, &s, nullptr);
    sqlite3_bind_text(s, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) == SQLITE_ROW) *uid = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
  }
  return changed;
}

std::string DbWriter::users_json() {
  std::lock_guard<std::mutex> lk(dbm_);
  nlohmann::json arr = nlohmann::json::array();
  if (!db_) return arr.dump();
  sqlite3_stmt* s = nullptr;
  if (sqlite3_prepare_v2(db_, "SELECT user_id,username,role,plan,created_at FROM users ORDER BY user_id", -1, &s, nullptr) == SQLITE_OK) {
    while (sqlite3_step(s) == SQLITE_ROW) {
      auto txt = [&](int i) { const unsigned char* t = sqlite3_column_text(s, i); return std::string(t ? (const char*)t : ""); };
      arr.push_back({{"id", sqlite3_column_int(s, 0)}, {"username", txt(1)}, {"role", txt(2)}, {"plan", txt(3)}, {"created_at", txt(4)}});
    }
  }
  sqlite3_finalize(s);
  return arr.dump();
}

int DbWriter::session_client(const std::string& session_id) {
  std::lock_guard<std::mutex> lk(dbm_);
  if (!db_) return -1;
  sqlite3_stmt* s = nullptr;
  int out = -1;
  sqlite3_prepare_v2(db_, "SELECT client_id FROM sessions WHERE session_id=?", -1, &s, nullptr);
  sqlite3_bind_text(s, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
  if (sqlite3_step(s) == SQLITE_ROW) out = sqlite3_column_int(s, 0);
  sqlite3_finalize(s);
  return out;
}
