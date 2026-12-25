// SQLite-style failure sweeps (ADR-0009 layer 3, roadmap M3-15):
// - out of memory at the N-th allocation, for every N, of an open, a commit
//   and a close, and of a recovery after a crash: whatever fails, the
//   database afterwards holds either the old state or the new one, SQLite's
//   integrity_check accepts it, and nothing crashes;
// - stacked failures: an I/O error at every read, write, sync and truncate
//   of a recovery, then another crash, then a clean recovery that keeps
//   every acknowledged commit.
//
// Allocations are counted by replacing the global operator new in this test
// binary; a sweep arms the counter on its own thread only.

#include "format/sqlite_codec.h"
#include "sqlio/sqlio.hpp"
#include "storage/rowid.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <new>
#include <optional>
#include <string>

namespace {

thread_local std::uint64_t allocations = 0;
thread_local std::uint64_t fail_at = 0;  // 0: never
thread_local void* watched = nullptr;
thread_local bool watch_next = false;

void* allocate(std::size_t size) {
  if (fail_at != 0 && ++allocations == fail_at) throw std::bad_alloc();
  void* p = std::malloc(size == 0 ? 1 : size);
  if (p == nullptr) throw std::bad_alloc();
  if (watch_next) {
    watched = p;
    watch_next = false;
  }
  return p;
}

void deallocate(void* p) noexcept {
  if (p == watched) watched = nullptr;
  std::free(p);
}

}  // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return allocate(size);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return allocate(size);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}
void operator delete(void* p) noexcept { deallocate(p); }
void operator delete[](void* p) noexcept { deallocate(p); }
void operator delete(void* p, std::size_t) noexcept { deallocate(p); }
void operator delete[](void* p, std::size_t) noexcept { deallocate(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { deallocate(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { deallocate(p); }

namespace sqlio {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

// Fails the n-th allocation on this thread while alive (n counts from 1).
class AllocationFailure {
 public:
  explicit AllocationFailure(std::uint64_t n) {
    allocations = 0;
    fail_at = n;
  }
  ~AllocationFailure() { fail_at = 0; }
  AllocationFailure(const AllocationFailure&) = delete;
  AllocationFailure& operator=(const AllocationFailure&) = delete;
  bool reached() const { return allocations >= fail_at; }
};

// MSVC's iterator debugging allocates in constructors declared noexcept (an
// empty std::string): failing those allocations terminates, so the
// allocation sweeps run only without it (Release, RelWithDebInfo).
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
constexpr bool kIteratorDebugging = true;
#else
constexpr bool kIteratorDebugging = false;
#endif

// FR-API-02: invalid flags return a handle. Fail the next allocation, in
// the exception message, before the Connection constructor can finish.
TEST(FailureSweepTest, CxxFailedOpenReleasesHandleOnBadAlloc) {
  if (kIteratorDebugging) GTEST_SKIP() << "MSVC iterator debugging allocates in noexcept constructors";
  const std::string filename = ":memory:";
  sqlio_db* db = nullptr;
  watch_next = true;
  const int rc = sqlio_open_v2(filename.c_str(), &db, SQLIO_OPEN_EXRESCODE, nullptr);
  EXPECT_EQ(rc, SQLIO_MISUSE);
  EXPECT_NE(db, nullptr);
  EXPECT_EQ(watched, db);
  sqlio_close(db);
  ASSERT_EQ(watched, nullptr);

  bool failed = false;
  {
    AllocationFailure failure(2);
    watch_next = true;
    try {
      cxx::Connection connection(filename, 0);
    } catch (const std::bad_alloc&) {
      failed = true;
    }
  }
  EXPECT_TRUE(failed);
  EXPECT_EQ(watched, nullptr);
}

// FR-API-01. If registration fails, ownership of the new app ends exactly
// once and the previous function must still answer newly prepared queries.
TEST(FailureSweepTest, FunctionChangesAreAtomic) {
  if (kIteratorDebugging) GTEST_SKIP() << "MSVC iterator debugging allocates in noexcept constructors";
  struct App {
    int value;
    int destroyed = 0;
  };
  const auto destroy = [](void* app) { ++static_cast<App*>(app)->destroyed; };
  const auto scalar = +[](sqlio_context* ctx, int, sqlio_value**) {
    sqlio_result_int64(ctx, static_cast<App*>(sqlio_user_data(ctx))->value);
  };
  enum class Op { kAdd, kReplace, kRemove };
  for (const char* name : {"f", "long_application_function_name"}) {
    for (Op op : {Op::kAdd, Op::kReplace, Op::kRemove}) {
      for (std::uint64_t n = 1;; ++n) {
        SCOPED_TRACE(name);
        SCOPED_TRACE(n);
        App old{10}, next{20};
        bool reached = false;
        {
          cxx::Connection db(":memory:");
          // On insertion a failed exact entry must not mask the fallback.
          const int arity = op == Op::kAdd ? -1 : 0;
          ASSERT_EQ(sqlio_create_function_v2(db.handle(), name, arity, SQLIO_UTF8, &old, scalar, nullptr, nullptr,
                                             destroy), SQLIO_OK);
          int rc;
          {
            AllocationFailure failure(n);
            rc = sqlio_create_function_v2(db.handle(), name, 0, SQLIO_UTF8, &next,
                                          op == Op::kRemove ? nullptr : scalar, nullptr, nullptr, destroy);
            reached = failure.reached();
          }
          EXPECT_EQ(rc, reached ? SQLIO_NOMEM : SQLIO_OK);
          EXPECT_EQ(next.destroyed, reached || op == Op::kRemove ? 1 : 0);
          EXPECT_EQ(old.destroyed, !reached && op != Op::kAdd ? 1 : 0);
          if (reached) {
            auto query = db.prepare(std::string("SELECT ") + name + "()");
            ASSERT_TRUE(query.step());
            EXPECT_EQ(query.column_int64(0), 10);
          }
        }
        EXPECT_EQ(next.destroyed, 1);
        EXPECT_EQ(old.destroyed, 1);
        if (!reached) break;
      }
    }
  }
}

// FR-API-01. The plan and the declared types must change together, even
// when a failed step is retried on the same prepared statement.
TEST(FailureSweepTest, RebindingPublishesMetadataWithThePlan) {
  if (kIteratorDebugging) GTEST_SKIP() << "MSVC iterator debugging allocates in noexcept constructors";
  for (std::uint64_t n = 1;; ++n) {
    SCOPED_TRACE(n);
    cxx::Connection db(":memory:");
    db.exec("CREATE TABLE t(x TEXT)");
    auto query = db.prepare("SELECT * FROM t");
    db.exec("DROP TABLE t");
    db.exec("CREATE TABLE t(y INTEGER)");
    db.exec("INSERT INTO t VALUES(42)");
    int rc;
    bool reached;
    {
      AllocationFailure failure(n);
      rc = query.try_step();
      reached = failure.reached();
    }
    EXPECT_EQ(rc, reached ? SQLIO_NOMEM : SQLIO_ROW);
    query.reset();
    ASSERT_TRUE(query.step());
    EXPECT_STREQ(query.column_name(0), "y");
    EXPECT_STREQ(sqlio_column_decltype(query.handle(), 0), "INTEGER");
    EXPECT_EQ(query.column_int64(0), 42);
    if (!reached) break;
  }
}

const char* const kPath = "/db/test.db";  // where test_support::copy_out looks

std::string record(const std::string& b) { return sqlite_format::encode_record({Value::null(), Value::of_text(b)}); }

StorageOptions created() {
  StorageOptions o;
  o.create = true;
  o.new_page_size = 1024;
  return o;
}

std::unique_ptr<Database> open_or_throw(MemoryVfs& vfs, StorageOptions options = StorageOptions()) {
  Result<std::unique_ptr<Database>> db = Database::open(vfs, kPath, options);
  if (!db.ok()) throw std::runtime_error("open: " + db.status().to_string());
  return std::move(db).value();
}

// Commits rows [first, last] of t, one commit per per_commit rows; counts
// the commits started and those acknowledged (also when a later one fails
// or throws).
struct Commits {
  int attempted = 0;
  int acknowledged = 0;
};
Status commit_rows(Database& db, std::int64_t first, std::int64_t last, std::int64_t per_commit,
                   Commits* commits = nullptr) {
  Result<VersionedTable*> t = db.table("t");
  if (!t.ok()) return t.status();
  for (std::int64_t start = first; start <= last; start += per_commit) {
    auto txn = db.manager().begin();
    for (std::int64_t i = start; i <= std::min(last, start + per_commit - 1); ++i) {
      txn->put(*t.value(), encode_rowid(i), record("row " + std::to_string(i)));
    }
    if (commits != nullptr) ++commits->attempted;
    const Status committed = db.manager().commit(*txn);
    if (!committed.ok()) return committed;
    if (commits != nullptr) ++commits->acknowledged;
  }
  return Status::Ok();
}

// The rows of t, which must be exactly 1..n with the values commit_rows
// wrote (so whole commits, not just their number); returns n.
long long checked_rows(Database& db) {
  Result<VersionedTable*> t = db.table("t");
  if (!t.ok()) throw std::runtime_error("table: " + t.status().to_string());
  auto txn = db.manager().begin();
  long long rows = 0;
  KeyRange range = KeyRange::all();
  for (;;) {
    const Result<VersionedTable::ScanBatch> batch = txn->scan(*t.value(), range, 500);
    if (!batch.ok()) throw std::runtime_error("scan: " + batch.status().to_string());
    for (const auto& row : batch.value().rows) {
      ++rows;
      if (row.key != encode_rowid(rows) || row.value != record("row " + std::to_string(rows))) {
        throw std::runtime_error("row " + std::to_string(rows) + " is not the one written");
      }
    }
    if (!batch.value().more) break;
    range = range.resume_after(batch.value().resume_key);
  }
  db.manager().rollback(*txn);
  return rows;
}

// A database with rows 1..base_rows of t, closed (self-contained file).
void make_base(MemoryVfs& vfs, std::int64_t base_rows) {
  auto db = open_or_throw(vfs, created());
  test_support::require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  test_support::require_ok(commit_rows(*db, 1, base_rows, 5), "commit");
  test_support::require_ok(db->close(), "close");
}

// After a failure and a crash: our engine reopens the database, checks its
// rows and closes it; SQLite then checks the closed file and the same rows.
long long recover_and_check(MemoryVfs& vfs, const TempDir& dir, const std::string& what) {
  vfs.crash(CrashMode::kLoseUnsynced);
  long long rows = -1;
  {
    auto db = open_or_throw(vfs);
    rows = checked_rows(*db);
    test_support::require_ok(db->close(), "close after recovery");
  }
  const std::string copy = dir.file("check.db");
  test_support::copy_out(vfs, copy);
  OracleDb sqlite(copy);
  EXPECT_EQ(sqlite.integrity_check(), "ok") << what;
  const auto summary = sqlite.query("SELECT count(*), coalesce(min(a), 0), coalesce(max(a), 0), "
                                    "coalesce(sum(b = 'row ' || a), 0) FROM t").at(0);
  const std::string n = std::to_string(rows);
  EXPECT_EQ(summary, (std::vector<std::string>{n, rows > 0 ? "1" : "0", n, n})) << what;
  return rows;
}

// Out of memory at every allocation of opening the database, committing ten
// more rows in two commits and closing: the database afterwards holds the
// ten old rows and whole commits only, at least every acknowledged one and
// at most every one started; SQLite accepts the file.
int capi_run(sqlio_db* db, const char* sql) {
  sqlio_stmt* s = nullptr;
  int rc = sqlio_prepare_v2(db, sql, -1, &s, nullptr);
  if (rc != SQLIO_OK) return rc;
  rc = sqlio_step(s);
  sqlio_finalize(s);
  return rc;
}

// A named shared in-memory database (M6-2c): out of memory at any
// allocation of a second connection's open leaves no extra user behind, so
// the database still goes with its last connection (the name is longer
// than a short string, as Django's are).
TEST(FailureSweepTest, OutOfMemoryAtEveryAllocationOfASharedMemoryOpen) {
  if (kIteratorDebugging) GTEST_SKIP() << "MSVC iterator debugging allocates in noexcept constructors";
  const char* const uri = "file:memorydb_failure_sweep?mode=memory&cache=shared";
  const int flags = SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE | SQLIO_OPEN_URI;
  for (std::uint64_t n = 1;; ++n) {
    SCOPED_TRACE(n);
    sqlio_db* first = nullptr;
    ASSERT_EQ(sqlio_open_v2(uri, &first, flags, nullptr), SQLIO_OK);
    ASSERT_EQ(capi_run(first, "CREATE TABLE t(a)"), SQLIO_DONE);
    sqlio_db* second = nullptr;
    int rc = SQLIO_OK;
    bool reached = false;
    {
      AllocationFailure failure(n);
      rc = sqlio_open_v2(uri, &second, flags, nullptr);
      reached = failure.reached();
    }
    if (rc == SQLIO_OK) {
      EXPECT_EQ(capi_run(second, "SELECT a FROM t"), SQLIO_DONE);
    }
    sqlio_close(second);
    sqlio_close(first);
    sqlio_db* again = nullptr;
    ASSERT_EQ(sqlio_open_v2(uri, &again, flags, nullptr), SQLIO_OK);
    EXPECT_EQ(capi_run(again, "CREATE TABLE t(a)"), SQLIO_DONE) << "the database outlived its connections";
    sqlio_close(again);
    if (!reached) break;
  }
}

TEST(FailureSweepTest, OutOfMemoryAtEveryAllocationOfACommit) {
  if (kIteratorDebugging) GTEST_SKIP() << "MSVC iterator debugging allocates in noexcept constructors";
  TempDir dir;
  std::uint64_t n = 1;
  int failed = 0;
  for (;; ++n) {
    SCOPED_TRACE("allocation " + std::to_string(n));
    MemoryVfs vfs;
    make_base(vfs, 10);
    bool all_ok = false;
    bool reached = false;
    Commits commits;
    {
      AllocationFailure failure(n);
      try {
        Result<std::unique_ptr<Database>> db = Database::open(vfs, kPath, StorageOptions());
        if (db.ok()) {
          const Status committed = commit_rows(*db.value(), 11, 20, 5, &commits);
          const Status closed = db.value()->close();
          all_ok = committed.ok() && closed.ok();
        }
      } catch (const std::bad_alloc&) {
      }
      reached = failure.reached();
    }
    if (!reached) {
      EXPECT_TRUE(all_ok) << "nothing failed, yet the steps did not all succeed";
      break;
    }
    ++failed;
    const long long rows = recover_and_check(vfs, dir, "allocation " + std::to_string(n));
    EXPECT_EQ((rows - 10) % 5, 0) << rows << " rows: not whole commits";
    EXPECT_GE(rows, 10 + 5 * commits.acknowledged) << "an acknowledged commit was lost";
    EXPECT_LE(rows, 10 + 5 * commits.attempted) << "rows that were never committed";
    if (::testing::Test::HasFailure()) break;
  }
  std::cout << "[ sweep ] " << failed << " allocations failed one at a time (open, two commits, close)\n";
  EXPECT_GT(failed, 50);
}
// Out of memory at every allocation of a recovery (a WAL with commits after
// a crash): the recovery fails or succeeds, and the next one keeps every
// acknowledged commit.
TEST(FailureSweepTest, OutOfMemoryAtEveryAllocationOfARecovery) {
  if (kIteratorDebugging) GTEST_SKIP() << "MSVC iterator debugging allocates in noexcept constructors";
  TempDir dir;
  int failed = 0;
  for (std::uint64_t n = 1;; ++n) {
    SCOPED_TRACE("allocation " + std::to_string(n));
    MemoryVfs vfs;
    make_base(vfs, 10);
    {
      auto db = open_or_throw(vfs);
      test_support::require_ok(commit_rows(*db, 11, 30, 4), "commit");  // acknowledged: durable
      vfs.crash(CrashMode::kLoseUnsynced);  // the WAL is left for recovery
    }
    bool reached = false;
    {
      AllocationFailure failure(n);
      try {
        Result<std::unique_ptr<Database>> db = Database::open(vfs, kPath, StorageOptions());
        if (db.ok()) (void)checked_rows(*db.value());
      } catch (const std::exception&) {  // std::bad_alloc, or a helper's error from it
      }
      reached = failure.reached();
    }
    if (!reached) break;
    ++failed;
    EXPECT_EQ(recover_and_check(vfs, dir, "allocation " + std::to_string(n)), 30);
    if (::testing::Test::HasFailure()) break;
  }
  std::cout << "[ sweep ] " << failed << " allocations failed one at a time (recovery)\n";
  EXPECT_GT(failed, 20);
}

// Stacked failures, as SQLite tests them: an I/O error at the k-th read,
// write, sync or truncate of a recovery, then a crash keeping a random
// part of what was not synced, then a clean recovery: every acknowledged
// commit is there.
TEST(FailureSweepTest, AnIoErrorDuringRecoveryThenACrashLosesNothing) {
  TempDir dir;
  int failed = 0;
  for (const VfsOp op : {VfsOp::kRead, VfsOp::kWrite, VfsOp::kSync, VfsOp::kTruncate}) {
    for (std::uint64_t k = 1;; ++k) {
      SCOPED_TRACE("operation " + std::to_string(static_cast<int>(op)) + " #" + std::to_string(k));
      MemoryVfs vfs;
      make_base(vfs, 10);
      {
        auto db = open_or_throw(vfs);
        test_support::require_ok(commit_rows(*db, 11, 30, 4), "commit");
        vfs.crash(CrashMode::kLoseUnsynced);
      }
      const std::uint64_t before = vfs.operation_count(op);
      vfs.fail_operation(op, k, Status(StatusCode::kIoError, "injected"));
      {
        Result<std::unique_ptr<Database>> db = Database::open(vfs, kPath, StorageOptions());
        if (db.ok()) {
          try {
            (void)checked_rows(*db.value());
          } catch (const std::exception&) {  // the injected error, reported as an exception by the helper
          }
          (void)db.value()->close();
        }
      }
      const bool reached = vfs.operation_count(op) - before >= k;
      vfs.crash(CrashMode::kRandom, k);
      if (!reached) break;  // the recovery and close need fewer such operations
      ++failed;
      EXPECT_EQ(recover_and_check(vfs, dir, "I/O error then crash"), 30);
      if (::testing::Test::HasFailure()) return;
    }
  }
  std::cout << "[ sweep ] " << failed << " I/O errors during recovery, each followed by a crash\n";
  EXPECT_GT(failed, 10);
}

// Out of memory at every allocation of opening the database and a DDL
// commit (DROP TABLE t, CREATE TABLE u with AUTOINCREMENT, a row in u):
// the same database then commits the DDL that is still to do (a failure
// leaves no page of the failed commit behind), and after a crash the file
// holds the old schema or the new one, which SQLite accepts.
TEST(FailureSweepTest, OutOfMemoryAtEveryAllocationOfADdlCommit) {
  if (kIteratorDebugging) GTEST_SKIP() << "MSVC iterator debugging allocates in noexcept constructors";
  TempDir dir;
  int failed = 0;
  // The DDL, if t is still there; OK when done or nothing is left to do.
  const auto ddl = [](Database& db) -> Status {
    if (!db.table("t").ok()) return Status::Ok();
    auto txn = db.manager().begin();
    Status status = db.drop_table(*txn, "t", false);
    if (status.ok()) status = db.create_table(*txn, "CREATE TABLE u(a INTEGER PRIMARY KEY AUTOINCREMENT, b)");
    if (!status.ok()) {
      db.manager().rollback(*txn);
      return status;
    }
    const Result<std::optional<ResolvedTable>> u = db.resolve_table(*txn, "u");
    if (!u.ok() || !u.value() || u.value()->table == nullptr) {
      db.manager().rollback(*txn);
      return Status(StatusCode::kMisuse, "u is not open in the transaction that created it");
    }
    txn->put(*u.value()->table, encode_rowid(1), record("u"));
    return db.manager().commit(*txn);
  };
  for (std::uint64_t n = 1;; ++n) {
    SCOPED_TRACE("allocation " + std::to_string(n));
    MemoryVfs vfs;
    make_base(vfs, 10);
    bool reached = false;
    std::unique_ptr<Database> db;
    Status first = Status::Ok();
    {
      AllocationFailure failure(n);
      try {
        Result<std::unique_ptr<Database>> opened = Database::open(vfs, kPath, StorageOptions());
        if (opened.ok()) {
          db = std::move(opened).value();
          first = ddl(*db);
        }
      } catch (const std::bad_alloc&) {
        first = Status(StatusCode::kNoMemory, "thrown");
      }
      reached = failure.reached();
    }
    if (!reached) {
      EXPECT_TRUE(db != nullptr && first.ok()) << first.to_string();
      break;
    }
    ++failed;
    if (db != nullptr) {
      // The log may have failed (outcome unknown): then nothing commits.
      const Status again = ddl(*db);
      EXPECT_TRUE(again.ok() || again.code() == StatusCode::kCommitOutcomeUnknown) << again.to_string();
      (void)db->close();
      db.reset();
    }
    vfs.crash(CrashMode::kLoseUnsynced);
    {
      auto reopened = open_or_throw(vfs);
      test_support::require_ok(reopened->close(), "close after recovery");
    }
    const std::string copy = dir.file("check.db");
    test_support::copy_out(vfs, copy);
    OracleDb sqlite(copy);
    EXPECT_EQ(sqlite.integrity_check(), "ok");
    const std::string names =
        sqlite.query("SELECT group_concat(name) FROM (SELECT name FROM sqlite_schema ORDER BY name)").at(0).at(0);
    if (names == "t") {
      EXPECT_EQ(sqlite.query("SELECT count(*) FROM t").at(0).at(0), "10");
    } else {
      EXPECT_EQ(names, "sqlite_sequence,u");
      EXPECT_EQ(sqlite.query("SELECT b FROM u").at(0).at(0), "u");
    }
    if (::testing::Test::HasFailure()) break;
  }
  std::cout << "[ sweep ] " << failed << " allocations failed one at a time (open, a DDL commit)\n";
  EXPECT_GT(failed, 50);
}

}  // namespace
}  // namespace sqlio
