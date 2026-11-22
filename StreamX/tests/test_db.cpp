#include <sqlite3.h>

#include <cstdio>
#include <thread>

#include "db.hpp"
#include "minitest.hpp"
#include "nlohmann/json.hpp"

static long long count(const std::string& path, const char* table) {
  sqlite3* db; sqlite3_open(path.c_str(), &db);
  sqlite3_stmt* s; std::string q = std::string("SELECT COUNT(*) FROM ") + table;
  sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr); sqlite3_step(s);
  long long n = sqlite3_column_int64(s, 0);
  sqlite3_finalize(s); sqlite3_close(db);
  return n;
}

TEST(rows_are_written_by_the_writer_thread) {
  std::string p = "/tmp/streamx_test_db1.db"; std::remove(p.c_str());
  {
    DbWriter w(p);
    CHECK(w.ok());
    ReqRow r; r.session = "s1"; r.tier = "gold"; r.queued_ms = 5; r.status = 200; r.cache_hit = 1;
    for (int i = 0; i < 10; ++i) w.push(r);
    EventRow e; e.session = "s1"; e.type = "seg"; w.push(e);
    SessionRow s; s.session = "s1"; s.tier = "gold"; s.qoe = 3.5; w.push(s); w.push(s);   // same id -> replaced
    w.flush();
    CHECK_EQ(w.written(), (uint64_t)13);
  }
  CHECK_EQ(count(p, "requests"), 10LL);
  CHECK_EQ(count(p, "playback_events"), 1LL);
  CHECK_EQ(count(p, "sessions"), 1LL);
}
TEST(experiments_and_aggregates) {
  std::string p = "/tmp/streamx_test_db2.db"; std::remove(p.c_str());
  DbWriter w(p);
  int id = w.begin_experiment("buffer", "goldsilver", 4, "stepdown", 1);
  CHECK(id > 0);
  for (int i = 0; i < 4; ++i) { SessionRow s; s.session = "x" + std::to_string(i); s.experiment_id = id; s.qoe = 10 + i; s.avg_kbps = 1000; w.push(s); }
  ReqRow g; g.experiment_id = id; g.tier = "gold"; g.queued_ms = 10; w.push(g);
  ReqRow v; v.experiment_id = id; v.tier = "silver"; v.queued_ms = 30; w.push(v);
  w.flush();
  w.end_experiment(id);
  auto j = nlohmann::json::parse(w.experiments_json());
  CHECK_EQ(j.size(), (size_t)1);
  CHECK_EQ(j[0]["sessions"].get<int>(), 4);
  CHECK_EQ(j[0]["avg_qoe"].get<double>(), 11.5);
  CHECK_EQ(j[0]["gold_wait_ms"].get<double>(), 10.0);
  CHECK_EQ(j[0]["silver_wait_ms"].get<double>(), 30.0);
}
TEST(wait_is_compared_only_while_both_classes_are_active) {
  // Gold sends requests until t=1000 ms. Silver continues until t=9000 ms, but after Gold has finished the queue is empty and
  // Silver waits ~0. Those late requests must not make Silver's average look good: only start_ms <= 1000 counts for both.
  std::string p = "/tmp/streamx_test_db_window.db"; std::remove(p.c_str());
  DbWriter w(p);
  int id = w.begin_experiment("buffer", "goldsilver", 2, "t", 1);
  for (int i = 0; i < 5; ++i) { ReqRow g; g.experiment_id = id; g.tier = "gold"; g.queued_ms = 100; g.start_ms = 200.0 * i; w.push(g); }      // 0..800
  for (int i = 0; i < 5; ++i) { ReqRow v; v.experiment_id = id; v.tier = "silver"; v.queued_ms = 400; v.start_ms = 200.0 * i; w.push(v); }    // 0..800: contended
  for (int i = 0; i < 5; ++i) { ReqRow v; v.experiment_id = id; v.tier = "silver"; v.queued_ms = 0; v.start_ms = 5000.0 + i; w.push(v); }   // after Gold finished
  w.flush();
  auto j = nlohmann::json::parse(w.experiments_json());
  CHECK_EQ(j[0]["gold_wait_ms"].get<double>(), 100.0);
  CHECK_EQ(j[0]["silver_wait_ms"].get<double>(), 400.0);     // not (5*400 + 5*0) / 10 = 200
}
TEST(client_dashboard_queries) {
  std::string p = "/tmp/streamx_test_db5.db"; std::remove(p.c_str());
  DbWriter w(p);
  SessionRow a; a.session = "a1"; a.client = 5; a.tier = "gold"; a.qoe = 2.0; w.push(a);
  SessionRow b; b.session = "b1"; b.client = 5; b.tier = "gold"; b.qoe = 3.0; w.push(b);
  SessionRow o; o.session = "o1"; o.client = 6; w.push(o);
  EventRow e2; e2.session = "a1"; e2.type = "seg"; e2.t = 2.0; w.push(e2);
  EventRow e1; e1.session = "a1"; e1.type = "stall"; e1.t = 1.0; w.push(e1);
  CHECK(w.flush_for(2000));
  auto list = nlohmann::json::parse(w.sessions_json(5));
  CHECK_EQ(list.size(), (size_t)2);                       // only client 5's sessions
  auto one = nlohmann::json::parse(w.session_events_json("a1"));
  CHECK_EQ(one["events"].size(), (size_t)2);
  CHECK_EQ(one["events"][0]["type"].get<std::string>(), std::string("stall"));   // ordered by t
  CHECK(nlohmann::json::parse(w.session_events_json("zzz"))["session"].is_null());
}
TEST(many_threads_push_without_loss) {
  std::string p = "/tmp/streamx_test_db3.db"; std::remove(p.c_str());
  {
    DbWriter w(p, 100000);
    std::vector<std::thread> th;
    for (int t = 0; t < 8; ++t) th.emplace_back([&, t] {
      for (int i = 0; i < 1000; ++i) { ReqRow r; r.session = "t" + std::to_string(t); r.seg = i; w.push(r); }
    });
    for (auto& x : th) x.join();
    w.flush();
    CHECK_EQ(w.written() + w.dropped(), (uint64_t)8000);
    CHECK_EQ(w.dropped(), (uint64_t)0);
  }
  CHECK_EQ(count(p, "requests"), 8000LL);
}
TEST(full_queue_drops_oldest_and_counts) {
  std::string p = "/tmp/streamx_test_db4.db"; std::remove(p.c_str());
  DbWriter w(p, 10);
  // push a burst much larger than the queue; the push call itself must never block
  for (int i = 0; i < 5000; ++i) { ReqRow r; r.seg = i; w.push(r); }
  w.flush();
  CHECK_EQ(w.written() + w.dropped(), (uint64_t)5000);
}
TEST(events_store_chunk_number_and_cache_hit) {
  std::string p = "/tmp/streamx_test_db6.db"; std::remove(p.c_str());
  DbWriter w(p);
  EventRow e; e.session = "c1"; e.type = "seg"; e.t = 1; e.seg = 7; e.cache_hit = 1; w.push(e);
  EventRow n; n.session = "c1"; n.type = "stall"; n.t = 2; w.push(n);
  CHECK(w.flush_for(2000));
  auto one = nlohmann::json::parse(w.session_events_json("c1"));
  CHECK_EQ(one["events"][0]["seg"].get<int>(), 7);
  CHECK_EQ(one["events"][0]["cache_hit"].get<int>(), 1);
  CHECK_EQ(one["events"][1]["seg"].get<int>(), -1);
}
TEST(foreign_key_rejects_unknown_experiment) {
  std::string p = "/tmp/streamx_test_db7.db"; std::remove(p.c_str());
  DbWriter w(p);
  int id = w.begin_experiment("rate", "fifo", 2, "t", 1);
  ReqRow ok; ok.experiment_id = id; w.push(ok);
  ReqRow none; none.experiment_id = 0; w.push(none);      // 0 = no experiment -> stored as NULL, allowed
  ReqRow bad; bad.experiment_id = 9999; w.push(bad);      // no such experiment -> refused
  CHECK(w.flush_for(2000));
  CHECK_EQ(w.written(), (uint64_t)2);
  CHECK_EQ(w.failed(), (uint64_t)1);
}
TEST(jain_fairness_index) {
  std::string p = "/tmp/streamx_test_db8.db"; std::remove(p.c_str());
  DbWriter w(p);
  int a = w.begin_experiment("rate", "fifo", 4, "t", 1), b = w.begin_experiment("rate", "fifo", 2, "t", 1);
  for (int i = 0; i < 4; ++i) { SessionRow s; s.session = "a" + std::to_string(i); s.experiment_id = a; s.avg_kbps = 1000; w.push(s); }
  SessionRow x; x.session = "b0"; x.experiment_id = b; x.avg_kbps = 3000; w.push(x);
  SessionRow y; y.session = "b1"; y.experiment_id = b; y.avg_kbps = 0.001; w.push(y);
  CHECK(w.flush_for(2000));
  auto j = nlohmann::json::parse(w.experiments_json());   // newest first: b, then a
  CHECK(std::abs(j[1]["jain_fairness"].get<double>() - 1.0) < 1e-9);   // equal -> 1
  CHECK(j[0]["jain_fairness"].get<double>() < 0.51);                    // one client gets all -> 1/n = 0.5
}
TEST(foreign_keys_hold_and_are_enforced) {
  std::string p = "/tmp/streamx_test_db_fk.db"; std::remove(p.c_str());
  {
    DbWriter w(p);
    int id = w.begin_experiment("mpc", "fifo", 1, "t", 1);
    ReqRow r; r.session = "fk1"; r.experiment_id = id; r.tier = "silver"; w.push(r);        // request before any summary: a stub session is created
    EventRow e; e.session = "fk1"; e.type = "seg"; e.experiment_id = id; w.push(e);
    SessionRow s; s.session = "fk1"; s.experiment_id = id; s.qoe = 7; w.push(s);            // summary fills the stub (no row is deleted)
    ReqRow bad; bad.session = "fk2"; bad.experiment_id = 9999; w.push(bad);                  // unknown experiment: refused
    w.flush();
    CHECK_EQ(w.failed(), (uint64_t)1);
  }
  sqlite3* db; sqlite3_open(p.c_str(), &db);
  sqlite3_stmt* st; sqlite3_prepare_v2(db, "PRAGMA foreign_key_check;", -1, &st, nullptr);
  CHECK(sqlite3_step(st) == SQLITE_DONE);                                                    // no violation anywhere
  sqlite3_finalize(st);
  sqlite3_prepare_v2(db, "SELECT qoe FROM sessions WHERE session_id='fk1'", -1, &st, nullptr);
  CHECK(sqlite3_step(st) == SQLITE_ROW); CHECK(sqlite3_column_double(st, 0) == 7.0);
  sqlite3_finalize(st); sqlite3_close(db);
  CHECK_EQ(count(p, "requests"), 1LL);
}
MINITEST_MAIN
