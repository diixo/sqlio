// Sessions and prepared statements (roadmap M4-8; ADR-0008): scripts run
// statement by statement through the prepare tail on SQLite 3.55.0 and on
// sqlio, over copies of one file, with the same results, error
// classes, change counters and autocommit state; then ADR-0008's cases:
// counters of the attempt that committed, autocommit retry, a SELECT
// reading on after COMMIT and failing with ABORT after ROLLBACK, txn_state,
// stmt_readonly, binding, interrupts.

#include "api/session.h"

#include "core/metrics.h"
#include "core/test_points.h"
#include "sql/parser.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sqlio {
namespace api {
namespace {

using test_support::TempDir;

// One statement's outcome on an engine.
struct Outcome {
  StatusCode code = StatusCode::kOk;
  std::vector<std::vector<std::string>> rows;
  std::int64_t changes = 0;
  std::int64_t total_changes = 0;
  std::int64_t last_rowid = 0;
  bool autocommit = true;
};

std::string text_of(const Value& v) {
  switch (v.type) {
    case Value::Type::kNull: return "NULL";
    case Value::Type::kInteger: return std::to_string(v.integer);
    case Value::Type::kReal: return std::to_string(v.real) + "r";
    case Value::Type::kText: return "'" + v.bytes + "'";
    default: return "x" + std::to_string(v.bytes.size());
  }
}

std::vector<Outcome> run_theirs(sqlite3* db, const std::string& script) {
  std::vector<Outcome> out;
  const char* rest = script.c_str();
  while (*rest != '\0') {
    sqlite3_stmt* stmt = nullptr;
    const char* tail = nullptr;
    int rc = sqlite3_prepare_v2(db, rest, -1, &stmt, &tail);
    if (rc == SQLITE_OK && stmt == nullptr) break;  // only spaces left
    Outcome o;
    if (rc == SQLITE_OK) {
      while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::vector<std::string> row;
        for (int c = 0; c < sqlite3_column_count(stmt); ++c) {
          switch (sqlite3_column_type(stmt, c)) {
            case SQLITE_NULL: row.push_back("NULL"); break;
            case SQLITE_INTEGER: row.push_back(std::to_string(sqlite3_column_int64(stmt, c))); break;
            case SQLITE_FLOAT: row.push_back(std::to_string(sqlite3_column_double(stmt, c)) + "r"); break;
            case SQLITE_TEXT: row.push_back("'" + std::string(reinterpret_cast<const char*>(sqlite3_column_text(stmt, c))) + "'"); break;
            default: row.push_back("x" + std::to_string(sqlite3_column_bytes(stmt, c))); break;
          }
        }
        o.rows.push_back(std::move(row));
      }
      if (rc == SQLITE_DONE) rc = SQLITE_OK;
    }
    if (rc != SQLITE_OK) {
      switch (sqlite3_errcode(db) & 0xff) {
        case SQLITE_CONSTRAINT: o.code = StatusCode::kConstraint; break;
        case SQLITE_MISMATCH: o.code = StatusCode::kMismatch; break;
        default: o.code = StatusCode::kError; break;
      }
      o.rows.clear();
    }
    sqlite3_finalize(stmt);
    o.changes = sqlite3_changes64(db);
    o.total_changes = sqlite3_total_changes64(db);
    o.last_rowid = sqlite3_last_insert_rowid(db);
    o.autocommit = sqlite3_get_autocommit(db) != 0;
    const bool failed_prepare = stmt == nullptr && o.code != StatusCode::kOk;
    out.push_back(std::move(o));
    if (failed_prepare) break;  // its tail is where it stopped, not the statement's end
    rest = tail;
  }
  return out;
}

std::vector<Outcome> run_ours(Session& session, const std::string& script) {
  std::vector<Outcome> out;
  std::string_view rest = script;
  while (!rest.empty()) {
    std::size_t tail = 0;
    Result<std::unique_ptr<Statement>> prepared = session.prepare(rest, &tail);
    Outcome o;
    if (prepared.ok() && prepared.value() == nullptr) break;
    if (!prepared.ok()) {
      o.code = prepared.status().code();
    } else {
      Statement& st = *prepared.value();
      for (;;) {
        Result<bool> row = st.step();
        if (!row.ok()) {
          o.code = row.status().code();
          o.rows.clear();
          break;
        }
        if (!row.value()) break;
        std::vector<std::string> values;
        for (std::int32_t c = 0; c < st.column_count(); ++c) values.push_back(text_of(st.column(c)));
        o.rows.push_back(std::move(values));
      }
    }
    o.changes = session.changes();
    o.total_changes = session.total_changes();
    o.last_rowid = session.last_insert_rowid();
    o.autocommit = session.autocommit();
    out.push_back(std::move(o));
    rest = rest.substr(tail);
  }
  return out;
}

// Copies of one file, a SQLite connection and a session.
class Pair {
 public:
  explicit Pair(const std::string& setup) {
    const std::string theirs = dir_.file("theirs.db");
    const std::string ours = dir_.file("ours.db");
    {
      test_support::OracleDb db(theirs);
      db.exec(setup);
    }
    std::filesystem::copy_file(theirs, ours);
    if (sqlite3_open(theirs.c_str(), &theirs_) != SQLITE_OK) std::abort();
    db_ = std::move(Database::open(vfs_, ours)).value();
  }
  ~Pair() { sqlite3_close(theirs_); }
  sqlite3* theirs() { return theirs_; }
  Database& db() { return *db_; }

 private:
  TempDir dir_;
  OsVfs vfs_;
  sqlite3* theirs_ = nullptr;
  std::unique_ptr<Database> db_;
};

const char* const kSetup =
    "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n NUMERIC);"
    "INSERT INTO t VALUES (1, 'a', 1), (2, 'b', 2), (3, 'c', 3);";

// M4.5-6b, NFR-PERF-01, FR-SQL-01: count actual storage visits, not time.
// Reversing even a narrow projection of the whole table is still a full scan.
TEST(SessionTest, ReverseRowidLimitStopsEarly) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  Pair p("PRAGMA page_size=512; CREATE TABLE t(id INTEGER PRIMARY KEY, v INTEGER);"
         "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<10000)"
         " INSERT INTO t SELECT i*3, i%5 FROM n;");
  Session session(p.db());
  struct Query {
    const char* sql;
    std::size_t max_visits;
  };
  const Query queries[] = {
      {"SELECT id FROM t ORDER BY id DESC LIMIT 10", 11},  // ten results and one lookahead
      {"SELECT id FROM t WHERE id BETWEEN 420 AND 23873 AND v=2 ORDER BY id DESC LIMIT 10 OFFSET 80", 600},
      {"SELECT id FROM t WHERE id<19000 AND v=1 ORDER BY rowid DESC LIMIT 10 OFFSET 4", 200}};
  for (const auto& query : queries) {
    SCOPED_TRACE(query.sql);
    std::size_t visits = 0;
    test_points::ScopedHandler count("storage.durable_table.scan.row", [&] { ++visits; });
    const auto ours = run_ours(session, query.sql);
    const auto theirs = run_theirs(p.theirs(), query.sql);
    ASSERT_EQ(ours.size(), 1u);
    ASSERT_EQ(theirs.size(), 1u);
    ASSERT_EQ(ours.front().code, StatusCode::kOk);
    ASSERT_EQ(theirs.front().rows.size(), 10u);
    EXPECT_EQ(ours.front().rows, theirs.front().rows);
    EXPECT_GE(visits, 10u);
    EXPECT_LE(visits, query.max_visits) << "a LIMIT must not read the entire range";
  }
}

TEST(SessionTest, ScriptsRunAsInSqlite) {
  const std::vector<std::string> scripts = {
      "SELECT * FROM t; INSERT INTO t VALUES (10, 'x', '7'); SELECT id, n, typeof(n) FROM t WHERE id = 10;",
      "UPDATE t SET v = 'u' WHERE id < 3; SELECT v FROM t; DELETE FROM t WHERE id = 3; SELECT * FROM t;",
      "BEGIN; INSERT INTO t VALUES (20, 'y', 1); INSERT INTO t VALUES (21, 'z', 2); COMMIT; SELECT id FROM t ORDER BY id;",
      "BEGIN; DELETE FROM t; SELECT * FROM t; ROLLBACK; SELECT id FROM t;",
      "BEGIN; UPDATE t SET v = 'w'; ROLLBACK; SELECT v FROM t ORDER BY id;",
      "BEGIN; BEGIN; COMMIT; COMMIT; ROLLBACK;",
      "INSERT INTO t VALUES (1, 'dup', 0); INSERT INTO t VALUES (30, 'ok', 0); INSERT INTO t VALUES ('x', 'bad', 0);",
      "BEGIN; INSERT INTO t VALUES (40, 'a', 0); INSERT INTO t VALUES (41, 'b', 0), (1, 'dup', 0); COMMIT; SELECT id FROM t WHERE id >= 40;",
      "CREATE TABLE u(a INTEGER PRIMARY KEY, b); INSERT INTO u VALUES (1, 2); SELECT * FROM u; DROP TABLE u; SELECT * FROM u;",
      "BEGIN; CREATE TABLE w(a); INSERT INTO w VALUES (5); SELECT * FROM w; ROLLBACK; SELECT * FROM w;",
      "CREATE TABLE t(x); DROP TABLE nosuch; DROP TABLE IF EXISTS nosuch; CREATE TABLE IF NOT EXISTS t(x);",
      "SELECT nosuch FROM t; SELECT * FROM nosuch; SELECT 1;  ; ; SELECT 2; -- the end",
      "INSERT INTO t(v) VALUES ('new'); SELECT v FROM t WHERE v = 'new';",
      // sqlite_sequence comes with the first AUTOINCREMENT table, in its
      // transaction, and stays when that table goes (found by M4-11a's
      // generator).
      "BEGIN; CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT); SELECT name FROM sqlite_schema ORDER BY name;"
      " COMMIT; SELECT name, sql FROM sqlite_schema ORDER BY name;",
      "BEGIN; CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT); DROP TABLE a; SELECT name FROM sqlite_schema ORDER BY name;"
      " COMMIT; SELECT name FROM sqlite_schema ORDER BY name; CREATE TABLE b(id INTEGER PRIMARY KEY AUTOINCREMENT);"
      " SELECT name FROM sqlite_schema ORDER BY name;",
      "BEGIN; CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT); ROLLBACK; SELECT name FROM sqlite_schema;",
      "CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT); BEGIN; CREATE TABLE b(id INTEGER PRIMARY KEY AUTOINCREMENT);"
      " SELECT name FROM sqlite_schema ORDER BY name; COMMIT; SELECT name FROM sqlite_schema ORDER BY name;",
  };
  for (const std::string& script : scripts) {
    SCOPED_TRACE(script);
    Pair p(kSetup);
    Session session(p.db());
    // One statement at a time on both (SQLite's tail after a failed
    // prepare is where it stopped, not the statement's end).
    std::vector<Outcome> theirs;
    std::vector<Outcome> ours;
    std::string_view rest = script;
    while (!rest.empty()) {
      const sql::ParseResult piece = sql::parse_statement(rest);
      ASSERT_TRUE(piece.status.ok());
      if (!piece.has_statement) break;
      const std::string one(rest.substr(0, piece.tail));
      for (Outcome& o : run_theirs(p.theirs(), one)) theirs.push_back(std::move(o));
      for (Outcome& o : run_ours(session, one)) ours.push_back(std::move(o));
      rest = rest.substr(piece.tail);
    }
    ASSERT_EQ(ours.size(), theirs.size());
    for (std::size_t i = 0; i < ours.size(); ++i) {
      SCOPED_TRACE("statement " + std::to_string(i + 1));
      const bool unsupported = ours[i].code == StatusCode::kUnsupported && theirs[i].code == StatusCode::kError;
      if (!unsupported) {
        EXPECT_EQ(status_code_name(ours[i].code), status_code_name(theirs[i].code));
      }
      EXPECT_EQ(ours[i].rows, theirs[i].rows);
      EXPECT_EQ(ours[i].changes, theirs[i].changes);
      EXPECT_EQ(ours[i].total_changes, theirs[i].total_changes);
      EXPECT_EQ(ours[i].autocommit, theirs[i].autocommit);
      if (script.find("VALUES ('new')") == std::string::npos) {  // new rowids may differ (spec §9)
        EXPECT_EQ(ours[i].last_rowid, theirs[i].last_rowid);
      }
    }
  }
}

TEST(SessionTest, PrepareGivesTheTailNamesAndErrors) {
  Pair p(kSetup);
  Session session(p.db());
  std::size_t tail = 0;
  const std::string text = "SELECT id AS k, v FROM t WHERE id > ?;  SELECT 2";
  Result<std::unique_ptr<Statement>> st = session.prepare(text, &tail);
  ASSERT_TRUE(st.ok());
  EXPECT_EQ(text.substr(tail), "  SELECT 2");
  ASSERT_EQ(st.value()->column_count(), 2);
  EXPECT_EQ(st.value()->column_name(0), "k");
  EXPECT_EQ(st.value()->column_name(1), "v");
  EXPECT_EQ(st.value()->parameter_count(), 1);
  EXPECT_EQ(st.value()->bind(2, Value::of_integer(1)).code(), StatusCode::kLimitExceeded) << "SQLITE_RANGE";
  ASSERT_TRUE(st.value()->bind(1, Value::of_integer(1)).ok());
  int rows = 0;
  while (st.value()->step().value()) ++rows;
  EXPECT_EQ(rows, 2);
  EXPECT_EQ(session.prepare("SELECT * FROM nosuch").status().code(), StatusCode::kError) << "at prepare";
  EXPECT_EQ(session.prepare("SELEC 1").status().code(), StatusCode::kError);
  Result<std::unique_ptr<Statement>> empty = session.prepare("  -- nothing\n ; ", &tail);
  ASSERT_TRUE(empty.ok());
  EXPECT_EQ(empty.value(), nullptr);
}

TEST(SessionTest, ReadonlyAndTransactionState) {
  Pair p(kSetup);
  Session session(p.db());
  const auto prepared = [&](const char* sql) { return std::move(session.prepare(sql)).value(); };
  EXPECT_TRUE(prepared("SELECT 1")->readonly());
  EXPECT_TRUE(prepared("BEGIN")->readonly());
  EXPECT_TRUE(prepared("COMMIT")->readonly());
  EXPECT_FALSE(prepared("INSERT INTO t VALUES (9, 'x', 0)")->readonly());
  EXPECT_FALSE(prepared("CREATE TABLE z(a)")->readonly());
  EXPECT_EQ(session.txn_state(), TxnState::kNone);
  ASSERT_TRUE(prepared("BEGIN")->step().ok());
  EXPECT_FALSE(session.autocommit());
  EXPECT_EQ(session.txn_state(), TxnState::kRead) << "the snapshot is taken at BEGIN";
  ASSERT_TRUE(prepared("UPDATE t SET v = 'x' WHERE id = 1")->step().ok());
  EXPECT_EQ(session.txn_state(), TxnState::kWrite);
  ASSERT_TRUE(prepared("COMMIT")->step().ok());
  EXPECT_EQ(session.txn_state(), TxnState::kNone);
  ASSERT_TRUE(prepared("BEGIN IMMEDIATE")->step().ok());
  EXPECT_EQ(session.txn_state(), TxnState::kWrite) << "a write transaction from the start";
  EXPECT_EQ(prepared("BEGIN EXCLUSIVE")->step().status().code(), StatusCode::kError) << "nested";
  ASSERT_TRUE(prepared("ROLLBACK")->step().ok());
}

// M4.5-6b, FR-TX-04. After the final LIMIT row a COMMIT has no unread
// cursor range to validate, even before the client steps to DONE.
TEST(SessionTest, ReverseLimitClosesTheCursorAtTheLastResult) {
  for (const bool change_top : {false, true}) {
    SCOPED_TRACE(change_top);
    Pair p(kSetup);
    Session a(p.db());
    Session b(p.db());
    ASSERT_TRUE(std::move(a.prepare("BEGIN")).value()->step().ok());
    auto select = std::move(a.prepare("SELECT id FROM t ORDER BY id DESC LIMIT 1")).value();
    ASSERT_TRUE(select->step().value());
    EXPECT_EQ(select->column(0).integer, 3);
    ASSERT_TRUE(std::move(a.prepare("INSERT INTO t VALUES (0, 'own', 0)")).value()->step().ok());
    const char* update = change_top ? "UPDATE t SET v='x' WHERE id=3" : "UPDATE t SET v='x' WHERE id=1";
    ASSERT_TRUE(std::move(b.prepare(update)).value()->step().ok());
    const auto commit = std::move(a.prepare("COMMIT")).value()->step();
    EXPECT_EQ(commit.status().code(), change_top ? StatusCode::kConflict : StatusCode::kOk);
    if (!change_top && commit.ok()) {
      EXPECT_FALSE(select->step().value());
    }
  }
}

// A row inserted by another session above the first row a DESC LIMIT read
// lies in the range it covered: COMMIT conflicts (a phantom, ADR-0001).
TEST(SessionTest, AnInsertAboveADescendingReadConflicts) {
  Pair p(kSetup);
  Session a(p.db());
  Session b(p.db());
  ASSERT_TRUE(std::move(a.prepare("BEGIN")).value()->step().ok());
  auto select = std::move(a.prepare("SELECT id FROM t ORDER BY id DESC LIMIT 1")).value();
  ASSERT_TRUE(select->step().value());
  ASSERT_TRUE(std::move(a.prepare("INSERT INTO t VALUES (0, 'own', 0)")).value()->step().ok());
  ASSERT_TRUE(std::move(b.prepare("INSERT INTO t VALUES (100, 'above', 0)")).value()->step().ok());
  EXPECT_EQ(std::move(a.prepare("COMMIT")).value()->step().status().code(), StatusCode::kConflict);
}

// A descending read over a table on disk in batches (its base merged with
// version chains): a concurrent change conflicts exactly when it is in the
// rows the read examined. LIMIT 100 reads batches of 64 (a batch is the
// LIMIT only below 64): 300 to 237, then 236 to 173, and the cursor closes
// at the last LIMIT row (201) without reading on; rows 200 to 173 were
// examined though not returned, so a change there conflicts too.
TEST(SessionTest, ADescendingReadInBatchesConflictsOnWhatItRead) {
  for (const int changed : {300, 237, 236, 201, 200, 173, 172, 150}) {
    SCOPED_TRACE(changed);
    Pair p("CREATE TABLE t(id INTEGER PRIMARY KEY, v);"
           "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300) INSERT INTO t SELECT x, x FROM c;"
           "CREATE TABLE u(x);");
    Session a(p.db());
    Session b(p.db());
    ASSERT_TRUE(std::move(a.prepare("BEGIN")).value()->step().ok());
    auto select = std::move(a.prepare("SELECT id FROM t ORDER BY id DESC LIMIT 100")).value();
    std::int64_t last = 0;
    int rows = 0;
    while (select->step().value()) {
      last = select->column(0).integer;
      ++rows;
    }
    ASSERT_EQ(rows, 100);
    ASSERT_EQ(last, 201);
    ASSERT_TRUE(std::move(a.prepare("INSERT INTO u VALUES (1)")).value()->step().ok());  // a write elsewhere
    const std::string update = "UPDATE t SET v = 'x' WHERE id = " + std::to_string(changed);
    ASSERT_TRUE(std::move(b.prepare(update)).value()->step().ok());
    EXPECT_EQ(std::move(a.prepare("COMMIT")).value()->step().status().code(),
              changed >= 173 ? StatusCode::kConflict : StatusCode::kOk);
  }
}

TEST(SessionTest, ASelectReadsOnAfterCommitAndAbortsAfterRollback) {
  Pair p("CREATE TABLE t(id INTEGER PRIMARY KEY, v);"
         "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300) INSERT INTO t SELECT x, x FROM c;");
  Session session(p.db());
  ASSERT_TRUE(std::move(session.prepare("BEGIN")).value()->step().ok());
  auto select = std::move(session.prepare("SELECT id FROM t")).value();
  ASSERT_TRUE(select->step().value());
  ASSERT_TRUE(std::move(session.prepare("INSERT INTO t VALUES (1000, 'mine')")).value()->step().ok());
  ASSERT_TRUE(std::move(session.prepare("COMMIT")).value()->step().ok());
  int rows = 1;
  std::int64_t last = 0;
  for (;;) {
    Result<bool> row = select->step();
    ASSERT_TRUE(row.ok()) << row.status().to_string();
    if (!row.value()) break;
    last = select->column(0).integer;
    ++rows;
  }
  EXPECT_EQ(rows, 301) << "every row, its own insert included";
  EXPECT_EQ(last, 1000);

  // A ROLLBACK that changed no schema: the SELECT reads on from its snapshot,
  // without the transaction's writes (SQLite 3.7.11+, sqlite3RollbackAll; M5-6).
  ASSERT_TRUE(std::move(session.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(select->step().value());
  ASSERT_TRUE(std::move(session.prepare("UPDATE t SET v = 'gone' WHERE id = 300")).value()->step().ok());
  ASSERT_TRUE(std::move(session.prepare("ROLLBACK")).value()->step().ok());
  EXPECT_EQ(select->column(0).integer, 1) << "the row stays until the next step";
  rows = 1;
  for (;;) {
    Result<bool> row = select->step();
    ASSERT_TRUE(row.ok()) << row.status().to_string();
    if (!row.value()) break;
    ++rows;
  }
  EXPECT_EQ(rows, 301) << "read on to the end";

  // One that changed the schema: the SELECT fails, as SQLite trips every cursor.
  ASSERT_TRUE(std::move(session.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(select->step().value());
  ASSERT_TRUE(std::move(session.prepare("CREATE TABLE z(a)")).value()->step().ok());
  ASSERT_TRUE(std::move(session.prepare("ROLLBACK")).value()->step().ok());
  EXPECT_EQ(select->column(0).integer, 1) << "the row stays until the next step";
  EXPECT_EQ(select->step().status().code(), StatusCode::kAbort) << "SQLITE_ABORT_ROLLBACK";
  EXPECT_EQ(select->column(0).type, Value::Type::kNull) << "no row after the failed step";
  EXPECT_TRUE(select->step().value()) << "then it runs again";

  // DDL in autocommit before the transaction does not count.
  select->reset();
  ASSERT_TRUE(std::move(session.prepare("CREATE TABLE y(a)")).value()->step().ok());
  ASSERT_TRUE(std::move(session.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(select->step().value());
  ASSERT_TRUE(std::move(session.prepare("ROLLBACK")).value()->step().ok());
  EXPECT_TRUE(select->step().value()) << "reads on";
}

// A SELECT reading in a transaction whose COMMIT fails fails with ABORT:
// the failed commit rolled the transaction back.
TEST(SessionTest, ASelectAbortsWhenItsCommitFails) {
  Pair p("CREATE TABLE t(id INTEGER PRIMARY KEY, v);"
         "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300) INSERT INTO t SELECT x, x FROM c;");
  Session a(p.db());
  Session b(p.db());
  ASSERT_TRUE(std::move(a.prepare("BEGIN")).value()->step().ok());
  auto select = std::move(a.prepare("SELECT id FROM t")).value();
  ASSERT_TRUE(select->step().value());
  ASSERT_TRUE(std::move(a.prepare("UPDATE t SET v = 'a' WHERE id = 1")).value()->step().ok());
  ASSERT_TRUE(std::move(b.prepare("UPDATE t SET v = 'b' WHERE id = 1")).value()->step().ok());
  EXPECT_EQ(std::move(a.prepare("COMMIT")).value()->step().status().code(), StatusCode::kConflict);
  EXPECT_EQ(select->step().status().code(), StatusCode::kAbort);
}

TEST(SessionTest, ACommitThatConflictsRollsTheTransactionBack) {
  Pair p(kSetup);
  Session a(p.db());
  Session b(p.db());
  ASSERT_TRUE(std::move(a.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(std::move(a.prepare("UPDATE t SET v = 'a' WHERE id = 1")).value()->step().ok());
  ASSERT_TRUE(std::move(b.prepare("UPDATE t SET v = 'b' WHERE id = 1")).value()->step().ok());
  EXPECT_EQ(std::move(a.prepare("COMMIT")).value()->step().status().code(), StatusCode::kConflict)
      << "SQLITE_BUSY_SNAPSHOT";
  EXPECT_TRUE(a.autocommit()) << "rolled back";
  auto read = std::move(a.prepare("SELECT v FROM t WHERE id = 1")).value();
  ASSERT_TRUE(read->step().value());
  EXPECT_EQ(read->column(0).bytes, "b");
}

// An autocommit write that conflicts runs again, and the counters are the
// attempt's that committed (ADR-0008).
TEST(SessionTest, AnAutocommitWriteRunsAgainAndCountsTheCommittedAttempt) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  Pair p(kSetup);
  Session a(p.db());
  Session b(p.db());
  auto update = std::move(a.prepare("UPDATE t SET v = 'a' WHERE n <= 2")).value();
  auto meanwhile = std::move(b.prepare("UPDATE t SET n = 0 WHERE id = 3")).value();
  bool done = false;
  {
    test_points::ScopedHandler during("transaction.transaction.put.staged", [&] {
      if (done) return;
      done = true;  // once, in a's first attempt
      ASSERT_TRUE(meanwhile->step().ok());
    });
    ASSERT_TRUE(update->step().ok());
  }
  ASSERT_TRUE(done);
  EXPECT_EQ(a.changes(), 3) << "the second attempt matched row 3 too";
  EXPECT_EQ(a.total_changes(), 3);
}

// An interrupted write in an explicit transaction rolls it back (spec §2.6).
TEST(SessionTest, AnInterruptedWriteRollsTheTransactionBack) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  Pair p("CREATE TABLE t(id INTEGER PRIMARY KEY, v);"
         "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300) INSERT INTO t SELECT x, x FROM c;");
  Session session(p.db());
  ASSERT_TRUE(std::move(session.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(std::move(session.prepare("INSERT INTO t VALUES (1000, 'kept?')")).value()->step().ok());
  auto update = std::move(session.prepare("UPDATE t SET v = 'x'")).value();
  {
    test_points::ScopedHandler stop("transaction.transaction.put.staged", [&] { session.interrupt(); });
    EXPECT_EQ(update->step().status().code(), StatusCode::kInterrupted);
  }
  EXPECT_TRUE(session.autocommit()) << "the transaction is rolled back";
  auto read = std::move(session.prepare("SELECT v FROM t WHERE id = 1000")).value();
  EXPECT_FALSE(read->step().value()) << "the earlier insert went with it";
}

// Threads, a session each, increment one counter in autocommit: every
// conflict is run again, so no increment is lost (ADR-0001, ADR-0008).
TEST(SessionTest, ConcurrentAutocommitIncrementsAreNotLost) {
  Pair p("CREATE TABLE c(id INTEGER PRIMARY KEY, v INTEGER); INSERT INTO c VALUES (1, 0);");
  constexpr int kThreads = 4;
  constexpr int kIncrements = 50;
  SessionOptions options;
  options.timeout = std::chrono::seconds(60);
  options.max_autocommit_retries = 1000;
  std::vector<std::thread> threads;
  std::vector<int> failures(kThreads, 0);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      Session session(p.db(), options);
      auto increment = std::move(session.prepare("UPDATE c SET v = v + 1 WHERE id = 1")).value();
      for (int i = 0; i < kIncrements; ++i) {
        const Result<bool> done = increment->step();
        if (!done.ok() || session.changes() != 1) ++failures[static_cast<std::size_t>(t)];
      }
    });
  }
  for (std::thread& t : threads) t.join();
  for (const int f : failures) EXPECT_EQ(f, 0);
  Session session(p.db());
  auto read = std::move(session.prepare("SELECT v FROM c")).value();
  ASSERT_TRUE(read->step().value());
  EXPECT_EQ(read->column(0).integer, kThreads * kIncrements);
}

TEST(SessionTest, StepsBindingsAndResets) {
  Pair p(kSetup);
  Session session(p.db());
  auto select = std::move(session.prepare("SELECT v FROM t WHERE id = ?1")).value();
  ASSERT_TRUE(select->bind(1, Value::of_integer(2)).ok());
  ASSERT_TRUE(select->step().value());
  EXPECT_EQ(select->column(0).bytes, "b");
  EXPECT_EQ(select->bind(1, Value::of_integer(3)).code(), StatusCode::kMisuse) << "while it runs";
  EXPECT_FALSE(select->step().value());
  EXPECT_TRUE(select->step().value()) << "a step after the end runs it again";
  select->reset();
  ASSERT_TRUE(select->bind(1, Value::of_integer(3)).ok());
  ASSERT_TRUE(select->step().value());
  EXPECT_EQ(select->column(0).bytes, "c");
  select->reset();
  select->clear_bindings();
  EXPECT_FALSE(select->step().value()) << "id = NULL";
  auto insert = std::move(session.prepare("INSERT INTO t VALUES (?, ?, ?)")).value();
  ASSERT_TRUE(insert->bind(1, Value::of_integer(50)).ok());
  ASSERT_TRUE(insert->bind(2, Value::of_text("p")).ok());
  ASSERT_TRUE(insert->step().ok());
  EXPECT_EQ(session.last_insert_rowid(), 50);
  EXPECT_EQ(session.changes(), 1);
  EXPECT_EQ(insert->step().status().code(), StatusCode::kConstraint) << "run again: the same rowid";
  EXPECT_EQ(session.changes(), 0) << "a failed statement changed nothing";
  EXPECT_EQ(session.last_insert_rowid(), 50);
}

TEST(SessionTest, HaltedStatementsRefuseBindingsUntilReset) {
  Pair p(kSetup);
  Session session(p.db());
  auto select = std::move(session.prepare("SELECT v FROM t WHERE id = ?")).value();
  ASSERT_TRUE(select->bind(1, Value::of_integer(1)).ok());
  ASSERT_TRUE(select->step().value());
  EXPECT_FALSE(select->step().value());
  EXPECT_EQ(select->bind(1, Value::of_integer(2)).code(), StatusCode::kMisuse) << "done: until reset";
  select->reset();
  EXPECT_TRUE(select->bind(1, Value::of_integer(2)).ok());
  auto insert = std::move(session.prepare("INSERT INTO t VALUES (1, ?, 0)")).value();
  EXPECT_EQ(insert->step().status().code(), StatusCode::kConstraint);
  EXPECT_EQ(insert->bind(1, Value::of_text("x")).code(), StatusCode::kMisuse) << "failed: until reset";
  EXPECT_EQ(select->column(5).type, Value::Type::kNull) << "outside the row";
  EXPECT_EQ(select->column_name(7), "");
}

TEST(SessionTest, DdlFailsAtPrepareAsInSqlite) {
  Pair p(kSetup);
  Session session(p.db());
  EXPECT_EQ(session.prepare("DROP TABLE nosuch").status().code(), StatusCode::kError);
  EXPECT_EQ(session.prepare("CREATE TABLE t(x)").status().code(), StatusCode::kError);
  EXPECT_TRUE(session.prepare("DROP TABLE IF EXISTS nosuch").ok());
  EXPECT_TRUE(session.prepare("CREATE TABLE IF NOT EXISTS t(x)").ok());
  EXPECT_EQ(session.prepare("DROP TABLE temp.t").status().code(), StatusCode::kUnsupported);
  EXPECT_FALSE(std::move(session.prepare("BEGIN IMMEDIATE")).value()->readonly()) << "takes the write lock";
}

// A failed autocommit write changes nothing, also when its last commit
// fails, and a retry that runs out of time ends with BUSY_TIMEOUT.
TEST(SessionTest, FailedAutocommitCommitsCountNoChanges) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  for (const bool timeout : {false, true}) {
    SCOPED_TRACE(timeout ? "timeout" : "no retries left");
    Pair p(kSetup);
    SessionOptions options;
    if (timeout) {
      options.timeout = std::chrono::milliseconds(0);
    } else {
      options.max_autocommit_retries = 0;
    }
    Session a(p.db(), options);
    Session b(p.db());
    ASSERT_TRUE(std::move(a.prepare("INSERT INTO t VALUES (9, 'z', 9)")).value()->step().ok());
    ASSERT_EQ(a.changes(), 1);
    auto update = std::move(a.prepare("UPDATE t SET v = 'a' WHERE n <= 2")).value();
    auto meanwhile = std::move(b.prepare("UPDATE t SET n = 0 WHERE id = 3")).value();
    bool done = false;
    test_points::ScopedHandler during("transaction.transaction.put.staged", [&] {
      if (done) return;
      done = true;
      ASSERT_TRUE(meanwhile->step().ok());
    });
    const Status status = update->step().status();
    EXPECT_EQ(status.code(), timeout ? StatusCode::kBusyTimeout : StatusCode::kConflict) << status.to_string();
    EXPECT_EQ(a.changes(), 0);
    EXPECT_EQ(a.total_changes(), 1);
    EXPECT_EQ(a.last_insert_rowid(), 9);
  }
}

// An autocommit SELECT's read transaction is its own: BEGIN and ROLLBACK
// do not touch it, and reset ends it (its snapshot no longer held).
TEST(SessionTest, AnAutocommitSelectOwnsItsReadTransaction) {
  Pair p("CREATE TABLE t(id INTEGER PRIMARY KEY, v);"
         "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300) INSERT INTO t SELECT x, x FROM c;");
  Session session(p.db());
  Session other(p.db());
  auto select = std::move(session.prepare("SELECT id FROM t")).value();
  ASSERT_TRUE(select->step().value());
  ASSERT_TRUE(std::move(session.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(std::move(session.prepare("ROLLBACK")).value()->step().ok());
  ASSERT_TRUE(select->step().value()) << "not the rolled-back transaction's";
  ASSERT_TRUE(std::move(other.prepare("UPDATE t SET v = 0 WHERE id = 1")).value()->step().ok());
  EXPECT_GT(p.db().manager().oldest_snapshot_lag(), 0u) << "its snapshot is held";
  const std::uint64_t rollbacks = p.db().manager().metrics().get(Counter::kRollbacks);
  select->reset();
  EXPECT_EQ(p.db().manager().oldest_snapshot_lag(), 0u) << "reset ended it";
  EXPECT_EQ(p.db().manager().metrics().get(Counter::kRollbacks), rollbacks) << "ended as the read it was, not rolled back";
  ASSERT_TRUE(session.prepare("SELECT v FROM t").ok());
  EXPECT_EQ(p.db().manager().metrics().get(Counter::kRollbacks), rollbacks) << "nor does prepare roll back";
}

// An interrupt is not cleared by a statement that starts while another
// runs (sqlite3_step clears it only when none is active).
TEST(SessionTest, AnInterruptOutlivesAnotherStatementsStart) {
  Pair p("CREATE TABLE t(id INTEGER PRIMARY KEY, v);"
         "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300) INSERT INTO t SELECT x, x FROM c;");
  Session session(p.db());
  auto select = std::move(session.prepare("SELECT id FROM t")).value();
  ASSERT_TRUE(select->step().value());
  session.interrupt();
  EXPECT_EQ(std::move(session.prepare("SELECT 1")).value()->step().status().code(), StatusCode::kInterrupted)
      << "pending, it stops the new one too";
  EXPECT_EQ(select->step().status().code(), StatusCode::kInterrupted) << "and still the running one";
}

// A point read and a sqlite_schema read go on after COMMIT too.
TEST(SessionTest, PointAndSchemaReadsGoOnAfterCommit) {
  Pair p(kSetup);
  Session session(p.db());
  ASSERT_TRUE(std::move(session.prepare("BEGIN")).value()->step().ok());
  auto point = std::move(session.prepare("SELECT v FROM t WHERE id = 2")).value();
  auto schema = std::move(session.prepare("SELECT name FROM sqlite_master")).value();
  ASSERT_TRUE(point->step().value());
  ASSERT_TRUE(schema->step().value());
  ASSERT_TRUE(std::move(session.prepare("COMMIT")).value()->step().ok());
  const Result<bool> after = point->step();
  ASSERT_TRUE(after.ok()) << after.status().to_string();
  EXPECT_FALSE(after.value());
  for (;;) {
    const Result<bool> row = schema->step();
    ASSERT_TRUE(row.ok()) << row.status().to_string();
    if (!row.value()) break;
  }
}

// busy_timeout bounds the waits of a statement in an explicit transaction:
// an INSERT meeting a key whose commit is accepted but not yet durable
// waits for it (nothing a crash could take back is reported) only that
// long, then fails with BUSY_TIMEOUT and the transaction stays.
TEST(SessionTest, BusyTimeoutBoundsWaitsInAnExplicitTransaction) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  Pair p(kSetup);
  SessionOptions options;
  options.timeout = std::chrono::milliseconds(200);
  Session a(p.db(), options);
  ASSERT_TRUE(std::move(a.prepare("BEGIN")).value()->step().ok());
  auto insert = std::move(a.prepare("INSERT INTO t VALUES (50, 'a', 0)")).value();

  std::mutex mutex;
  std::condition_variable changed;
  bool held = false;
  bool release = false;
  std::thread::id writer_thread;
  test_points::ScopedHandler hold("transaction.transaction_manager.make_durable.before_sync", [&] {
    if (std::this_thread::get_id() != writer_thread) return;
    std::unique_lock<std::mutex> guard(mutex);
    held = true;
    changed.notify_all();
    changed.wait_for(guard, std::chrono::seconds(5), [&] { return release; });  // a bound, should the test fail
  });
  std::thread writer([&] {
    {
      std::lock_guard<std::mutex> guard(mutex);
      writer_thread = std::this_thread::get_id();
    }
    Session b(p.db());
    EXPECT_TRUE(std::move(b.prepare("INSERT INTO t VALUES (50, 'b', 0)")).value()->step().ok());
  });
  {
    std::unique_lock<std::mutex> guard(mutex);
    ASSERT_TRUE(changed.wait_for(guard, std::chrono::seconds(10), [&] { return held; }));
  }
  const auto started = std::chrono::steady_clock::now();
  EXPECT_EQ(insert->step().status().code(), StatusCode::kBusyTimeout);
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(4)) << "the session's timeout, not the writer's";
  EXPECT_FALSE(a.autocommit()) << "the transaction stays";
  {
    std::lock_guard<std::mutex> guard(mutex);
    release = true;
  }
  changed.notify_all();
  writer.join();
  insert->reset();
  EXPECT_EQ(insert->step().status().code(), StatusCode::kConstraint) << "durable now: the key is taken";
  ASSERT_TRUE(std::move(a.prepare("ROLLBACK")).value()->step().ok());
}

// BEGIN IMMEDIATE (ADR-0008): concurrent autocommit writers wait for it
// (or time out), and its own COMMIT never conflicts; a plain COMMIT that
// timed out waiting stays and commits later.
TEST(SessionTest, BeginImmediateMakesOthersWaitAndNeverConflicts) {
  Pair p(kSetup);
  SessionOptions quick;
  quick.timeout = std::chrono::milliseconds(100);
  Session exclusive(p.db());
  Session writer(p.db(), quick);
  Session plain(p.db(), quick);
  ASSERT_TRUE(std::move(plain.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(std::move(plain.prepare("UPDATE t SET v = 'plain' WHERE id = 3")).value()->step().ok());
  ASSERT_TRUE(std::move(exclusive.prepare("BEGIN IMMEDIATE")).value()->step().ok());
  ASSERT_TRUE(std::move(exclusive.prepare("UPDATE t SET v = 'x' WHERE id = 1")).value()->step().ok());
  EXPECT_EQ(std::move(writer.prepare("UPDATE t SET v = 'w' WHERE id = 1")).value()->step().status().code(),
            StatusCode::kBusyTimeout)
      << "an autocommit write waits for the exclusive transaction";
  auto commit_plain = std::move(plain.prepare("COMMIT")).value();
  EXPECT_EQ(commit_plain->step().status().code(), StatusCode::kBusyTimeout);
  EXPECT_FALSE(plain.autocommit()) << "SQLITE_BUSY: the transaction stays";
  auto read = std::move(writer.prepare("SELECT v FROM t WHERE id = 1")).value();
  ASSERT_TRUE(read->step().value()) << "readers are not blocked";
  EXPECT_EQ(read->column(0).bytes, "a");
  read->reset();
  ASSERT_TRUE(std::move(exclusive.prepare("COMMIT")).value()->step().ok());
  EXPECT_TRUE(commit_plain->step().ok()) << "COMMIT again, once the token is free";
  ASSERT_TRUE(std::move(writer.prepare("UPDATE t SET v = 'w' WHERE id = 1")).value()->step().ok());
}

// A BEGIN IMMEDIATE that cannot get the token in time is SQLITE_BUSY and
// leaves no transaction.
TEST(SessionTest, BeginImmediateTimesOutWhileAnotherHoldsTheToken) {
  Pair p(kSetup);
  SessionOptions quick;
  quick.timeout = std::chrono::milliseconds(50);
  Session holder(p.db());
  Session waiter(p.db(), quick);
  ASSERT_TRUE(std::move(holder.prepare("BEGIN EXCLUSIVE")).value()->step().ok());
  const std::uint64_t timeouts = p.db().manager().metrics().get(Counter::kBusyTimeouts);
  EXPECT_EQ(std::move(waiter.prepare("BEGIN IMMEDIATE")).value()->step().status().code(), StatusCode::kBusyTimeout);
  EXPECT_EQ(waiter.txn_state(), TxnState::kNone);
  EXPECT_TRUE(waiter.autocommit());
  EXPECT_EQ(p.db().manager().metrics().get(Counter::kBusyTimeouts), timeouts + 1);
  ASSERT_TRUE(std::move(holder.prepare("COMMIT")).value()->step().ok());
  EXPECT_TRUE(std::move(waiter.prepare("BEGIN IMMEDIATE")).value()->step().ok());
}

// Autocommit DDL that keeps conflicting runs once more as an exclusive
// transaction (ADR-0008 "DDL starvation").
TEST(SessionTest, StarvedDdlCompletesAsAnExclusiveTransaction) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  Pair p(kSetup);
  SessionOptions no_retries;
  no_retries.max_autocommit_retries = 0;
  Session a(p.db(), no_retries);
  Session b(p.db());
  auto create = std::move(a.prepare("CREATE TABLE x(a)")).value();
  int injected = 0;
  test_points::ScopedHandler during("transaction.transaction.put.staged", [&] {
    if (injected++ > 0) return;  // in a's first attempt: x created and dropped meanwhile
    ASSERT_TRUE(std::move(b.prepare("CREATE TABLE x(b)")).value()->step().ok());
    ASSERT_TRUE(std::move(b.prepare("DROP TABLE x")).value()->step().ok());
  });
  const Result<bool> done = create->step();
  ASSERT_TRUE(done.ok()) << done.status().to_string();
  auto read = std::move(a.prepare("SELECT sql FROM sqlite_master WHERE name = 'x'")).value();
  ASSERT_TRUE(read->step().value());
  EXPECT_EQ(read->column(0).bytes, "CREATE TABLE x(a)");
}

// SQLITE_OPEN_READONLY (M4-10): reads and plain BEGIN go on; every write,
// DDL and BEGIN IMMEDIATE fails with SQLITE_READONLY when it runs, and a
// failed write counts no changes.
TEST(SessionTest, AReadOnlySessionRefusesWritesWhenTheyRun) {
  Pair p(kSetup);
  SessionOptions read_only;
  read_only.read_only = true;
  Session session(p.db(), read_only);
  const auto run = [&](const char* sql) {
    Result<std::unique_ptr<Statement>> prepared = session.prepare(sql);
    EXPECT_TRUE(prepared.ok()) << sql << ": " << prepared.status().to_string();
    if (!prepared.ok()) return prepared.status();
    const Result<bool> stepped = prepared.value()->step();
    return stepped.ok() ? Status::Ok() : stepped.status();
  };
  const auto refused = [](const Status& s) {
    return s.code() == StatusCode::kUnsupported && s.detail() == StatusDetail::kReadOnly;
  };
  EXPECT_TRUE(run("SELECT v FROM t").ok());
  EXPECT_TRUE(refused(run("UPDATE t SET v = 'z' WHERE id = 9"))) << "even when it would change nothing";
  EXPECT_TRUE(refused(run("INSERT INTO t VALUES (9, 'x', 0)")));
  EXPECT_EQ(session.changes(), 0);
  EXPECT_TRUE(refused(run("CREATE TABLE z(a)")));
  EXPECT_TRUE(refused(run("DROP TABLE t")));
  EXPECT_TRUE(refused(run("BEGIN IMMEDIATE")));
  EXPECT_TRUE(session.autocommit());
  EXPECT_TRUE(run("BEGIN").ok());
  EXPECT_TRUE(refused(run("DELETE FROM t")));
  EXPECT_FALSE(session.autocommit()) << "the transaction stays";
  EXPECT_TRUE(run("COMMIT").ok());
  Session writer(p.db());
  auto all = std::move(writer.prepare("SELECT id FROM t ORDER BY id DESC LIMIT 1")).value();
  ASSERT_TRUE(all->step().value());
  EXPECT_EQ(all->column(0).integer, 3) << "nothing was written";
}

// A database opened read-only: its sessions' writes and BEGIN IMMEDIATE
// fail with SQLITE_READONLY too, without the session being read-only.
TEST(SessionTest, AReadOnlyDatabaseRefusesWritesAsReadOnly) {
  TempDir dir;
  const std::string path = dir.file("ro.db");
  {
    test_support::OracleDb oracle(path);
    oracle.exec("CREATE TABLE t(a)");
  }
  OsVfs vfs;
  StorageOptions read_only;
  read_only.read_only = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, path, read_only)).value();
  Session session(*db);
  const auto refused = [&](const char* sql) {
    auto st = std::move(session.prepare(sql)).value();
    const Result<bool> stepped = st->step();
    return !stepped.ok() && stepped.status().code() == StatusCode::kUnsupported &&
           stepped.status().detail() == StatusDetail::kReadOnly;
  };
  EXPECT_TRUE(refused("INSERT INTO t VALUES (1)"));
  EXPECT_TRUE(refused("BEGIN IMMEDIATE"));
  EXPECT_TRUE(session.autocommit());
}

// Rows stored before SQLite's ALTER TABLE ... ADD COLUMN have shorter
// records: the added columns read as NULL, whichever columns a statement
// reads (M4.5-6 decodes only those, into a reused row).
TEST(SessionTest, ShortRecordsReadTheAddedColumnsAsNull) {
  TempDir dir;
  const std::string path = dir.file("short.db");
  {
    test_support::OracleDb oracle(path);
    oracle.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT); INSERT INTO t VALUES (1, 'one'), (2, 'two');"
                "ALTER TABLE t ADD COLUMN b; ALTER TABLE t ADD COLUMN c; INSERT INTO t VALUES (3, 'three', 'B', 'C');");
  }
  OsVfs vfs;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, path, StorageOptions())).value();
  Session session(*db);
  const auto rows = [&](const char* sql) {
    std::vector<std::string> out;
    auto st = std::move(session.prepare(sql)).value();
    for (;;) {
      const Result<bool> stepped = st->step();
      EXPECT_TRUE(stepped.ok()) << sql;
      if (!stepped.ok() || !stepped.value()) return out;
      std::string row;
      for (int i = 0; i < st->column_count(); ++i) {
        const Value v = st->column(i);
        row += (i > 0 ? "|" : "") + (v.type == Value::Type::kNull ? std::string("NULL")
                                     : v.type == Value::Type::kInteger ? std::to_string(v.integer)
                                                                        : v.bytes);
      }
      out.push_back(row);
    }
  };
  using Rows = std::vector<std::string>;
  EXPECT_EQ(rows("SELECT * FROM t"), (Rows{"1|one|NULL|NULL", "2|two|NULL|NULL", "3|three|B|C"}));
  EXPECT_EQ(rows("SELECT c FROM t"), (Rows{"NULL", "NULL", "C"}));
  EXPECT_EQ(rows("SELECT id FROM t WHERE b IS NULL"), (Rows{"1", "2"}));
  EXPECT_EQ(rows("SELECT c, id FROM t ORDER BY id DESC"), (Rows{"C|3", "NULL|2", "NULL|1"}));
  EXPECT_EQ(rows("SELECT id, c FROM t ORDER BY a"), (Rows{"1|NULL", "3|C", "2|NULL"}));
}

// sqlite_sequence is not read in M4 (spec §2.4): UNSUPPORTED also in the
// transaction that brought it, never a false SNAPSHOT_TOO_OLD.
TEST(SessionTest, SqliteSequenceIsUnsupportedAlsoInItsTransaction) {
  Pair p(kSetup);
  Session session(p.db());
  const auto code = [&](const char* sql) {
    Result<std::unique_ptr<Statement>> prepared = session.prepare(sql);
    if (!prepared.ok()) return prepared.status().code();
    const Result<bool> stepped = prepared.value()->step();
    return stepped.ok() ? StatusCode::kOk : stepped.status().code();
  };
  ASSERT_EQ(code("BEGIN"), StatusCode::kOk);
  ASSERT_EQ(code("CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT)"), StatusCode::kOk);
  EXPECT_EQ(code("SELECT * FROM sqlite_sequence"), StatusCode::kUnsupported);
  ASSERT_EQ(code("COMMIT"), StatusCode::kOk);
  EXPECT_EQ(code("SELECT * FROM sqlite_sequence"), StatusCode::kUnsupported);
}

// Two transactions each bringing sqlite_sequence conflict (spec §9); an
// autocommit CREATE runs again and succeeds.
TEST(SessionTest, TwoFirstAutoincrementTablesConflictAndRetry) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  Pair p(kSetup);
  Session a(p.db());
  Session b(p.db());
  ASSERT_TRUE(std::move(a.prepare("BEGIN")).value()->step().ok());
  ASSERT_TRUE(std::move(a.prepare("CREATE TABLE x(id INTEGER PRIMARY KEY AUTOINCREMENT)")).value()->step().ok());
  ASSERT_TRUE(std::move(b.prepare("CREATE TABLE y(id INTEGER PRIMARY KEY AUTOINCREMENT)")).value()->step().ok());
  const Result<bool> commit = std::move(a.prepare("COMMIT")).value()->step();
  ASSERT_FALSE(commit.ok());
  EXPECT_EQ(commit.status().code(), StatusCode::kConflict);
  // In autocommit (a database without sqlite_sequence yet): the first
  // attempt conflicts with another session's first AUTOINCREMENT table,
  // the retry finds sqlite_sequence and succeeds.
  Pair q(kSetup);
  Session c(q.db());
  Session d(q.db());
  auto create = std::move(c.prepare("CREATE TABLE w(id INTEGER PRIMARY KEY AUTOINCREMENT)")).value();
  int injected = 0;
  test_points::ScopedHandler during("transaction.transaction.put.staged", [&] {
    if (injected++ > 0) return;  // in c's first attempt
    ASSERT_TRUE(std::move(d.prepare("CREATE TABLE z(id INTEGER PRIMARY KEY AUTOINCREMENT)")).value()->step().ok());
  });
  const Result<bool> created = create->step();
  EXPECT_TRUE(created.ok()) << created.status().to_string();
  EXPECT_GT(injected, 1) << "c ran again";
  auto names = std::move(c.prepare("SELECT name FROM sqlite_schema ORDER BY name")).value();
  std::vector<std::string> seen;
  while (names->step().value()) seen.push_back(names->column(0).bytes);
  EXPECT_EQ(seen, (std::vector<std::string>{"sqlite_sequence", "t", "w", "z"}));
}

// busy_timeout and limit change a session for what starts afterwards.
TEST(SessionTest, TimeoutAndLimitsCanChange) {
  Pair p(kSetup);
  Session session(p.db());
  session.set_timeout(std::chrono::milliseconds(7));
  EXPECT_EQ(session.options().timeout, std::chrono::milliseconds(7));
  sql::ParseLimits limits = session.options().limits;
  limits.max_sql_length = 10;
  session.set_limits(limits);
  const Result<std::unique_ptr<Statement>> long_text = session.prepare("SELECT 1 + 2 + 3");
  ASSERT_FALSE(long_text.ok());
  EXPECT_EQ(long_text.status().code(), StatusCode::kLimitExceeded);
  EXPECT_EQ(long_text.status().detail(), StatusDetail::kTooBig);
  EXPECT_TRUE(session.prepare("SELECT 1").ok());
}

// Where each way of ending a transaction leaves last_transaction(), which
// the SQL histories use to replay in commit order (M4-12).
TEST(SessionTest, TheLastTransactionIsRecordedHoweverItEnds) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "record.db", create)).value();
  Session a(*db);
  Session b(*db);
  const auto run = [](Session& session, const char* sql) {
    Result<std::unique_ptr<Statement>> st = session.prepare(sql);
    if (!st.ok()) return st.status();
    for (;;) {
      const Result<bool> row = st.value()->step();
      if (!row.ok()) return row.status();
      if (!row.value()) return Status::Ok();
    }
  };
  // An autocommit SELECT on a new database: read-only at snapshot 0, committed.
  EXPECT_EQ(a.last_transaction().ended, 0u);
  ASSERT_TRUE(run(a, "SELECT 1").ok());
  EXPECT_EQ(a.last_transaction().ended, 1u);
  EXPECT_FALSE(run(a, "SELECT * FROM nowhere").ok());
  EXPECT_EQ(a.last_transaction().ended, 1u) << "a statement that fails to prepare ends no transaction";
  EXPECT_TRUE(a.last_transaction().committed);
  EXPECT_EQ(a.last_transaction().snapshot, kNoTimestamp);
  EXPECT_EQ(a.last_transaction().commit, kNoTimestamp);
  // Autocommit DDL and DML: read-write commits, one after the other.
  ASSERT_TRUE(run(a, "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT)").ok());
  const Timestamp created = a.last_transaction().commit;
  EXPECT_NE(created, kNoTimestamp);
  ASSERT_TRUE(run(a, "INSERT INTO t VALUES (1, 'a')").ok());
  EXPECT_EQ(a.last_transaction().snapshot, created);
  EXPECT_EQ(a.last_transaction().commit, created + 1);
  EXPECT_EQ(a.last_transaction().serialized, created + 1);
  // An explicit read-write transaction.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(run(a, "UPDATE t SET v = 'b' WHERE id = 1").ok());
  ASSERT_TRUE(run(a, "COMMIT").ok());
  EXPECT_TRUE(a.last_transaction().committed);
  EXPECT_EQ(a.last_transaction().commit, created + 2);
  // An explicit read-only one: serialized at its snapshot.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(run(a, "SELECT * FROM t").ok());
  ASSERT_TRUE(run(a, "COMMIT").ok());
  EXPECT_TRUE(a.last_transaction().committed);
  EXPECT_EQ(a.last_transaction().commit, kNoTimestamp);
  EXPECT_EQ(a.last_transaction().serialized, created + 2);
  // ROLLBACK.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(run(a, "UPDATE t SET v = 'c' WHERE id = 1").ok());
  ASSERT_TRUE(run(a, "ROLLBACK").ok());
  EXPECT_FALSE(a.last_transaction().committed);
  EXPECT_EQ(a.last_transaction().snapshot, created + 2);
  EXPECT_EQ(a.last_transaction().commit, kNoTimestamp);
  // A COMMIT that fails: another session changed the row first.
  ASSERT_TRUE(run(b, "BEGIN").ok());
  ASSERT_TRUE(run(b, "UPDATE t SET v = 'd' WHERE id = 1").ok());
  ASSERT_TRUE(run(a, "UPDATE t SET v = 'e' WHERE id = 1").ok());
  EXPECT_EQ(a.last_transaction().commit, created + 3);
  EXPECT_EQ(run(b, "COMMIT").code(), StatusCode::kConflict);
  EXPECT_FALSE(b.last_transaction().committed);
  EXPECT_EQ(b.last_transaction().snapshot, created + 2);
  EXPECT_EQ(b.last_transaction().commit, kNoTimestamp);
  // An autocommit statement that fails at run time is not committed.
  const std::uint64_t ended = a.last_transaction().ended;
  EXPECT_EQ(run(a, "INSERT INTO t VALUES (1, 'dup')").code(), StatusCode::kConstraint);
  EXPECT_EQ(a.last_transaction().ended, ended + 1);
  EXPECT_FALSE(a.last_transaction().committed);
  EXPECT_EQ(a.last_transaction().snapshot, created + 3);
  // BEGIN IMMEDIATE: an exclusive transaction.
  ASSERT_TRUE(run(a, "BEGIN IMMEDIATE").ok());
  ASSERT_TRUE(run(a, "INSERT INTO t VALUES (2, 'f')").ok());
  ASSERT_TRUE(run(a, "COMMIT").ok());
  EXPECT_TRUE(a.last_transaction().committed);
  EXPECT_EQ(a.last_transaction().commit, created + 4);
}

// Limits::max_result_buffer (NFR-SEC-02): what one statement holds in
// memory at once; SQLITE_LIMIT_LENGTH on bound values.
TEST(SessionTest, BufferedRowsAndBoundValuesAreLimited) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "buffer.db", create)).value();
  const auto run = [](Session& session, const std::string& sql) {
    Result<std::unique_ptr<Statement>> st = session.prepare(sql);
    if (!st.ok()) return st.status();
    for (;;) {
      const Result<bool> row = st.value()->step();
      if (!row.ok()) return row.status();
      if (!row.value()) return Status::Ok();
    }
  };
  Session setup(*db);
  ASSERT_TRUE(run(setup, "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT)").ok());
  for (int i = 1; i <= 100; ++i) {
    ASSERT_TRUE(run(setup, "INSERT INTO t VALUES (" + std::to_string(i) + ", '" + std::string(20, 'x') + "')").ok());
  }
  SessionOptions small;
  small.max_value_size = 100;     // the buffer limit is never below it
  small.max_result_buffer = 700;  // about 13 rows of t, 87 rowids
  Session s(*db, small);
  const auto limited = [&](const std::string& sql) {
    const Status status = run(s, sql);
    return status.code() == StatusCode::kLimitExceeded && status.detail() != StatusDetail::kTooBig;
  };
  EXPECT_TRUE(limited("SELECT * FROM t ORDER BY v")) << "a sort";
  EXPECT_TRUE(run(s, "SELECT * FROM t ORDER BY v LIMIT 3").ok()) << "a sort with LIMIT keeps 3 rows";
  EXPECT_TRUE(run(s, "SELECT * FROM t ORDER BY -id LIMIT 3").ok()) << "each row replaces the last kept";
  EXPECT_TRUE(run(s, "SELECT * FROM t ORDER BY id DESC").ok()) << "streams like ASC";
  EXPECT_TRUE(run(s, "SELECT * FROM t ORDER BY id DESC LIMIT 3").ok()) << "no range buffer";
  EXPECT_TRUE(run(s, "SELECT * FROM t WHERE id > 90 ORDER BY id DESC").ok()) << "a short range";
  EXPECT_TRUE(run(s, "SELECT * FROM t WHERE id > 80 ORDER BY id DESC").ok()) << "every column";
  EXPECT_TRUE(run(s, "SELECT id FROM t WHERE id > 80 ORDER BY id DESC").ok()) << "the ids only";
  EXPECT_TRUE(run(s, "SELECT * FROM t ORDER BY id").ok()) << "nothing buffered";
  EXPECT_TRUE(limited("DELETE FROM t")) << "100 rowids";
  EXPECT_TRUE(run(s, "UPDATE t SET v = v WHERE id > 20").ok()) << "80 rowids of 8 bytes";
  EXPECT_TRUE(limited("UPDATE t SET v = 'y'"));
  EXPECT_TRUE(limited("INSERT INTO t(v) SELECT v FROM t")) << "its own table, read first";
  EXPECT_TRUE(run(s, "DELETE FROM t WHERE id > 60").ok());
  Result<std::unique_ptr<Statement>> count = setup.prepare("SELECT id FROM t ORDER BY id DESC LIMIT 1");
  ASSERT_TRUE(count.ok());
  ASSERT_TRUE(count.value()->step().value());
  EXPECT_EQ(count.value()->column(0).integer, 60) << "only the statement that fit changed anything";

  SessionOptions long_values;
  long_values.max_value_size = 100000;
  long_values.max_result_buffer = 100;  // raised to the value limit
  Session l(*db, long_values);
  EXPECT_TRUE(run(l, "SELECT * FROM t ORDER BY v").ok()) << "a buffer holds at least one value's worth";

  SessionOptions short_values;
  short_values.max_value_size = 10;
  Session v(*db, short_values);
  Result<std::unique_ptr<Statement>> bound = v.prepare("SELECT ?1");
  ASSERT_TRUE(bound.ok());
  EXPECT_EQ(bound.value()->bind(1, sqlite_format::Value::of_text(std::string(11, 'z'))).detail(), StatusDetail::kTooBig);
  EXPECT_TRUE(bound.value()->bind(1, sqlite_format::Value::of_text(std::string(10, 'z'))).ok());
  EXPECT_EQ(bound.value()->bind(1, sqlite_format::Value::of_text(std::string(11, 'z'))).detail(), StatusDetail::kTooBig);
  ASSERT_TRUE(bound.value()->step().value());
  EXPECT_EQ(bound.value()->column(0).type, sqlite_format::Value::Type::kNull) << "a refused bind leaves NULL";
  // A column name is checked when the statement is prepared, not when it runs.
  Session names(*db);
  Result<std::unique_ptr<Statement>> named = names.prepare("SELECT 'abcdefgh'");  // its name is 10 bytes
  ASSERT_TRUE(named.ok());
  names.set_max_value_size(9);
  EXPECT_TRUE(named.value()->step().ok()) << "prepared before the limit was lowered";
  EXPECT_EQ(names.prepare("SELECT 'abcdefgh'").status().detail(), StatusDetail::kTooBig);
  EXPECT_EQ(run(v, "SELECT v FROM t WHERE id = 1").detail(), StatusDetail::kTooBig) << "a column of 20 bytes";
  EXPECT_EQ(run(v, "SELECT * FROM t WHERE id = 1").detail(), StatusDetail::kTooBig) << "through *";
}

// The parsed table definitions are kept within a bound (M4.5-7): by count
// and by bytes of CREATE TABLE text, the least recently used dropped
// first. A table whose definition was dropped is read as before (parsed
// again); a statement whose binding held the dropped definition is bound
// anew, one that kept using its table keeps both.
TEST(SessionTest, TheParsedDefinitionsKeptAreBounded) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "schemas.db", create)).value();
  Session session(*db);
  const auto run = [&](const std::string& sql) {
    Result<std::unique_ptr<Statement>> st = session.prepare(sql);
    if (!st.ok()) return st.status();
    for (;;) {
      const Result<bool> row = st.value()->step();
      if (!row.ok()) return row.status();
      if (!row.value()) return Status::Ok();
    }
  };
  const int tables = static_cast<int>(Database::kMaxCachedSchemas) + 44;
  ASSERT_TRUE(run("CREATE TABLE hot(id INTEGER PRIMARY KEY, v)").ok());
  ASSERT_TRUE(run("INSERT INTO hot VALUES (1, 'hot')").ok());
  ASSERT_TRUE(run("CREATE TABLE cold(id INTEGER PRIMARY KEY, v)").ok());
  std::unique_ptr<Statement> from_hot = std::move(session.prepare("SELECT v FROM hot")).value();
  std::unique_ptr<Statement> from_cold = std::move(session.prepare("SELECT v FROM cold")).value();
  ASSERT_TRUE(from_cold->step().ok());
  const std::uint64_t cold_bound = from_cold->bindings();
  std::uint64_t hot_bound = 0;
  for (int i = 0; i < tables; ++i) {
    const std::string name = "t" + std::to_string(i);
    ASSERT_TRUE(run("CREATE TABLE " + name + "(id INTEGER PRIMARY KEY, c" + std::to_string(i) + ")").ok());
    ASSERT_TRUE(run("INSERT INTO " + name + " VALUES (1, " + std::to_string(i) + ")").ok());
    ASSERT_TRUE(run("SELECT * FROM " + name).ok());
    const Result<bool> hot_row = from_hot->step();  // the hot table's definition used throughout
    ASSERT_TRUE(hot_row.ok()) << hot_row.status().to_string();
    ASSERT_TRUE(hot_row.value());
    from_hot->reset();
    if (i == 0) hot_bound = from_hot->bindings();
    ASSERT_LE(db->cached_schemas(), Database::kMaxCachedSchemas);
  }
  EXPECT_EQ(db->cached_schemas(), Database::kMaxCachedSchemas);
  EXPECT_EQ(from_hot->bindings(), hot_bound) << "the most recently used stays";
  ASSERT_TRUE(from_cold->step().ok());
  EXPECT_EQ(from_cold->bindings(), cold_bound + 1) << "its definition was dropped: bound anew";
  std::unique_ptr<Statement> first = std::move(session.prepare("SELECT c0 FROM t0")).value();
  const Result<bool> first_row = first->step();
  ASSERT_TRUE(first_row.ok()) << first_row.status().to_string();
  ASSERT_TRUE(first_row.value());
  EXPECT_EQ(first->column(0).integer, 0) << "parsed again";

  // The text bound: definitions of 300 KB each (a long comment kept in the text).
  const std::string comment = "/*" + std::string(300 * 1024, 'x') + "*/";
  for (int i = 0; i < 20; ++i) {
    const std::string name = "w" + std::to_string(i);
    ASSERT_TRUE(run("CREATE TABLE " + name + "(id INTEGER PRIMARY KEY " + comment + ", v)").ok());
    ASSERT_TRUE(run("SELECT * FROM " + name).ok());
    ASSERT_LE(db->cached_schema_text(), Database::kMaxCachedSchemaText);
  }
  EXPECT_LT(db->cached_schemas(), Database::kMaxCachedSchemas);
  EXPECT_GT(db->cached_schema_text(), Database::kMaxCachedSchemaText - 400 * 1024);

  // One definition over the byte bound is kept, alone.
  const std::string huge = "/*" + std::string(Database::kMaxCachedSchemaText + 1024, 'y') + "*/";
  ASSERT_TRUE(run("CREATE TABLE huge(id INTEGER PRIMARY KEY " + huge + ", v)").ok());
  ASSERT_TRUE(run("SELECT * FROM huge").ok());
  EXPECT_EQ(db->cached_schemas(), 1u);
  EXPECT_GT(db->cached_schema_text(), Database::kMaxCachedSchemaText);
}

// A prepared statement keeps its binding while its tables are the same
// (M4.5-13): each run still looks the table up in its transaction, so a
// table dropped and created again (another object, other columns) is bound
// anew, and a concurrent DDL on it still conflicts with a transaction that
// used the kept binding.
TEST(SessionTest, AStatementKeepsItsBindingWhileItsTablesAreTheSame) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "bindings.db", create)).value();
  const auto run = [](Session& session, const char* sql) {
    Result<std::unique_ptr<Statement>> st = session.prepare(sql);
    if (!st.ok()) return st.status();
    for (;;) {
      const Result<bool> row = st.value()->step();
      if (!row.ok()) return row.status();
      if (!row.value()) return Status::Ok();
    }
  };
  // All the rows of a prepared statement, as text.
  const auto rows = [](Statement& st) {
    std::vector<std::string> out;
    for (;;) {
      const Result<bool> stepped = st.step();
      if (!stepped.ok()) {
        out.push_back("error " + std::string(stepped.status().message()));
        return out;
      }
      if (!stepped.value()) return out;
      std::string row;
      for (int i = 0; i < st.column_count(); ++i) {
        const Value v = st.column(i);
        row += (i > 0 ? "|" : "") + (v.type == Value::Type::kInteger ? std::to_string(v.integer)
                                     : v.type == Value::Type::kNull  ? std::string("NULL")
                                                                      : v.bytes);
      }
      out.push_back(row);
    }
  };
  using Rows = std::vector<std::string>;
  Session a(*db);
  Session b(*db);
  ASSERT_TRUE(run(a, "CREATE TABLE t(id INTEGER PRIMARY KEY, v)").ok());
  ASSERT_TRUE(run(a, "CREATE TABLE w(x)").ok());
  ASSERT_TRUE(run(a, "INSERT INTO t VALUES (1, 'one')").ok());
  std::unique_ptr<Statement> select = std::move(a.prepare("SELECT * FROM t")).value();
  const std::uint64_t at_prepare = select->bindings();
  EXPECT_EQ(rows(*select), (Rows{"1|one"}));
  EXPECT_EQ(rows(*select), (Rows{"1|one"}));
  EXPECT_EQ(select->bindings(), at_prepare) << "the same table: the binding kept";

  ASSERT_TRUE(run(b, "DROP TABLE t").ok());
  ASSERT_TRUE(run(b, "CREATE TABLE t(id INTEGER PRIMARY KEY, v, extra)").ok());
  ASSERT_TRUE(run(b, "INSERT INTO t VALUES (2, 'two', 'x')").ok());
  EXPECT_EQ(rows(*select), (Rows{"2|two|x"})) << "another table under the name: bound anew";
  EXPECT_EQ(select->column_count(), 3);
  EXPECT_EQ(select->bindings(), at_prepare + 1);
  EXPECT_EQ(rows(*select), (Rows{"2|two|x"}));
  EXPECT_EQ(select->bindings(), at_prepare + 1);

  ASSERT_TRUE(run(b, "DROP TABLE t").ok());
  EXPECT_EQ(rows(*select), (Rows{"error no such table"})) << "no table: the binder reports it";
  ASSERT_TRUE(run(b, "CREATE TABLE t(id INTEGER PRIMARY KEY, v)").ok());
  EXPECT_EQ(rows(*select), (Rows{}));

  // In a transaction, a run with the kept binding is a validated read of t.
  EXPECT_EQ(rows(*select), (Rows{}));
  const std::uint64_t kept = select->bindings();
  ASSERT_TRUE(run(a, "BEGIN").ok());
  EXPECT_EQ(rows(*select), (Rows{}));
  EXPECT_EQ(select->bindings(), kept);
  ASSERT_TRUE(run(a, "INSERT INTO w VALUES (1)").ok());  // a write elsewhere: the read of t is validated
  ASSERT_TRUE(run(b, "DROP TABLE t").ok());
  ASSERT_TRUE(run(b, "CREATE TABLE t(id INTEGER PRIMARY KEY, v)").ok());
  EXPECT_EQ(run(a, "COMMIT").code(), StatusCode::kConflict);

  // A prepared write likewise: kept, and still conflicting with DDL on its table.
  std::unique_ptr<Statement> insert = std::move(a.prepare("INSERT INTO t(v) VALUES ('w')")).value();
  ASSERT_TRUE(insert->step().ok());
  ASSERT_TRUE(insert->step().ok());
  const std::uint64_t written = insert->bindings();
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(insert->step().ok());
  EXPECT_EQ(insert->bindings(), written);
  ASSERT_TRUE(run(b, "DROP TABLE t").ok());
  EXPECT_EQ(run(a, "COMMIT").code(), StatusCode::kConflict);

  // Kept also for the schema table, a name in another case or quotes, and
  // both tables of an INSERT ... SELECT.
  ASSERT_TRUE(run(b, "CREATE TABLE t(id INTEGER PRIMARY KEY, v)").ok());
  ASSERT_TRUE(run(b, "INSERT INTO t VALUES (1, 'one'), (2, 'two')").ok());
  for (const char* text : {"SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name", "SELECT v FROM \"T\"",
                           "SELECT v FROM [t] WHERE id = 2", "INSERT INTO w SELECT v FROM t"}) {
    std::unique_ptr<Statement> st = std::move(a.prepare(text)).value();
    const Rows first = rows(*st);
    const std::uint64_t bound = st->bindings();
    EXPECT_EQ(rows(*st), first) << text;
    EXPECT_EQ(st->bindings(), bound) << text;
  }

  // A table created in a transaction has no root page until its commit:
  // after it, the table is another one for the binding.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(run(a, "CREATE TABLE z(x)").ok());
  std::unique_ptr<Statement> from_z = std::move(a.prepare("SELECT * FROM z")).value();
  EXPECT_EQ(rows(*from_z), (Rows{}));
  const std::uint64_t in_creation = from_z->bindings();
  ASSERT_TRUE(run(a, "INSERT INTO z VALUES (5)").ok());
  ASSERT_TRUE(run(a, "COMMIT").ok());
  EXPECT_EQ(rows(*from_z), (Rows{"5"}));
  EXPECT_EQ(from_z->bindings(), in_creation + 1);

  // A lower column limit set after the prepare applies to a kept binding as
  // to a new one (the limit is part of what is kept).
  std::unique_ptr<Statement> wide = std::move(a.prepare("SELECT id, v FROM t")).value();
  EXPECT_EQ(rows(*wide).size(), 2u);
  sql::ParseLimits narrow;
  narrow.max_columns = 1;
  a.set_limits(narrow);
  EXPECT_EQ(rows(*wide), (Rows{"error too many columns in result set"}));
}

// FR-TX-09 at the SQL level (D22): a transaction that used a table, or
// looked for one that was not there, conflicts with a concurrent DROP or
// CREATE of it.
TEST(SessionTest, ATransactionConflictsWithDdlOnTheTablesItUsed) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "ddl.db", create)).value();
  const auto run = [](Session& session, const char* sql) {
    Result<std::unique_ptr<Statement>> st = session.prepare(sql);
    if (!st.ok()) return st.status();
    for (;;) {
      const Result<bool> row = st.value()->step();
      if (!row.ok()) return row.status();
      if (!row.value()) return Status::Ok();
    }
  };
  Session a(*db);
  Session b(*db);
  ASSERT_TRUE(run(a, "CREATE TABLE t(id INTEGER PRIMARY KEY, v)").ok());
  ASSERT_TRUE(run(a, "CREATE TABLE u(id INTEGER PRIMARY KEY, v)").ok());

  // A write to t, then t dropped by another connection: COMMIT conflicts.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(run(a, "INSERT INTO t VALUES (1, 'a')").ok());
  ASSERT_TRUE(run(b, "DROP TABLE t").ok());
  EXPECT_EQ(run(a, "COMMIT").code(), StatusCode::kConflict);
  EXPECT_EQ(run(a, "SELECT * FROM t").code(), StatusCode::kError) << "t is gone";

  // A table looked for and not found, then created: COMMIT conflicts.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  EXPECT_EQ(run(a, "SELECT * FROM n").code(), StatusCode::kError) << "no such table";
  ASSERT_TRUE(run(a, "INSERT INTO u VALUES (1, 'a')").ok());
  ASSERT_TRUE(run(b, "CREATE TABLE n(x)").ok());
  EXPECT_EQ(run(a, "COMMIT").code(), StatusCode::kConflict);

  // The same with the table named in quotes of every kind.
  ASSERT_TRUE(run(a, "CREATE TABLE w(x)").ok());
  for (const char* insert : {"INSERT INTO \"u\" VALUES (10, 'q')", "INSERT INTO [u] VALUES (11, 'q')",
                             "INSERT INTO `u` VALUES (12, 'q')", "INSERT INTO U VALUES (13, 'q')"}) {
    ASSERT_TRUE(run(a, "BEGIN").ok());
    ASSERT_TRUE(run(a, insert).ok()) << insert;
    ASSERT_TRUE(run(b, "DROP TABLE u").ok());
    ASSERT_TRUE(run(b, "CREATE TABLE u(id INTEGER PRIMARY KEY, v)").ok());
    EXPECT_EQ(run(a, "COMMIT").code(), StatusCode::kConflict) << insert;
  }
  for (const char* select : {"SELECT * FROM \"u\"", "SELECT * FROM [u]", "SELECT * FROM `u`"}) {
    ASSERT_TRUE(run(a, "BEGIN").ok());
    ASSERT_TRUE(run(a, select).ok()) << select;
    ASSERT_TRUE(run(a, "INSERT INTO w VALUES (NULL)").ok());  // a write elsewhere: the read of u is validated
    ASSERT_TRUE(run(b, "DROP TABLE u").ok());
    ASSERT_TRUE(run(b, "CREATE TABLE u(id INTEGER PRIMARY KEY, v)").ok());
    EXPECT_EQ(run(a, "COMMIT").code(), StatusCode::kConflict) << select;
  }

  // DDL on a table the transaction did not use: no conflict.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(run(a, "INSERT INTO u VALUES (2, 'b')").ok());
  ASSERT_TRUE(run(b, "DROP TABLE n").ok());
  EXPECT_TRUE(run(a, "COMMIT").ok());

  // A transaction's own DDL against another's use of the table: the DDL
  // commits first, the user conflicts.
  ASSERT_TRUE(run(a, "BEGIN").ok());
  ASSERT_TRUE(run(a, "UPDATE u SET v = 'c' WHERE id = 2").ok());
  ASSERT_TRUE(run(b, "BEGIN").ok());
  ASSERT_TRUE(run(b, "DROP TABLE u").ok());
  ASSERT_TRUE(run(b, "CREATE TABLE u(id INTEGER PRIMARY KEY, w)").ok());
  ASSERT_TRUE(run(b, "COMMIT").ok());
  EXPECT_EQ(run(a, "COMMIT").code(), StatusCode::kConflict);
}

// sqlite_sequence follows the rows INSERT statements inserted, as SQLite's
// sqlite3AutoincrementEnd: not a row an UPDATE moved, still a row inserted
// and deleted in its transaction, not the rows of a statement that failed.
TEST(SessionTest, SqliteSequenceIsWhatSqliteWrites) {
  const char* const statements[] = {
      "CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v)",
      "CREATE TABLE b(id INTEGER PRIMARY KEY AUTOINCREMENT, v)",
      "INSERT INTO a VALUES (5, 'x')",
      "UPDATE a SET id = 100 WHERE id = 5",
      "BEGIN",
      "INSERT INTO a VALUES (9223372036854775807, 'm')",
      "DELETE FROM a WHERE id = 9223372036854775807",
      "COMMIT",
      "INSERT INTO b VALUES (3, 'a')",
      "INSERT INTO b VALUES (10, 'b'), (3, 'duplicate')",  // fails: 10 does not count
      "BEGIN",
      "INSERT INTO b VALUES (20, 'b'), (3, 'duplicate')",  // fails within a transaction: 20 does not count
      "INSERT INTO b VALUES (4, 'c')",
      "COMMIT",
      "CREATE TABLE c(id INTEGER PRIMARY KEY AUTOINCREMENT, v)",
      "INSERT INTO c VALUES (5, 'x')",
      "UPDATE c SET id = 100 WHERE id = 5",  // a moved row does not count
  };
  TempDir dir;
  const std::string theirs = dir.file("theirs.db");
  const std::string ours = dir.file("ours.db");
  {
    test_support::OracleDb db(theirs);
    for (const char* sql : statements) {
      try {
        db.exec(sql);
      } catch (const std::runtime_error&) {
        // the duplicate fails here too
      }
    }
  }
  {
    OsVfs vfs;
    StorageOptions create;
    create.create = true;
    std::unique_ptr<Database> db = std::move(Database::open(vfs, ours, create)).value();
    Session session(*db);
    for (const char* sql : statements) {
      Result<std::unique_ptr<Statement>> st = session.prepare(sql);
      if (!st.ok()) continue;
      while (true) {
        const Result<bool> row = st.value()->step();
        if (!row.ok() || !row.value()) break;
      }
    }
  }
  const auto sequence = [](const std::string& path) {
    test_support::OracleDb db(path);
    std::string out;
    for (const auto& row : db.query("SELECT name, seq FROM sqlite_sequence ORDER BY name")) out += row[0] + "=" + row[1] + " ";
    return out;
  };
  EXPECT_EQ(sequence(ours), sequence(theirs));
  EXPECT_EQ(sequence(theirs), "a=9223372036854775807 b=4 c=5 ");
}

// Garbage collection runs as commits go (Database::after_commit, every
// kGcEveryCommits commits): old versions no snapshot can see are reclaimed,
// so a row updated again and again does not keep every version (FR-TX-08).
TEST(SessionTest, OldVersionsAreReclaimedAsCommitsGo) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "gc.db", create)).value();
  Session s(*db);
  const auto run = [&](const std::string& sql) {
    Result<std::unique_ptr<Statement>> st = s.prepare(sql);
    if (!st.ok()) return st.status();
    for (;;) {
      const Result<bool> row = st.value()->step();
      if (!row.ok()) return row.status();
      if (!row.value()) return Status::Ok();
    }
  };
  ASSERT_TRUE(run("CREATE TABLE t(id INTEGER PRIMARY KEY, n)").ok());
  ASSERT_TRUE(run("INSERT INTO t VALUES (1, 0)").ok());
  for (int i = 0; i < 500; ++i) ASSERT_TRUE(run("UPDATE t SET n = n + 1 WHERE id = 1").ok());
  const Metrics& metrics = db->manager().metrics();
  EXPECT_GE(metrics.get(Counter::kGcRuns), 500 / Database::kGcEveryCommits);
  EXPECT_GE(metrics.get(Counter::kVersionsReclaimed), 400u);
}

}  // namespace
}  // namespace api
}  // namespace sqlio
