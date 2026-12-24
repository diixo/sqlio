// The C++ RAII facade (FR-API-02, ADR-0010; roadmap M4-10b). This test
// includes only the public header and links only the shared library, which
// exports nothing but the C API, so the facade can use nothing else.

#include "sqlio/sqlio.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using sqlio::cxx::Connection;
using sqlio::cxx::Error;
using sqlio::cxx::Statement;
using sqlio::cxx::Transaction;
using sqlio::cxx::TransactionMode;

// A fresh directory, removed afterwards.
class TempDir {
 public:
  TempDir() {
    static std::atomic<unsigned> counter{0};
    path_ = std::filesystem::temp_directory_path() /
            ("sqlio_cxx_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
             std::to_string(counter.fetch_add(1)));
    std::filesystem::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  std::string file(const char* name) const { return (path_ / name).string(); }

 private:
  std::filesystem::path path_;
};

template <typename F>
Error error_of(F&& f) {
  try {
    f();
  } catch (const Error& e) {
    return e;
  }
  ADD_FAILURE() << "no Error thrown";
  return Error(SQLIO_OK, "none");
}

TEST(CxxFacadeTest, PrepareBindStepAndRead) {
  Connection db(":memory:");
  db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, score REAL, data BLOB, note)");
  Statement insert = db.prepare("INSERT INTO t VALUES (?, ?, ?, ?, ?)");
  EXPECT_EQ(insert.parameter_count(), 5);
  EXPECT_FALSE(insert.readonly());
  const unsigned char bytes[] = {0, 1, 2};
  insert.bind(1, 7).bind(2, "seven").bind(3, 7.5).bind_blob(4, bytes, sizeof(bytes)).bind(5, nullptr);
  EXPECT_FALSE(insert.step());
  EXPECT_EQ(db.changes(), 1);
  EXPECT_EQ(db.last_insert_rowid(), 7);
  insert.reset();
  insert.clear_bindings();
  insert.bind(1, std::int64_t{8}).bind(2, std::string("eight")).bind(3, std::string_view("8.25x", 4));
  EXPECT_FALSE(insert.step());
  EXPECT_EQ(db.total_changes(), 2);

  Statement select = db.prepare("SELECT id, name, score, data, note FROM t ORDER BY id");
  EXPECT_TRUE(select.readonly());
  ASSERT_EQ(select.column_count(), 5);
  EXPECT_STREQ(select.column_name(1), "name");
  ASSERT_TRUE(select.step());
  EXPECT_EQ(select.column_type(0), SQLIO_INTEGER);
  EXPECT_EQ(select.column_int64(0), 7);
  EXPECT_EQ(select.column_text(1), "seven");
  EXPECT_DOUBLE_EQ(select.column_double(2), 7.5);
  const std::string_view blob = select.column_blob(3);
  ASSERT_EQ(blob.size(), 3u);
  EXPECT_EQ(std::memcmp(blob.data(), bytes, 3), 0);
  EXPECT_TRUE(select.column_is_null(4));
  EXPECT_EQ(select.column_text(4), "");
  ASSERT_TRUE(select.step());
  EXPECT_EQ(select.column_text(2), "8.25") << "text bound into a REAL column";
  EXPECT_EQ(select.column_type(1), SQLIO_TEXT);
  EXPECT_FALSE(select.step());

  // An empty blob is a blob, not NULL; text keeps an embedded NUL.
  Statement values = db.prepare("SELECT ?1, ?2");
  values.bind_blob(1, nullptr, 0).bind(2, std::string_view("a\0b", 3));
  ASSERT_TRUE(values.step());
  EXPECT_EQ(values.column_type(0), SQLIO_BLOB);
  EXPECT_TRUE(values.column_blob(0).empty());
  EXPECT_EQ(values.column_text(1), std::string_view("a\0b", 3));
}

// FR-API-02: an empty blob, SQL NULL and a missing buffer are distinct.
TEST(CxxFacadeTest, NonemptyBlobNeedsABuffer) {
  Connection db(":memory:");
  Statement s = db.prepare("SELECT ?1, ?2");
  s.bind_blob(1, nullptr, 0).bind(2, nullptr);
  EXPECT_EQ(error_of([&] { s.bind_blob(1, nullptr, 1); }).code(), SQLIO_MISUSE);
  ASSERT_TRUE(s.step());
  EXPECT_EQ(s.column_type(0), SQLIO_BLOB);
  EXPECT_TRUE(s.column_blob(0).empty());
  EXPECT_TRUE(s.column_is_null(1));
}

// Whether `bind(1, value)` compiles for a T.
template <typename T, typename = void>
struct Bindable : std::false_type {};
template <typename T>
struct Bindable<T, std::void_t<decltype(std::declval<Statement&>().bind(1, std::declval<T>()))>> : std::true_type {};

// Every integer type binds as an INTEGER (on every platform, whatever
// int64_t is), floating types as REAL, bool as 0 or 1; characters do not
// bind, so 'a' never becomes 97 by accident.
TEST(CxxFacadeTest, ValuesOfEveryTypeBind) {
  static_assert(Bindable<int>::value && Bindable<long>::value && Bindable<long long>::value, "");
  static_assert(Bindable<unsigned>::value && Bindable<std::size_t>::value && Bindable<std::uint64_t>::value, "");
  static_assert(Bindable<short>::value && Bindable<std::int8_t>::value && Bindable<bool>::value, "");
  static_assert(Bindable<float>::value && Bindable<long double>::value, "");
  static_assert(Bindable<const char*>::value && Bindable<std::string>::value && Bindable<std::string_view>::value, "");
  static_assert(!Bindable<char>::value && !Bindable<wchar_t>::value && !Bindable<char32_t>::value, "");
  Connection db(":memory:");
  Statement s = db.prepare("SELECT ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8");
  s.bind(1, 5u).bind(2, std::size_t{6}).bind(3, -7L).bind(4, 8LL).bind(5, short{9}).bind(6, true);
  s.bind(7, 2.5f).bind(8, std::string_view());
  ASSERT_TRUE(s.step());
  for (int c = 0; c < 6; ++c) EXPECT_EQ(s.column_type(c), SQLIO_INTEGER) << c;
  EXPECT_EQ(s.column_int64(0), 5);
  EXPECT_EQ(s.column_int64(1), 6);
  EXPECT_EQ(s.column_int64(2), -7);
  EXPECT_EQ(s.column_int64(3), 8);
  EXPECT_EQ(s.column_int64(4), 9);
  EXPECT_EQ(s.column_int64(5), 1);
  EXPECT_EQ(s.column_type(6), SQLIO_FLOAT);
  EXPECT_EQ(s.column_type(7), SQLIO_TEXT) << "an empty view is '', not NULL";
  s.reset();
  s.bind(1, std::uint64_t{9223372036854775807ULL});
  const Error big = error_of([&] { s.bind(2, std::uint64_t{9223372036854775808ULL}); });
  EXPECT_EQ(big.code(), SQLIO_TOOBIG) << "above INT64_MAX: no INTEGER holds it";
}

TEST(CxxFacadeTest, ErrorsCarryTheCodesAndTheMessage) {
  Connection db(":memory:");
  db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); INSERT INTO t VALUES (1)");
  const Error duplicate = error_of([&] { db.exec("INSERT INTO t VALUES (1)"); });
  EXPECT_EQ(duplicate.code(), SQLIO_CONSTRAINT);
  EXPECT_EQ(duplicate.extended_code(), SQLIO_CONSTRAINT_PRIMARYKEY);
  EXPECT_STRNE(duplicate.what(), "");
  const Error syntax = error_of([&] { db.prepare("SELEC 1"); });
  EXPECT_EQ(syntax.code(), SQLIO_ERROR);
  EXPECT_EQ(db.try_exec("INSERT INTO t VALUES (1)"), SQLIO_CONSTRAINT_PRIMARYKEY);
  EXPECT_EQ(db.try_exec("INSERT INTO t VALUES (2)"), SQLIO_OK);
  Statement s = db.prepare("SELECT ?");
  const Error range = error_of([&] { s.bind(2, 1); });
  EXPECT_EQ(range.code(), SQLIO_RANGE);
  const Error limit = error_of([&] { db.exec("SELECT 1 LIMIT 'x'"); });
  EXPECT_EQ(limit.code(), SQLIO_MISMATCH);
}

TEST(CxxFacadeTest, OpenFailuresThrowAndLeakNothing) {
  TempDir dir;
  const Error missing = error_of([&] { Connection db(dir.file("missing.db"), SQLIO_OPEN_READWRITE); });
  EXPECT_EQ(missing.code(), SQLIO_CANTOPEN);
  const Error flags = error_of([&] { Connection db(":memory:", 0); });
  EXPECT_EQ(flags.code(), SQLIO_MISUSE);
  const Error uri = error_of([&] { Connection db("file:x.db?mode=rwc", SQLIO_OPEN_READWRITE | SQLIO_OPEN_URI); });
  EXPECT_EQ(uri.code(), SQLIO_PERM);
}

// A script runs statement by statement; prepare gives the rest.
TEST(CxxFacadeTest, ScriptsAndTheRest) {
  Connection db(":memory:");
  db.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1); INSERT INTO t VALUES (2); -- done\n");
  std::string_view rest;
  Statement first = db.prepare("SELECT a FROM t ORDER BY a; SELECT 9", &rest);
  EXPECT_EQ(rest, " SELECT 9");
  ASSERT_TRUE(first.step());
  EXPECT_EQ(first.column_int64(0), 1);
  Statement empty = db.prepare("  ;  ");
  EXPECT_FALSE(empty) << "no statement";
  EXPECT_EQ(error_of([&] { empty.step(); }).code(), SQLIO_MISUSE);
  EXPECT_TRUE(first);
}

TEST(CxxFacadeTest, MovesAndLifetimes) {
  Statement outliving;
  {
    Connection a(":memory:");
    a.exec("CREATE TABLE t(a); INSERT INTO t VALUES (5)");
    Connection b(std::move(a));
    EXPECT_EQ(a.handle(), nullptr);
    Connection c(":memory:");
    c = std::move(b);  // c's own connection closes
    outliving = c.prepare("SELECT a FROM t");
    Statement moved(std::move(outliving));
    EXPECT_FALSE(outliving);
    outliving = std::move(moved);
  }
  // The connection closed with a statement alive: it goes with the statement.
  ASSERT_TRUE(outliving.step());
  EXPECT_EQ(outliving.column_int64(0), 5);

  // Assigning over a statement finalizes it: close() then finds none left.
  Connection db(":memory:");
  Statement s = db.prepare("SELECT 1");
  s = db.prepare("SELECT 2");
  EXPECT_EQ(error_of([&] { db.close(); }).code(), SQLIO_BUSY) << "one statement is alive";
  s = Statement();
  db.close();
  EXPECT_EQ(db.handle(), nullptr);
}

TEST(CxxFacadeTest, TransactionsCommitOrRollBack) {
  Connection db(":memory:");
  db.exec("CREATE TABLE t(a)");
  {
    Transaction txn(db);
    EXPECT_FALSE(db.autocommit());
    EXPECT_EQ(db.txn_state(), SQLIO_TXN_READ);
    db.exec("INSERT INTO t VALUES (1)");
    txn.commit();
    EXPECT_TRUE(db.autocommit());
  }
  try {
    Transaction txn(db, TransactionMode::kImmediate);
    EXPECT_EQ(db.txn_state(), SQLIO_TXN_WRITE);
    db.exec("INSERT INTO t VALUES (2)");
    db.exec("INSERT INTO nowhere VALUES (3)");  // throws: the transaction rolls back
    ADD_FAILURE() << "no throw";
  } catch (const Error& e) {
    EXPECT_EQ(e.code(), SQLIO_ERROR);
  }
  EXPECT_TRUE(db.autocommit());
  Statement count = db.prepare("SELECT a FROM t");
  int rows = 0;
  while (count.step()) ++rows;
  EXPECT_EQ(rows, 1);
  {
    Transaction txn(db, TransactionMode::kExclusive);
    txn.rollback();
    EXPECT_TRUE(db.autocommit());
  }  // nothing more to do
  {
    Transaction txn(db);
    txn.commit();
    const Error ended = error_of([&] { txn.commit(); });
    EXPECT_EQ(ended.code(), SQLIO_MISUSE) << "it has ended";
    EXPECT_STREQ(ended.what(), "the transaction has ended");
    EXPECT_EQ(txn.try_commit(), SQLIO_MISUSE);
    txn.rollback();  // nothing to do
    db.exec("BEGIN");  // a transaction of the caller's own
  }
  EXPECT_FALSE(db.autocommit()) << "an ended Transaction leaves later ones alone";
  db.exec("ROLLBACK");
  {
    Transaction txn(db);
    db.exec("ROLLBACK");  // ended without the object
    txn.rollback();       // nothing left to roll back: no error
  }

  // A Transaction follows its connection when the Connection object moves,
  // and moves itself.
  {
    Transaction txn(db);
    db.exec("INSERT INTO t VALUES (9)");
    Connection moved(std::move(db));
    Transaction other(std::move(txn));
    EXPECT_FALSE(moved.autocommit());
    db = std::move(moved);
  }  // other rolls back on db's connection
  EXPECT_TRUE(db.autocommit());
  Statement nine = db.prepare("SELECT a FROM t WHERE a = 9");
  EXPECT_FALSE(nine.step()) << "rolled back";
}

// FR-API-02: leaving the scope must undo the write and release the writer
// token, even when preparing new SQL would fail during stack unwinding.
TEST(CxxFacadeTest, RollbackSurvivesAShorterSqlLimit) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection db(path);
  Connection next(path);
  next.busy_timeout(std::chrono::milliseconds(0));
  db.exec("CREATE TABLE t(a)");
  const int limit = db.limit(SQLIO_LIMIT_SQL_LENGTH);
  struct LeaveScope {};
  try {
    Transaction txn(db, TransactionMode::kImmediate);
    db.exec("INSERT INTO t VALUES (1)");
    db.limit(SQLIO_LIMIT_SQL_LENGTH, 6);
    Transaction moved(std::move(txn));
    throw LeaveScope{};
  } catch (const LeaveScope&) {
  }
  db.limit(SQLIO_LIMIT_SQL_LENGTH, limit);
  EXPECT_TRUE(db.autocommit());
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_NONE);
  EXPECT_EQ(next.try_exec("BEGIN IMMEDIATE; ROLLBACK"), SQLIO_OK);
  EXPECT_FALSE(db.prepare("SELECT a FROM t").step());

  Transaction explicit_rollback(db);
  db.limit(SQLIO_LIMIT_SQL_LENGTH, 0);
  explicit_rollback.rollback();
  EXPECT_TRUE(db.autocommit());
  db.close();  // no statement held after rollback
}

TEST(CxxFacadeTest, TransactionNeedsAWayToRollBackBeforeBegin) {
  Connection db(":memory:");
  db.limit(SQLIO_LIMIT_SQL_LENGTH, 6);  // BEGIN fits, ROLLBACK does not
  EXPECT_EQ(error_of([&] { Transaction t(db); }).code(), SQLIO_TOOBIG);
  EXPECT_TRUE(db.autocommit());
}

// A plain transaction whose COMMIT conflicts throws BUSY_SNAPSHOT and is
// rolled back; a retry loop runs it again.
TEST(CxxFacadeTest, ConflictsAndRetries) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  a.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, n); INSERT INTO t VALUES (1, 0)");
  Transaction ta(a);
  a.exec("UPDATE t SET n = n + 1 WHERE id = 1");
  Transaction tb(b);
  b.exec("UPDATE t SET n = n + 10 WHERE id = 1");
  ta.commit();
  const Error conflict = error_of([&] { tb.commit(); });
  EXPECT_EQ(conflict.code(), SQLIO_BUSY);
  EXPECT_EQ(conflict.extended_code(), SQLIO_BUSY_SNAPSHOT);
  EXPECT_TRUE(b.autocommit());
  tb.rollback();  // already rolled back by the engine: no second error
  for (;;) {
    Transaction retry(b);
    b.exec("UPDATE t SET n = n + 10 WHERE id = 1");
    if (retry.try_commit() == SQLIO_OK) break;
  }
  Statement read = a.prepare("SELECT n FROM t");
  ASSERT_TRUE(read.step());
  EXPECT_EQ(read.column_int64(0), 11);
}

// A COMMIT that times out waiting for an exclusive transaction throws BUSY
// and leaves the transaction open; it may commit later.
TEST(CxxFacadeTest, ACommitThatTimesOutStaysOpen) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection holder(path);
  Connection writer(path);
  holder.exec("CREATE TABLE t(a)");
  writer.busy_timeout(std::chrono::milliseconds(20));
  Transaction plain(writer);
  writer.exec("INSERT INTO t VALUES (1)");
  Transaction exclusive(holder, TransactionMode::kImmediate);
  const Error busy = error_of([&] { plain.commit(); });
  EXPECT_EQ(busy.extended_code(), SQLIO_BUSY);
  EXPECT_FALSE(writer.autocommit()) << "still open";
  exclusive.commit();
  EXPECT_EQ(plain.try_commit(), SQLIO_OK);
  Statement read = holder.prepare("SELECT a FROM t");
  EXPECT_TRUE(read.step());
}

TEST(CxxFacadeTest, ConnectionSettings) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection w(path);
  w.exec("CREATE TABLE t(a)");
  Connection r(path, SQLIO_OPEN_READONLY);
  EXPECT_TRUE(r.readonly());
  EXPECT_FALSE(w.readonly());
  EXPECT_EQ(error_of([&] { r.exec("INSERT INTO t VALUES (1)"); }).code(), SQLIO_READONLY);
  w.busy_timeout(std::chrono::milliseconds(10));
  Connection holder(path);
  Transaction exclusive(holder, TransactionMode::kImmediate);
  EXPECT_EQ(error_of([&] { Transaction t(w, TransactionMode::kImmediate); }).code(), SQLIO_BUSY);
  exclusive.commit();
  EXPECT_EQ(w.limit(SQLIO_LIMIT_COLUMN, 100), 2000);
  EXPECT_EQ(w.limit(SQLIO_LIMIT_COLUMN), 100);
  Statement s = w.prepare("SELECT a FROM t");
  w.interrupt();
  EXPECT_TRUE(w.is_interrupted());
  EXPECT_FALSE(s.step());
  EXPECT_FALSE(w.is_interrupted());
  EXPECT_NE(w.handle(), nullptr);
  EXPECT_NE(s.handle(), nullptr);
}

TEST(CxxFacadeTest, TwoThreadsWithTheirOwnConnections) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection setup(path);
  setup.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, n); INSERT INTO t VALUES (1, 0)");
  std::vector<std::thread> threads;
  std::atomic<int> failures{0};
  for (int i = 0; i < 2; ++i) {
    threads.emplace_back([&] {
      try {
        Connection c(path);
        Statement increment = c.prepare("UPDATE t SET n = n + 1 WHERE id = 1");
        for (int k = 0; k < 25; ++k) {
          int rc = SQLIO_BUSY;
          while ((rc & 0xff) == SQLIO_BUSY) {
            rc = increment.try_step();
            increment.reset();
          }
          if (rc != SQLIO_DONE) failures.fetch_add(1);
        }
      } catch (const Error&) {
        failures.fetch_add(1);
      }
    });
  }
  for (std::thread& t : threads) t.join();
  EXPECT_EQ(failures.load(), 0);
  Statement read = setup.prepare("SELECT n FROM t");
  ASSERT_TRUE(read.step());
  EXPECT_EQ(read.column_int64(0), 50);
}

}  // namespace
