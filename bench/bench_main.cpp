// sqlio_bench (roadmap M4.5-1): the same workloads through sqlio's C
// ABI and SQLite 3.55.0's C API, with the same durability (sqlio makes
// every commit durable; SQLite runs with journal_mode=WAL and
// synchronous=FULL), the same page size (4096), page caches of the same
// size (8 MiB: sqlio's pager, SQLite's cache_size=-8192) and the same
// data. SQLite runs without its memory statistics (SQLITE_CONFIG_MEMSTATUS
// off: a global mutex on every allocation otherwise).
//
// Only the work is timed: connections are opened and statements prepared
// before the clock starts, and closed (sqlio checkpoints then) after it
// stops; threads of a concurrent workload start together on a barrier.
// Each workload runs on a fresh database, once to warm up, then
// `--repetitions` times with the two engines in alternating order. Results
// are checked alike on both engines: a checksum of the rows a read workload
// returned, or of the table after a write workload, so that a fast engine
// cannot also be a wrong one.
//
// Concurrent writers use each engine's way: SQLite's BEGIN IMMEDIATE (one
// writer at a time, the others wait in busy_timeout), sqlio's plain
// BEGIN with a retry after a conflict (SQLITE_BUSY_SNAPSHOT); retries are
// reported.
//
// Usage: sqlio_bench [--scale S] [--repetitions N] [--only NAME]
//                        [--json FILE] [--dir DIR]

#include "sqlio/sqlio.h"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

// --- The two C APIs behind one interface ------------------------------------------------

struct Theirs {
  using Db = sqlite3;
  using Stmt = sqlite3_stmt;
  static constexpr const char* kName = "SQLite";
  static int open(const char* path, Db** db) {
    return sqlite3_open_v2(path, db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
  }
  static int close(Db* db) { return sqlite3_close_v2(db); }
  static int prepare(Db* db, const char* sql, Stmt** st, const char** tail) {
    return sqlite3_prepare_v2(db, sql, -1, st, tail);
  }
  static int step(Stmt* st) { return sqlite3_step(st); }
  static int reset(Stmt* st) { return sqlite3_reset(st); }
  static int finalize(Stmt* st) { return sqlite3_finalize(st); }
  static int bind_int64(Stmt* st, int i, std::int64_t v) { return sqlite3_bind_int64(st, i, v); }
  static int bind_text(Stmt* st, int i, const std::string& v) {
    return sqlite3_bind_text(st, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
  }
  static std::int64_t column_int64(Stmt* st, int c) { return sqlite3_column_int64(st, c); }
  static std::string column_text(Stmt* st, int c) {
    const auto* t = reinterpret_cast<const char*>(sqlite3_column_text(st, c));
    return t == nullptr ? std::string() : std::string(t, static_cast<std::size_t>(sqlite3_column_bytes(st, c)));
  }
  static std::int64_t changes(Db* db) { return sqlite3_changes64(db); }
  static int busy_timeout(Db* db, int ms) { return sqlite3_busy_timeout(db, ms); }
  static const char* errmsg(Db* db) { return sqlite3_errmsg(db); }
  // WAL (kept in the file), and per connection full durability and a page
  // cache of 8 MiB, as sqlio's.
  static const char* setup_sql() { return "PRAGMA page_size=4096; PRAGMA journal_mode=WAL"; }
  static const char* connection_sql() { return "PRAGMA synchronous=FULL; PRAGMA cache_size=-8192"; }
  static const char* write_begin() { return "BEGIN IMMEDIATE"; }
};

struct Ours {
  using Db = sqlio_db;
  using Stmt = sqlio_stmt;
  static constexpr const char* kName = "sqlio";
  static int open(const char* path, Db** db) {
    return sqlio_open_v2(path, db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr);
  }
  static int close(Db* db) { return sqlio_close_v2(db); }
  static int prepare(Db* db, const char* sql, Stmt** st, const char** tail) {
    return sqlio_prepare_v2(db, sql, -1, st, tail);
  }
  static int step(Stmt* st) { return sqlio_step(st); }
  static int reset(Stmt* st) { return sqlio_reset(st); }
  static int finalize(Stmt* st) { return sqlio_finalize(st); }
  static int bind_int64(Stmt* st, int i, std::int64_t v) { return sqlio_bind_int64(st, i, v); }
  static int bind_text(Stmt* st, int i, const std::string& v) {
    return sqlio_bind_text(st, i, v.data(), static_cast<int>(v.size()), SQLIO_TRANSIENT);
  }
  static std::int64_t column_int64(Stmt* st, int c) { return sqlio_column_int64(st, c); }
  static std::string column_text(Stmt* st, int c) {
    const auto* t = reinterpret_cast<const char*>(sqlio_column_text(st, c));
    return t == nullptr ? std::string() : std::string(t, static_cast<std::size_t>(sqlio_column_bytes(st, c)));
  }
  static std::int64_t changes(Db* db) { return sqlio_changes64(db); }
  static int busy_timeout(Db* db, int ms) { return sqlio_busy_timeout(db, ms); }
  static const char* errmsg(Db* db) { return sqlio_errmsg(db); }
  // A WAL in SQLite's format, every commit durable, 4096-byte pages and an
  // 8 MiB page cache (storage/pager.h) are sqlio's defaults.
  static const char* setup_sql() { return ""; }
  static const char* connection_sql() { return ""; }
  static const char* write_begin() { return "BEGIN"; }
};

constexpr int kOk = 0;
constexpr int kBusy = 5;
constexpr int kRow = 100;
constexpr int kDone = 101;

[[noreturn]] void die(const std::string& what) {
  std::fprintf(stderr, "sqlio_bench: %s\n", what.c_str());
  std::exit(2);
}

// The first error a worker thread met; the main thread dies with it after
// joining (exiting from a worker while others use the engines is undefined).
class Failure {
 public:
  void set(const std::string& what) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (what_.empty()) what_ = what;
    failed_ = true;
  }
  bool failed() const { return failed_; }
  void die_if_failed() {
    if (failed_) die(what_);
  }

 private:
  std::mutex mutex_;
  std::string what_;
  std::atomic<bool> failed_{false};
};

template <class Api>
class Connection {
 public:
  explicit Connection(const std::string& path) {
    if (Api::open(path.c_str(), &db_) != kOk) die(std::string(Api::kName) + ": cannot open " + path);
    Api::busy_timeout(db_, 30000);
    must(Api::connection_sql());
  }
  ~Connection() {
    for (auto& entry : cache_) Api::finalize(entry.second);
    Api::close(db_);
  }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // Every statement of `sql`; the first failing code, or OK.
  int exec(const std::string& sql) {
    const char* rest = sql.c_str();
    while (*rest != '\0') {
      typename Api::Stmt* st = nullptr;
      int rc = Api::prepare(db_, rest, &st, &rest);
      if (rc != kOk) return rc;
      if (st == nullptr) break;
      while ((rc = Api::step(st)) == kRow) {
      }
      Api::finalize(st);
      if (rc != kDone) return rc;
    }
    return kOk;
  }
  void must(const std::string& sql) {
    const int rc = exec(sql);
    if (rc != kOk) die(std::string(Api::kName) + ": " + sql + ": " + Api::errmsg(db_));
  }
  // A prepared statement kept for the connection's life, reset before use.
  // Calling it once before the clock starts takes the prepare out of it.
  typename Api::Stmt* statement(const std::string& sql) {
    for (auto& entry : cache_) {
      if (entry.first == sql) {
        Api::reset(entry.second);
        return entry.second;
      }
    }
    typename Api::Stmt* st = nullptr;
    if (Api::prepare(db_, sql.c_str(), &st, nullptr) != kOk) die(std::string(Api::kName) + ": " + sql + ": " + Api::errmsg(db_));
    cache_.emplace_back(sql, st);
    return st;
  }
  typename Api::Db* db() { return db_; }
  std::string error() { return Api::errmsg(db_); }

 private:
  typename Api::Db* db_ = nullptr;
  std::vector<std::pair<std::string, typename Api::Stmt*>> cache_;
};

// FNV-1a.
struct Hash {
  std::uint64_t h = 1469598103934665603ULL;
  void add(const std::string& s) {
    for (const char ch : s) h = (h ^ static_cast<unsigned char>(ch)) * 1099511628211ULL;
    h = (h ^ 0xffu) * 1099511628211ULL;  // a separator
  }
  void add(std::int64_t v) { add(std::to_string(v)); }
};

// Runs `body` in a write transaction, again after a conflict or a busy
// writer (a commit that failed rolled back); returns the retries, or -1
// with `error` set.
template <class Api>
int write_transaction(Connection<Api>& c, const std::function<int()>& body, std::string* error) {
  for (int retries = 0;; ++retries) {
    int rc = c.exec(Api::write_begin());
    if (rc == kOk) rc = body();
    if (rc == kOk) rc = c.exec("COMMIT");
    if (rc == kOk) return retries;
    *error = std::string(Api::kName) + ": a write transaction failed: " + c.error();
    c.exec("ROLLBACK");  // harmless when the failed commit already rolled back
    if (rc != kBusy || retries > 100000) return -1;
  }
}

// The checksum of table t's rows, over an open connection or a file.
template <class Api>
std::uint64_t rows_checksum(Connection<Api>& c) {
  Hash hash;
  auto* st = c.statement("SELECT id, a, b FROM t ORDER BY id");
  while (Api::step(st) == kRow) {
    hash.add(Api::column_int64(st, 0));
    hash.add(Api::column_int64(st, 1));
    hash.add(Api::column_text(st, 2));
  }
  return hash.h;
}

template <class Api>
std::uint64_t table_checksum(const std::string& path) {
  Connection<Api> c(path);
  return rows_checksum(c);
}

// --- Workloads ----------------------------------------------------------------------------

struct Sizes {
  int rows;          // rows of the table the reads, updates and deletes work on
  int autocommit;    // single-row INSERTs, one commit each
  int batch;         // rows of the batched INSERT
  int point_reads;
  int range_reads;   // of kRange rows each
  int updates;       // UPDATEs, kPerTxn per transaction
  int deletes;
  int sorts;         // ORDER BY b LIMIT 10 over the whole table
  int concurrent;    // transactions per writer thread, kConcurrentUpdates UPDATEs each
  double read_seconds;
};
constexpr int kRange = 100;
constexpr int kPerTxn = 100;
constexpr int kConcurrentUpdates = 5;
constexpr int kHotSet = 64;

Sizes sizes_for(double scale) {
  const auto n = [scale](double base) { return std::max(1, static_cast<int>(base * scale)); };
  return {std::max(n(100000), 2 * kRange), n(1000), n(100000), n(100000), n(2000), n(20000), n(20000), n(200), n(200),
          std::max(0.2, 2.0 * scale)};
}

std::string payload(std::int64_t i) { return "value-" + std::to_string(i * 7919 % 100003); }

// What one timed run gives.
struct Run {
  std::int64_t operations = 0;
  double seconds = 0;
  std::uint64_t checksum = 0;  // of what it read; 0 for a write workload (the table is checked after)
  std::int64_t retries = 0;    // concurrent writers
  std::int64_t side = 0;       // reads under a writer: the writer's commits
};

class Timer {
 public:
  void start() { start_ = Clock::now(); }
  double stop() const { return std::chrono::duration<double>(Clock::now() - start_).count(); }

 private:
  Clock::time_point start_;
};

template <class Api>
void insert_row(Connection<Api>& c, std::int64_t i) {
  auto* st = c.statement("INSERT INTO t VALUES (?1, ?2, ?3)");
  Api::bind_int64(st, 1, i);
  Api::bind_int64(st, 2, i % 1000);
  Api::bind_text(st, 3, payload(i));
  if (Api::step(st) != kDone) die(std::string(Api::kName) + ": insert: " + c.error());
}

template <class Api>
void setup(const std::string& path, int rows) {
  Connection<Api> c(path);
  c.must(Api::setup_sql());
  c.must("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b TEXT)");
  if (rows == 0) return;
  c.must("BEGIN");
  for (int i = 1; i <= rows; ++i) insert_row(c, i);
  c.must("COMMIT");
}

template <class Api>
Run run_insert_autocommit(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  c.statement("INSERT INTO t VALUES (?1, ?2, ?3)");
  Run run;
  Timer timer;
  timer.start();
  for (int i = 1; i <= s.autocommit; ++i) insert_row(c, i);
  run.seconds = timer.stop();
  run.operations = s.autocommit;
  return run;
}

// A ":memory:" database (its own table; the file prepared at `path` is not
// used): what a commit costs without durability, ten times as many rows.
// Its rows are checked as a read workload's (untimed), the database being
// gone after the run.
template <class Api>
Run run_insert_autocommit_memory(const std::string& /*path*/, const Sizes& s) {
  Connection<Api> c(":memory:");
  c.must("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b TEXT)");
  c.statement("INSERT INTO t VALUES (?1, ?2, ?3)");
  const int rows = s.autocommit * 10;
  Run run;
  Timer timer;
  timer.start();
  for (int i = 1; i <= rows; ++i) insert_row(c, i);
  run.seconds = timer.stop();
  run.operations = rows;
  run.checksum = rows_checksum(c);
  return run;
}

template <class Api>
Run run_insert_batch(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  c.statement("INSERT INTO t VALUES (?1, ?2, ?3)");
  Run run;
  Timer timer;
  timer.start();
  c.must("BEGIN");
  for (int i = 1; i <= s.batch; ++i) insert_row(c, i);
  c.must("COMMIT");
  run.seconds = timer.stop();
  run.operations = s.batch;
  return run;
}

template <class Api>
Run run_point_reads(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  const std::string sql = "SELECT a, b FROM t WHERE id = ?1";
  c.statement(sql);
  std::mt19937_64 rng(1);
  Hash hash;
  std::int64_t found = 0;
  Run run;
  Timer timer;
  timer.start();
  for (int i = 0; i < s.point_reads; ++i) {
    auto* st = c.statement(sql);
    Api::bind_int64(st, 1, static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1);
    while (Api::step(st) == kRow) {
      hash.add(Api::column_int64(st, 0));
      hash.add(Api::column_text(st, 1));
      ++found;
    }
  }
  run.seconds = timer.stop();
  if (found != s.point_reads) die(std::string(Api::kName) + ": point reads found " + std::to_string(found));
  run.operations = s.point_reads;
  run.checksum = hash.h;
  return run;
}

template <class Api>
Run run_range_reads(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  const std::string sql = "SELECT id, a, b FROM t WHERE id BETWEEN ?1 AND ?2";
  c.statement(sql);
  std::mt19937_64 rng(2);
  Hash hash;
  std::int64_t rows = 0;
  Run run;
  Timer timer;
  timer.start();
  for (int i = 0; i < s.range_reads; ++i) {
    auto* st = c.statement(sql);
    const std::int64_t low = static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows - kRange)) + 1;
    Api::bind_int64(st, 1, low);
    Api::bind_int64(st, 2, low + kRange - 1);
    while (Api::step(st) == kRow) {
      hash.add(Api::column_int64(st, 0));
      hash.add(Api::column_int64(st, 1));
      hash.add(Api::column_text(st, 2));
      ++rows;
    }
  }
  run.seconds = timer.stop();
  if (rows != static_cast<std::int64_t>(s.range_reads) * kRange) die(std::string(Api::kName) + ": range rows " + std::to_string(rows));
  run.operations = rows;
  run.checksum = hash.h;
  return run;
}

template <class Api>
Run run_reverse_limit(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  const std::string sql = "SELECT id FROM t ORDER BY id DESC LIMIT 10";
  c.statement(sql);
  Hash hash;
  Timer timer;
  Run run;
  timer.start();
  for (int i = 0; i < s.point_reads; ++i) {
    auto* st = c.statement(sql);
    for (int row = 0; row < 10; ++row) {
      if (Api::step(st) != kRow) die(std::string(Api::kName) + ": missing row in reverse scan");
      hash.add(Api::column_int64(st, 0));
    }
    if (Api::step(st) != kDone) die(std::string(Api::kName) + ": reverse scan did not finish");
  }
  run.seconds = timer.stop();
  run.operations = s.point_reads;
  run.checksum = hash.h;
  return run;
}

template <class Api>
Run run_updates(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  const std::string sql = "UPDATE t SET a = a + 1, b = ?2 WHERE id = ?1";
  c.statement(sql);
  std::mt19937_64 rng(3);
  Run run;
  Timer timer;
  timer.start();
  std::int64_t updated = 0;
  for (int done = 0; done < s.updates; done += kPerTxn) {
    c.must("BEGIN");
    for (int k = 0; k < kPerTxn; ++k) {
      auto* st = c.statement(sql);
      const std::int64_t id = static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1;
      Api::bind_int64(st, 1, id);
      Api::bind_text(st, 2, payload(id + 1));
      if (Api::step(st) != kDone || Api::changes(c.db()) != 1) die(std::string(Api::kName) + ": update: " + c.error());
      ++updated;
    }
    c.must("COMMIT");
  }
  run.seconds = timer.stop();
  run.operations = updated;
  return run;
}

template <class Api>
Run run_deletes(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  const std::string sql = "DELETE FROM t WHERE id = ?1";
  c.statement(sql);
  const int deletes = std::min(s.deletes, s.rows);
  Run run;
  Timer timer;
  timer.start();
  std::int64_t deleted = 0;
  for (int done = 0; done < deletes; done += kPerTxn) {
    c.must("BEGIN");
    for (int k = done; k < std::min(deletes, done + kPerTxn); ++k) {
      auto* st = c.statement(sql);
      Api::bind_int64(st, 1, static_cast<std::int64_t>(k) * 3 % s.rows + 1);  // spread over the table
      if (Api::step(st) != kDone) die(std::string(Api::kName) + ": delete: " + c.error());
      deleted += Api::changes(c.db());
    }
    c.must("COMMIT");
  }
  run.seconds = timer.stop();
  run.operations = deleted;
  return run;
}

template <class Api>
Run run_sorts(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  const std::string sql = "SELECT id, b FROM t ORDER BY b LIMIT 10";
  c.statement(sql);
  Hash hash;
  std::int64_t rows = 0;
  Run run;
  Timer timer;
  timer.start();
  for (int i = 0; i < s.sorts; ++i) {
    auto* st = c.statement(sql);
    while (Api::step(st) == kRow) {
      hash.add(Api::column_int64(st, 0));
      hash.add(Api::column_text(st, 1));
      ++rows;
    }
  }
  run.seconds = timer.stop();
  if (rows != static_cast<std::int64_t>(s.sorts) * 10) die(std::string(Api::kName) + ": sort rows " + std::to_string(rows));
  run.operations = s.sorts;
  run.checksum = hash.h;
  return run;
}

// Threads that open their connections, then start together and are timed
// from the start to the last one's end; they close after the clock stopped.
class Start {
 public:
  explicit Start(int threads) : threads_(threads) {}
  // In a worker: ready, then wait for the start.
  void ready_and_wait() {
    ready_.fetch_add(1);
    while (!go_) std::this_thread::yield();
  }
  // In a worker: its work is done; wait until it may close.
  void done_and_wait() {
    done_.fetch_add(1);
    while (!release_) std::this_thread::yield();
  }
  // In the main thread: wait for every worker, start the clock.
  void start(Timer* timer) {
    while (ready_ < threads_) std::this_thread::yield();
    timer->start();
    go_ = true;
  }
  void wait_done() const {
    while (done_ < threads_) std::this_thread::yield();
  }
  void release() { release_ = true; }

 private:
  const int threads_;
  std::atomic<int> ready_{0}, done_{0};
  std::atomic<bool> go_{false}, release_{false};
};

// `threads` writers, each committing s.concurrent transactions of
// kConcurrentUpdates UPDATEs: on rows of its own (`overlapping` false) or on
// a hot set every writer shares.
template <class Api>
Run run_writers(const std::string& path, const Sizes& s, int threads, bool overlapping) {
  Start start(threads);
  Failure failure;
  std::atomic<std::int64_t> retries{0};
  std::vector<std::thread> workers;
  for (int w = 0; w < threads; ++w) {
    workers.emplace_back([&, w] {
      Connection<Api> c(path);
      const std::string sql = "UPDATE t SET a = a + 1 WHERE id = ?1";
      c.statement(sql);
      std::mt19937_64 rng(static_cast<std::uint64_t>(100 + w));
      const std::int64_t span = overlapping ? std::min(kHotSet, s.rows) : s.rows / threads;
      const std::int64_t base = overlapping ? 0 : span * w;
      start.ready_and_wait();
      for (int t = 0; t < s.concurrent && !failure.failed(); ++t) {
        // The rows first: a retry updates the same ones, so the final state
        // does not depend on how many retries each engine needed.
        std::int64_t ids[kConcurrentUpdates];
        for (std::int64_t& id : ids) id = base + static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(span)) + 1;
        std::string error;
        const int r = write_transaction<Api>(c, [&]() -> int {
          for (const std::int64_t id : ids) {
            auto* st = c.statement(sql);
            Api::bind_int64(st, 1, id);
            const int rc = Api::step(st);
            if (rc != kDone) return rc;
          }
          return kOk;
        }, &error);
        if (r < 0) {
          failure.set(error);
          break;
        }
        retries += r;
      }
      start.done_and_wait();
    });
  }
  Timer timer;
  start.start(&timer);
  start.wait_done();
  Run run;
  run.seconds = timer.stop();
  start.release();
  for (auto& t : workers) t.join();
  failure.die_if_failed();
  run.operations = static_cast<std::int64_t>(threads) * s.concurrent;
  run.retries = retries;
  return run;
}

// One writer updating as fast as it can and `readers` threads doing point
// reads during a window of s.read_seconds; the reads that found their row
// are the operations, the writer's commits are reported beside them.
template <class Api>
Run run_reads_under_writes(const std::string& path, const Sizes& s, int readers) {
  Start start(readers + 1);
  Failure failure;
  std::atomic<bool> stop{false};
  std::atomic<std::int64_t> reads{0}, commits{0};
  std::vector<std::thread> workers;
  workers.emplace_back([&] {
    Connection<Api> c(path);
    const std::string sql = "UPDATE t SET a = a + 1 WHERE id = ?1";
    c.statement(sql);
    std::mt19937_64 rng(7);
    std::int64_t mine = 0;
    start.ready_and_wait();
    while (!stop && !failure.failed()) {
      const std::int64_t id = static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1;
      std::string error;
      const int r = write_transaction<Api>(c, [&]() -> int {
        auto* st = c.statement(sql);
        Api::bind_int64(st, 1, id);
        const int rc = Api::step(st);
        return rc == kDone ? kOk : rc;
      }, &error);
      if (r < 0) {
        failure.set(error);
        break;
      }
      ++mine;
    }
    commits += mine;
    start.done_and_wait();
  });
  for (int r = 0; r < readers; ++r) {
    workers.emplace_back([&, r] {
      Connection<Api> c(path);
      const std::string sql = "SELECT a FROM t WHERE id = ?1";
      c.statement(sql);
      std::mt19937_64 rng(static_cast<std::uint64_t>(200 + r));
      std::int64_t mine = 0;
      start.ready_and_wait();
      while (!stop && !failure.failed()) {
        auto* st = c.statement(sql);
        Api::bind_int64(st, 1, static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1);
        int rc = Api::step(st);
        if (rc == kRow) {
          ++mine;  // only a read that found its row counts
          rc = Api::step(st);
        }
        if (rc != kDone) {
          failure.set(std::string(Api::kName) + ": a read under the writer failed: " + c.error());
          break;
        }
      }
      reads += mine;
      start.done_and_wait();
    });
  }
  Timer timer;
  start.start(&timer);
  std::this_thread::sleep_for(std::chrono::duration<double>(s.read_seconds));
  stop = true;
  Run run;
  run.seconds = timer.stop();
  start.wait_done();
  start.release();
  for (auto& t : workers) t.join();
  failure.die_if_failed();
  run.operations = reads;
  run.side = commits;
  return run;
}

struct Workload {
  std::string name;
  std::string unit;   // what an operation is
  int rows;           // rows set up before the run (0: an empty table)
  bool check_table;   // compare the table after the run (a write workload)
  std::function<Run(const std::string&, const Sizes&)> theirs, ours;
};

std::vector<Workload> workloads(const Sizes& s) {
  std::vector<Workload> w;
  const auto add = [&w](std::string name, std::string unit, int rows, bool check_table, auto theirs, auto ours) {
    w.push_back({std::move(name), std::move(unit), rows, check_table, theirs, ours});
  };
  add("insert, one commit each", "rows", 0, true, run_insert_autocommit<Theirs>, run_insert_autocommit<Ours>);
  add("in memory: one insert per commit", "rows", 0, false, run_insert_autocommit_memory<Theirs>,
      run_insert_autocommit_memory<Ours>);
  add("insert, one transaction", "rows", 0, true, run_insert_batch<Theirs>, run_insert_batch<Ours>);
  add("point reads", "reads", s.rows, false, run_point_reads<Theirs>, run_point_reads<Ours>);
  add("range reads (100 rows)", "rows", s.rows, false, run_range_reads<Theirs>, run_range_reads<Ours>);
  add("reverse, ORDER BY id DESC LIMIT 10", "queries", s.rows, false, run_reverse_limit<Theirs>, run_reverse_limit<Ours>);
  add("updates (100 per transaction)", "updates", s.rows, true, run_updates<Theirs>, run_updates<Ours>);
  add("deletes (100 per transaction)", "deletes", s.rows, true, run_deletes<Theirs>, run_deletes<Ours>);
  add("sort, ORDER BY b LIMIT 10", "queries", s.rows, false, run_sorts<Theirs>, run_sorts<Ours>);
  for (const int threads : {1, 2, 4, 8}) {
    add("writers, disjoint rows, " + std::to_string(threads) + (threads == 1 ? " thread" : " threads"), "transactions", s.rows, true,
        [threads](const std::string& p, const Sizes& z) { return run_writers<Theirs>(p, z, threads, false); },
        [threads](const std::string& p, const Sizes& z) { return run_writers<Ours>(p, z, threads, false); });
  }
  add("writers, a shared hot set, 4 threads", "transactions", s.rows, true,
      [](const std::string& p, const Sizes& z) { return run_writers<Theirs>(p, z, 4, true); },
      [](const std::string& p, const Sizes& z) { return run_writers<Ours>(p, z, 4, true); });
  add("point reads under a writer, 4 readers", "reads", s.rows, false,
      [](const std::string& p, const Sizes& z) { return run_reads_under_writes<Theirs>(p, z, 4); },
      [](const std::string& p, const Sizes& z) { return run_reads_under_writes<Ours>(p, z, 4); });
  return w;
}

// --- Measuring ----------------------------------------------------------------------------

struct Measurement {
  std::vector<Run> runs;
  std::uint64_t check = 0;  // the same for every run, or it differs
  bool consistent = true;
  static double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  }
  double median_rate() const {
    std::vector<double> v;
    for (const Run& r : runs) v.push_back(static_cast<double>(r.operations) / r.seconds);
    return median_of(v);
  }
  double median_seconds() const {
    std::vector<double> v;
    for (const Run& r : runs) v.push_back(r.seconds);
    return median_of(v);
  }
  double max_seconds() const {
    double m = 0;
    for (const Run& r : runs) m = std::max(m, r.seconds);
    return m;
  }
  std::int64_t median_retries() const {
    std::vector<double> v;
    for (const Run& r : runs) v.push_back(static_cast<double>(r.retries));
    return static_cast<std::int64_t>(median_of(v));
  }
  double median_side_rate() const {
    std::vector<double> v;
    for (const Run& r : runs) v.push_back(static_cast<double>(r.side) / r.seconds);
    return median_of(v);
  }
};

void remove_database(const std::string& path) {
  for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
    const std::string file = path + suffix;
    for (int attempt = 0;; ++attempt) {
      std::error_code error;
      std::filesystem::remove(file, error);
      if (!error) break;
      if (attempt >= 50) die("cannot remove " + file + ": " + error.message());
      std::this_thread::sleep_for(std::chrono::milliseconds(20));  // a scanner holding it briefly
    }
  }
}

// The page size and the WAL mode as the file header says (bytes 16-19).
void check_header(const std::string& path, const char* engine) {
  std::ifstream in(path, std::ios::binary);
  unsigned char header[100] = {};
  in.read(reinterpret_cast<char*>(header), sizeof header);
  const unsigned page = static_cast<unsigned>(header[16]) << 8 | header[17];
  if (!in || page != 4096 || header[18] != 2 || header[19] != 2) {
    die(std::string(engine) + ": the file is not a WAL database of 4096-byte pages (" + path + ")");
  }
}

template <class Api>
void one_run(const std::string& path, const Sizes& s, const Workload& w,
             const std::function<Run(const std::string&, const Sizes&)>& run, bool keep, Measurement* m) {
  remove_database(path);
  setup<Api>(path, w.rows);
  check_header(path, Api::kName);
  const Run r = run(path, s);
  if (!keep) return;
  const std::uint64_t check = w.check_table ? table_checksum<Api>(path) : r.checksum;
  if (m->runs.empty()) {
    m->check = check;
  } else if (check != m->check) {
    m->consistent = false;
  }
  m->runs.push_back(r);
}

std::string number(double v) {
  char buffer[40];
  std::snprintf(buffer, sizeof buffer, "%.9g", v);
  return buffer;
}

std::string build_description() {
  std::string d;
#if defined(_MSC_VER) && !defined(__clang__)
  d = "MSVC " + std::to_string(_MSC_VER);
#elif defined(__clang__)
  d = "Clang " + std::to_string(__clang_major__) + "." + std::to_string(__clang_minor__);
#elif defined(__GNUC__)
  d = "GCC " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__);
#endif
#ifdef NDEBUG
  d += ", optimised (NDEBUG)";
#else
  d += ", DEBUG BUILD: the numbers mean nothing";
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  d += ", WITH A SANITIZER";
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
  d += ", WITH A SANITIZER";
#endif
#endif
  return d;
}

}  // namespace

int main(int argc, char** argv) {
  // Before SQLite initialises: no global mutex on every allocation.
  sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 0);
  double scale = 1.0;
  int repetitions = 5;
  std::string only, json_path;
  std::filesystem::path dir = std::filesystem::temp_directory_path() / "sqlio_bench";
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&]() -> std::string {
      if (i + 1 >= argc) die("missing value for " + arg);
      return argv[++i];
    };
    if (arg == "--scale") {
      scale = std::atof(value().c_str());
    } else if (arg == "--repetitions") {
      repetitions = std::max(1, std::atoi(value().c_str()));
    } else if (arg == "--only") {
      only = value();
    } else if (arg == "--json") {
      json_path = value();
    } else if (arg == "--dir") {
      dir = value();
    } else {
      die("unknown argument " + arg);
    }
  }
  std::filesystem::create_directories(dir);
  const Sizes s = sizes_for(scale);
  const std::string build = build_description();
  std::printf("sqlio_bench: sqlio %s against SQLite %s; %s; scale %g (%d rows), %d repetitions in "
              "alternating order (median rate, max time); 4096-byte pages, 8 MiB page caches, every commit durable "
              "(SQLite: WAL, synchronous=FULL, no memory statistics)\n\n",
              sqlio_libversion(), sqlite3_libversion(), build.c_str(), scale, s.rows, repetitions);
  std::printf("| Workload | sqlio | SQLite | sqlio / SQLite | notes |\n|---|---|---|---|---|\n");
  std::string json = "{\"sqlio\":\"" + std::string(sqlio_libversion()) + "\",\"sqlite\":\"" + sqlite3_libversion() +
                     "\",\"build\":\"" + build + "\",\"scale\":" + number(scale) + ",\"rows\":" + std::to_string(s.rows) +
                     ",\"repetitions\":" + std::to_string(repetitions) + ",\"workloads\":[";
  bool first = true;
  int mismatches = 0;
  const std::string theirs_path = (dir / "theirs.db").string();
  const std::string ours_path = (dir / "ours.db").string();
  for (const Workload& w : workloads(s)) {
    if (!only.empty() && w.name.find(only) == std::string::npos) continue;
    Measurement theirs, ours;
    for (int r = -1; r < repetitions; ++r) {  // r == -1: the warm-up
      const bool keep = r >= 0;
      if ((r + 2) % 2 == 0) {
        one_run<Ours>(ours_path, s, w, w.ours, keep, &ours);
        one_run<Theirs>(theirs_path, s, w, w.theirs, keep, &theirs);
      } else {
        one_run<Theirs>(theirs_path, s, w, w.theirs, keep, &theirs);
        one_run<Ours>(ours_path, s, w, w.ours, keep, &ours);
      }
    }
    remove_database(theirs_path);
    remove_database(ours_path);
    // Reads under a writer read what the writer happened to write; every
    // other workload must give one checksum, the same on both engines.
    const bool timed = w.name.find("under a writer") != std::string::npos;
    const bool same = timed || (ours.consistent && theirs.consistent && ours.check == theirs.check);
    if (!same) ++mismatches;
    std::string notes;
    if (w.name.find("writers") != std::string::npos) {
      notes = "retries: sqlio " + std::to_string(ours.median_retries()) + ", SQLite " + std::to_string(theirs.median_retries());
    } else if (timed) {
      notes = "writer commits/s: sqlio " + std::to_string(static_cast<std::int64_t>(ours.median_side_rate())) +
              ", SQLite " + std::to_string(static_cast<std::int64_t>(theirs.median_side_rate()));
    }
    if (!same) notes += " RESULTS DIFFER";
    std::printf("| %s | %.0f %s/s (max %.3f s) | %.0f %s/s (max %.3f s) | %.2f | %s |\n", w.name.c_str(), ours.median_rate(),
                w.unit.c_str(), ours.max_seconds(), theirs.median_rate(), w.unit.c_str(), theirs.max_seconds(),
                ours.median_rate() / theirs.median_rate(), notes.c_str());
    std::fflush(stdout);
    json += std::string(first ? "" : ",") + "{\"name\":\"" + w.name + "\",\"unit\":\"" + w.unit + "\"";
    for (const auto& [engine, m] : {std::make_pair("sqlio", &ours), std::make_pair("sqlite", &theirs)}) {
      json += std::string(",\"") + engine + "\":{\"median_ops_per_second\":" + number(m->median_rate()) +
              ",\"median_seconds\":" + number(m->median_seconds()) + ",\"max_seconds\":" + number(m->max_seconds()) +
              ",\"median_retries\":" + std::to_string(m->median_retries()) +
              ",\"median_side_per_second\":" + number(m->median_side_rate()) + ",\"runs\":[";
      for (std::size_t i = 0; i < m->runs.size(); ++i) {
        json += std::string(i ? "," : "") + "{\"operations\":" + std::to_string(m->runs[i].operations) +
                ",\"seconds\":" + number(m->runs[i].seconds) + "}";
      }
      json += "]}";
    }
    json += std::string(",\"same_results\":") + (same ? "true" : "false") + "}";
    first = false;
  }
  json += "]}\n";
  if (!json_path.empty()) {
    std::ofstream out(json_path, std::ios::binary);
    out << json;
  }
  if (mismatches != 0) {
    std::fprintf(stderr, "sqlio_bench: %d workload(s) gave different results on the two engines\n", mismatches);
    return 1;
  }
  return 0;
}
