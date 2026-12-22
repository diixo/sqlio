// sqlite_mt_bench (roadmap M4.5-1): the same workloads through sqlite-mt's C
// ABI and SQLite 3.55.0's C API, with the same durability (sqlite-mt makes
// every commit durable; SQLite runs with journal_mode=WAL and
// synchronous=FULL), the same page size (4096) and the same data. Each
// workload is set up untimed, warmed up, then timed `--repetitions` times
// on a fresh database; its result is checked alike on both engines (a
// checksum of every row), so that a fast engine cannot also be a wrong one.
//
// Concurrent writers use each engine's way: SQLite's BEGIN IMMEDIATE (one
// writer at a time, the others wait in busy_timeout), sqlite-mt's plain
// BEGIN with a retry after a conflict (SQLITE_BUSY_SNAPSHOT).
//
// Usage: sqlite_mt_bench [--scale S] [--repetitions N] [--only NAME]
//                        [--json FILE] [--dir DIR]
// Prints a Markdown table; --json writes every measurement.

#include "sqlite_mt/sqlite_mt.h"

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
#include <random>
#include <stdexcept>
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
  static int busy_timeout(Db* db, int ms) { return sqlite3_busy_timeout(db, ms); }
  static const char* errmsg(Db* db) { return sqlite3_errmsg(db); }
  // WAL (kept in the file) and full durability (per connection), as
  // sqlite-mt always has.
  static const char* setup_sql() { return "PRAGMA page_size=4096; PRAGMA journal_mode=WAL"; }
  static const char* connection_sql() { return "PRAGMA synchronous=FULL"; }
  static const char* write_begin() { return "BEGIN IMMEDIATE"; }
};

struct Ours {
  using Db = sqlite_mt_db;
  using Stmt = sqlite_mt_stmt;
  static constexpr const char* kName = "sqlite-mt";
  static int open(const char* path, Db** db) {
    return sqlite_mt_open_v2(path, db, SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_CREATE, nullptr);
  }
  static int close(Db* db) { return sqlite_mt_close_v2(db); }
  static int prepare(Db* db, const char* sql, Stmt** st, const char** tail) {
    return sqlite_mt_prepare_v2(db, sql, -1, st, tail);
  }
  static int step(Stmt* st) { return sqlite_mt_step(st); }
  static int reset(Stmt* st) { return sqlite_mt_reset(st); }
  static int finalize(Stmt* st) { return sqlite_mt_finalize(st); }
  static int bind_int64(Stmt* st, int i, std::int64_t v) { return sqlite_mt_bind_int64(st, i, v); }
  static int bind_text(Stmt* st, int i, const std::string& v) {
    return sqlite_mt_bind_text(st, i, v.data(), static_cast<int>(v.size()), SQLITE_MT_TRANSIENT);
  }
  static std::int64_t column_int64(Stmt* st, int c) { return sqlite_mt_column_int64(st, c); }
  static std::string column_text(Stmt* st, int c) {
    const auto* t = reinterpret_cast<const char*>(sqlite_mt_column_text(st, c));
    return t == nullptr ? std::string() : std::string(t, static_cast<std::size_t>(sqlite_mt_column_bytes(st, c)));
  }
  static int busy_timeout(Db* db, int ms) { return sqlite_mt_busy_timeout(db, ms); }
  static const char* errmsg(Db* db) { return sqlite_mt_errmsg(db); }
  static const char* setup_sql() { return ""; }  // a WAL in SQLite's format, every commit durable, 4096-byte pages
  static const char* connection_sql() { return ""; }
  static const char* write_begin() { return "BEGIN"; }
};

constexpr int kOk = 0;
constexpr int kBusy = 5;
constexpr int kRow = 100;
constexpr int kDone = 101;

[[noreturn]] void die(const std::string& what) {
  std::fprintf(stderr, "sqlite_mt_bench: %s\n", what.c_str());
  std::exit(2);
}

template <class Api>
class Connection {
 public:
  explicit Connection(const std::string& path) {
    if (Api::open(path.c_str(), &db_) != kOk) die(std::string(Api::kName) + ": cannot open " + path);
    Api::busy_timeout(db_, 30000);
    must(Api::connection_sql());  // per connection (SQLite's synchronous)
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

 private:
  typename Api::Db* db_ = nullptr;
  std::vector<std::pair<std::string, typename Api::Stmt*>> cache_;
};

// Runs `body` in a write transaction, again after a conflict or a busy
// writer (a commit that failed rolled back); returns how many retries.
template <class Api>
int write_transaction(Connection<Api>& c, const std::function<int()>& body) {
  for (int retries = 0;; ++retries) {
    int rc = c.exec(Api::write_begin());
    if (rc == kOk) rc = body();
    if (rc == kOk) rc = c.exec("COMMIT");
    if (rc == kOk) return retries;
    c.exec("ROLLBACK");  // harmless when the failed commit already rolled back
    if (rc != kBusy) die(std::string(Api::kName) + ": a write transaction failed: " + Api::errmsg(c.db()));
    if (retries > 100000) die("too many retries");
  }
}

// FNV-1a over every row of t, in rowid order.
template <class Api>
std::uint64_t checksum(Connection<Api>& c) {
  std::uint64_t h = 1469598103934665603ULL;
  auto* st = c.statement("SELECT id, a, b FROM t ORDER BY id");
  while (Api::step(st) == kRow) {
    const std::string row = std::to_string(Api::column_int64(st, 0)) + "|" + std::to_string(Api::column_int64(st, 1)) +
                            "|" + Api::column_text(st, 2) + "\n";
    for (const char ch : row) h = (h ^ static_cast<unsigned char>(ch)) * 1099511628211ULL;
  }
  Api::reset(st);
  return h;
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
  int concurrent;    // transactions per writer thread, kPerTxn UPDATEs each
  double read_seconds;
};
constexpr int kRange = 100;
constexpr int kPerTxn = 100;
constexpr int kConcurrentUpdates = 5;

Sizes sizes_for(double scale) {
  const auto n = [scale](double base) { return std::max(1, static_cast<int>(base * scale)); };
  return {n(100000), n(1000), n(100000), n(100000), n(2000), n(20000), n(20000), n(200), n(200), std::max(0.2, 2.0 * scale)};
}

std::string payload(std::int64_t i) { return "value-" + std::to_string(i * 7919 % 100003); }

template <class Api>
void populate(Connection<Api>& c, int rows) {
  c.must("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b TEXT)");
  c.must("BEGIN");
  auto* st = c.statement("INSERT INTO t VALUES (?1, ?2, ?3)");
  for (int i = 1; i <= rows; ++i) {
    Api::reset(st);
    Api::bind_int64(st, 1, i);
    Api::bind_int64(st, 2, i % 1000);
    Api::bind_text(st, 3, payload(i));
    if (Api::step(st) != kDone) die(std::string(Api::kName) + ": populate");
  }
  c.must("COMMIT");
}

// One workload: `setup` (untimed) then `run` (timed) on a fresh database at
// `path`; `run` returns the operations it did. `check` gives the result to
// compare (0 when it depends on timing).
struct Workload {
  std::string name;
  std::string unit;  // what an operation is
  std::function<void(const std::string& path, const Sizes&)> setup_theirs, setup_ours;
  std::function<std::int64_t(const std::string& path, const Sizes&)> run_theirs, run_ours;
  std::function<std::uint64_t(const std::string& path)> check_theirs, check_ours;
};

template <class Api>
void open_and_setup(const std::string& path, const std::function<void(Connection<Api>&)>& f) {
  Connection<Api> c(path);
  c.must(Api::setup_sql());
  f(c);
}

template <class Api>
std::uint64_t check_rows(const std::string& path) {
  Connection<Api> c(path);
  return checksum(c);
}

template <class Api>
void setup_populated(const std::string& path, const Sizes& s) {
  open_and_setup<Api>(path, [&](Connection<Api>& c) { populate(c, s.rows); });
}

template <class Api>
void setup_empty(const std::string& path, const Sizes&) {
  open_and_setup<Api>(path, [](Connection<Api>& c) { c.must("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b TEXT)"); });
}

template <class Api>
std::int64_t run_insert_autocommit(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  for (int i = 1; i <= s.autocommit; ++i) {
    auto* st = c.statement("INSERT INTO t VALUES (?1, ?2, ?3)");
    Api::bind_int64(st, 1, i);
    Api::bind_int64(st, 2, i % 1000);
    Api::bind_text(st, 3, payload(i));
    if (Api::step(st) != kDone) die(std::string(Api::kName) + ": insert");
  }
  return s.autocommit;
}

template <class Api>
std::int64_t run_insert_batch(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  c.must("BEGIN");
  for (int i = 1; i <= s.batch; ++i) {
    auto* st = c.statement("INSERT INTO t VALUES (?1, ?2, ?3)");
    Api::bind_int64(st, 1, i);
    Api::bind_int64(st, 2, i % 1000);
    Api::bind_text(st, 3, payload(i));
    if (Api::step(st) != kDone) die(std::string(Api::kName) + ": insert");
  }
  c.must("COMMIT");
  return s.batch;
}

template <class Api>
std::int64_t run_point_reads(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  std::mt19937_64 rng(1);
  std::int64_t found = 0;
  for (int i = 0; i < s.point_reads; ++i) {
    auto* st = c.statement("SELECT a, b FROM t WHERE id = ?1");
    Api::bind_int64(st, 1, static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1);
    while (Api::step(st) == kRow) found += Api::column_int64(st, 0) >= 0 ? 1 : 0;
  }
  if (found != s.point_reads) die(std::string(Api::kName) + ": point reads found " + std::to_string(found));
  return s.point_reads;
}

template <class Api>
std::int64_t run_range_reads(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  std::mt19937_64 rng(2);
  std::int64_t rows = 0;
  for (int i = 0; i < s.range_reads; ++i) {
    auto* st = c.statement("SELECT id, a, b FROM t WHERE id BETWEEN ?1 AND ?2");
    const std::int64_t low = static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(std::max(1, s.rows - kRange))) + 1;
    Api::bind_int64(st, 1, low);
    Api::bind_int64(st, 2, low + kRange - 1);
    while (Api::step(st) == kRow) ++rows;
  }
  return rows;
}

template <class Api>
std::int64_t run_updates(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  std::mt19937_64 rng(3);
  for (int done = 0; done < s.updates; done += kPerTxn) {
    c.must("BEGIN");
    for (int k = 0; k < kPerTxn; ++k) {
      auto* st = c.statement("UPDATE t SET a = a + 1, b = ?2 WHERE id = ?1");
      const std::int64_t id = static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1;
      Api::bind_int64(st, 1, id);
      Api::bind_text(st, 2, payload(id + 1));
      if (Api::step(st) != kDone) die(std::string(Api::kName) + ": update");
    }
    c.must("COMMIT");
  }
  return s.updates;
}

template <class Api>
std::int64_t run_deletes(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  const int deletes = std::min(s.deletes, s.rows);
  for (int done = 0; done < deletes; done += kPerTxn) {
    c.must("BEGIN");
    for (int k = done; k < std::min(deletes, done + kPerTxn); ++k) {
      auto* st = c.statement("DELETE FROM t WHERE id = ?1");
      Api::bind_int64(st, 1, static_cast<std::int64_t>(k) * 3 % s.rows + 1);  // spread over the table
      if (Api::step(st) != kDone) die(std::string(Api::kName) + ": delete");
    }
    c.must("COMMIT");
  }
  return deletes;
}

template <class Api>
std::int64_t run_sorts(const std::string& path, const Sizes& s) {
  Connection<Api> c(path);
  std::int64_t rows = 0;
  for (int i = 0; i < s.sorts; ++i) {
    auto* st = c.statement("SELECT id, b FROM t ORDER BY b LIMIT 10");
    while (Api::step(st) == kRow) ++rows;
  }
  if (rows != static_cast<std::int64_t>(s.sorts) * std::min(10, s.rows)) die(std::string(Api::kName) + ": sort rows");
  return s.sorts;
}

// `threads` writers, each with its own connection, each committing
// s.concurrent transactions of kConcurrentUpdates UPDATEs: on rows of its
// own (`overlapping` false) or on a hot set every writer shares.
template <class Api>
std::int64_t run_writers(const std::string& path, const Sizes& s, int threads, bool overlapping) {
  std::vector<std::thread> workers;
  std::atomic<std::int64_t> retries{0};
  for (int w = 0; w < threads; ++w) {
    workers.emplace_back([&, w] {
      Connection<Api> c(path);
      std::mt19937_64 rng(static_cast<std::uint64_t>(100 + w));
      for (int t = 0; t < s.concurrent; ++t) {
        // The rows first: a retry updates the same ones, so the final state
        // does not depend on how many retries each engine needed.
        std::int64_t ids[kConcurrentUpdates];
        const std::int64_t span = std::max<std::int64_t>(1, overlapping ? 64 : s.rows / threads);
        const std::int64_t base = overlapping ? 0 : span * w;
        for (std::int64_t& id : ids) id = base + static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(span)) + 1;
        retries += write_transaction<Api>(c, [&]() -> int {
          for (const std::int64_t id : ids) {
            auto* st = c.statement("UPDATE t SET a = a + 1 WHERE id = ?1");
            Api::bind_int64(st, 1, id);
            const int rc = Api::step(st);
            if (rc != kDone) return rc;
          }
          return kOk;
        });
      }
    });
  }
  for (auto& t : workers) t.join();
  return static_cast<std::int64_t>(threads) * s.concurrent;
}

// One writer updating as fast as it can and `readers` threads doing point
// reads for s.read_seconds; the reads are the operations.
template <class Api>
std::int64_t run_reads_under_writes(const std::string& path, const Sizes& s, int readers) {
  std::atomic<bool> stop{false};
  std::atomic<std::int64_t> reads{0};
  std::atomic<std::int64_t> failed_reads{0};
  std::thread writer([&] {
    Connection<Api> c(path);
    std::mt19937_64 rng(7);
    while (!stop) {
      write_transaction<Api>(c, [&]() -> int {
        auto* st = c.statement("UPDATE t SET a = a + 1 WHERE id = ?1");
        Api::bind_int64(st, 1, static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1);
        return Api::step(st) == kDone ? kOk : kBusy;
      });
    }
  });
  std::vector<std::thread> workers;
  for (int r = 0; r < readers; ++r) {
    workers.emplace_back([&, r] {
      Connection<Api> c(path);
      std::mt19937_64 rng(static_cast<std::uint64_t>(200 + r));
      std::int64_t mine = 0;
      while (!stop) {
        auto* st = c.statement("SELECT a FROM t WHERE id = ?1");
        Api::bind_int64(st, 1, static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(s.rows)) + 1);
        int rc = Api::step(st);
        if (rc == kRow) {
          ++mine;  // only a read that found its row counts
          rc = Api::step(st);
        }
        if (rc != kDone) failed_reads += 1;
      }
      reads += mine;
    });
  }
  std::this_thread::sleep_for(std::chrono::duration<double>(s.read_seconds));
  stop = true;
  writer.join();
  for (auto& t : workers) t.join();
  if (failed_reads != 0) die(std::string(Api::kName) + ": " + std::to_string(failed_reads.load()) + " reads failed under the writer");
  return reads;
}

template <class Run>
std::function<std::int64_t(const std::string&, const Sizes&)> as_run(Run run) {
  return [run](const std::string& path, const Sizes& s) { return run(path, s); };
}

std::vector<Workload> workloads() {
  std::vector<Workload> w;
  const auto add = [&w](std::string name, std::string unit, bool populated, auto run_theirs, auto run_ours, bool checked) {
    Workload x;
    x.name = std::move(name);
    x.unit = std::move(unit);
    x.setup_theirs = populated ? setup_populated<Theirs> : setup_empty<Theirs>;
    x.setup_ours = populated ? setup_populated<Ours> : setup_empty<Ours>;
    x.run_theirs = as_run(run_theirs);
    x.run_ours = as_run(run_ours);
    if (checked) {
      x.check_theirs = check_rows<Theirs>;
      x.check_ours = check_rows<Ours>;
    }
    w.push_back(std::move(x));
  };
  add("insert, one commit each", "rows", false, run_insert_autocommit<Theirs>, run_insert_autocommit<Ours>, true);
  add("insert, one transaction", "rows", false, run_insert_batch<Theirs>, run_insert_batch<Ours>, true);
  add("point reads", "reads", true, run_point_reads<Theirs>, run_point_reads<Ours>, true);
  add("range reads (100 rows)", "rows", true, run_range_reads<Theirs>, run_range_reads<Ours>, true);
  add("updates (100 per transaction)", "updates", true, run_updates<Theirs>, run_updates<Ours>, true);
  add("deletes (100 per transaction)", "deletes", true, run_deletes<Theirs>, run_deletes<Ours>, true);
  add("sort, ORDER BY b LIMIT 10", "queries", true, run_sorts<Theirs>, run_sorts<Ours>, true);
  for (const int threads : {1, 2, 4, 8}) {
    add("writers, disjoint rows, " + std::to_string(threads) + " threads", "transactions", true,
        [threads](const std::string& p, const Sizes& s) { return run_writers<Theirs>(p, s, threads, false); },
        [threads](const std::string& p, const Sizes& s) { return run_writers<Ours>(p, s, threads, false); }, true);
  }
  add("writers, a shared hot set, 4 threads", "transactions", true,
      [](const std::string& p, const Sizes& s) { return run_writers<Theirs>(p, s, 4, true); },
      [](const std::string& p, const Sizes& s) { return run_writers<Ours>(p, s, 4, true); }, true);
  add("point reads under a writer, 4 readers", "reads", true,
      [](const std::string& p, const Sizes& s) { return run_reads_under_writes<Theirs>(p, s, 4); },
      [](const std::string& p, const Sizes& s) { return run_reads_under_writes<Ours>(p, s, 4); }, false);
  return w;
}

// --- Measuring ----------------------------------------------------------------------------

struct Measurement {
  std::vector<double> seconds;
  std::int64_t operations = 0;
  std::uint64_t check = 0;
  double median() const {
    std::vector<double> v = seconds;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  }
  double p95() const {
    std::vector<double> v = seconds;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<std::size_t>(0.95 * static_cast<double>(v.size())))];
  }
  double ops_per_second() const { return static_cast<double>(operations) / median(); }
};

void remove_database(const std::string& path) {
  std::error_code ignored;
  for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
    std::filesystem::remove(path + suffix, ignored);
  }
}

Measurement measure(const std::string& path, const Sizes& s, int repetitions,
                    const std::function<void(const std::string&, const Sizes&)>& setup,
                    const std::function<std::int64_t(const std::string&, const Sizes&)>& run,
                    const std::function<std::uint64_t(const std::string&)>& check) {
  Measurement m;
  for (int r = -1; r < repetitions; ++r) {  // r == -1: the warm-up
    remove_database(path);
    setup(path, s);
    const Clock::time_point start = Clock::now();
    const std::int64_t ops = run(path, s);
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    if (r < 0) continue;
    m.seconds.push_back(seconds);
    m.operations = ops;
    if (check) m.check = check(path);
  }
  remove_database(path);
  return m;
}

std::string json_escape(const std::string& s) {
  std::string out;
  for (const char ch : s) {
    if (ch == '"' || ch == '\\') out += '\\';
    out += ch;
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  double scale = 1.0;
  int repetitions = 5;
  std::string only, json_path;
  std::filesystem::path dir = std::filesystem::temp_directory_path() / "sqlite_mt_bench";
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
  std::printf("sqlite_mt_bench: %s against SQLite %s, scale %g, %d repetitions (median, p95), pages of 4096 bytes, "
              "every commit durable (SQLite: WAL, synchronous=FULL)\n\n",
              sqlite_mt_libversion(), sqlite3_libversion(), scale, repetitions);
  std::printf("| Workload | sqlite-mt | SQLite | sqlite-mt / SQLite |\n|---|---|---|---|\n");
  std::string json = "{\"sqlite_mt\":\"" + std::string(sqlite_mt_libversion()) + "\",\"sqlite\":\"" + sqlite3_libversion() +
                     "\",\"scale\":" + std::to_string(scale) + ",\"repetitions\":" + std::to_string(repetitions) +
                     ",\"workloads\":[";
  bool first = true;
  int mismatches = 0;
  for (const Workload& w : workloads()) {
    if (!only.empty() && w.name.find(only) == std::string::npos) continue;
    const Measurement theirs =
        measure((dir / "theirs.db").string(), s, repetitions, w.setup_theirs, w.run_theirs, w.check_theirs);
    const Measurement ours = measure((dir / "ours.db").string(), s, repetitions, w.setup_ours, w.run_ours, w.check_ours);
    const bool same = !w.check_ours || theirs.check == ours.check;
    if (!same) ++mismatches;
    std::printf("| %s | %.0f %s/s (p95 %.3f s) | %.0f %s/s (p95 %.3f s) | %.2f%s |\n", w.name.c_str(), ours.ops_per_second(),
                w.unit.c_str(), ours.p95(), theirs.ops_per_second(), w.unit.c_str(), theirs.p95(),
                ours.ops_per_second() / theirs.ops_per_second(), same ? "" : " (RESULTS DIFFER)");
    std::fflush(stdout);
    json += std::string(first ? "" : ",") + "{\"name\":\"" + json_escape(w.name) + "\",\"unit\":\"" + w.unit + "\"";
    for (const auto& [engine, m] : {std::make_pair("sqlite_mt", &ours), std::make_pair("sqlite", &theirs)}) {
      json += std::string(",\"") + engine + "\":{\"operations\":" + std::to_string(m->operations) +
              ",\"median_seconds\":" + std::to_string(m->median()) + ",\"p95_seconds\":" + std::to_string(m->p95()) +
              ",\"ops_per_second\":" + std::to_string(m->ops_per_second()) + ",\"seconds\":[";
      for (std::size_t i = 0; i < m->seconds.size(); ++i) json += (i ? "," : "") + std::to_string(m->seconds[i]);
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
    std::fprintf(stderr, "sqlite_mt_bench: %d workload(s) gave different results on the two engines\n", mismatches);
    return 1;
  }
  return 0;
}
