// The C ABI (FR-API-01; ADR-0010, ADR-0008; roadmap M4-10):
// - one scenario of API calls run on SQLite 3.55.0 and on sqlio, with
//   the same return values, error codes and column values;
// - every row of ADR-0008's result-code table provoked through the ABI,
//   checking errcode and extended_errcode;
// - connections: shared engines, read-only connections, private
//   in-memory databases, URIs, close and close_v2, bound values;
// - threads: two connections writing at once, a second thread refused
//   with MISUSE, interrupt from another thread.

#include "sqlio/sqlio.h"
#include "sqlio/sqlio.hpp"

#include "capi/testing.h"
#include "core/test_points.h"
#include "sqlio/version.h"
#include "support/sqlite_oracle.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sqlio {
namespace {

using test_support::TempDir;

constexpr int kRwc = SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE;

// --- One scenario on both libraries ---------------------------------------------------

int destructor_calls = 0;
void count_destructor(void*) { ++destructor_calls; }

struct Theirs {
  using Db = sqlite3;
  using Stmt = sqlite3_stmt;
  static int open(const char* name, Db** db, int flags, const char* vfs = nullptr) {
    return sqlite3_open_v2(name, db, flags, vfs);
  }
  static int close(Db* db) { return sqlite3_close(db); }
  static int close_v2(Db* db) { return sqlite3_close_v2(db); }
  static int prepare(Db* db, const char* sql, int n, Stmt** s, const char** tail) {
    return sqlite3_prepare_v2(db, sql, n, s, tail);
  }
  static int step(Stmt* s) { return sqlite3_step(s); }
  static int reset(Stmt* s) { return sqlite3_reset(s); }
  static int finalize(Stmt* s) { return sqlite3_finalize(s); }
  static int readonly(Stmt* s) { return sqlite3_stmt_readonly(s); }
  static int bind_int64(Stmt* s, int i, std::int64_t v) { return sqlite3_bind_int64(s, i, v); }
  static int bind_null(Stmt* s, int i) { return sqlite3_bind_null(s, i); }
  static int bind_double(Stmt* s, int i, double v) { return sqlite3_bind_double(s, i, v); }
  static int bind_text(Stmt* s, int i, const char* v, int n, void (*d)(void*)) {
    return sqlite3_bind_text(s, i, v, n, d);
  }
  static int bind_blob(Stmt* s, int i, const void* v, int n, void (*d)(void*)) {
    return sqlite3_bind_blob(s, i, v, n, d);
  }
  static int parameter_count(Stmt* s) { return sqlite3_bind_parameter_count(s); }
  static int clear_bindings(Stmt* s) { return sqlite3_clear_bindings(s); }
  static int column_count(Stmt* s) { return sqlite3_column_count(s); }
  static const char* column_name(Stmt* s, int c) { return sqlite3_column_name(s, c); }
  static int column_type(Stmt* s, int c) { return sqlite3_column_type(s, c); }
  static std::int64_t column_int64(Stmt* s, int c) { return sqlite3_column_int64(s, c); }
  static double column_double(Stmt* s, int c) { return sqlite3_column_double(s, c); }
  static const unsigned char* column_text(Stmt* s, int c) { return sqlite3_column_text(s, c); }
  static const void* column_blob(Stmt* s, int c) { return sqlite3_column_blob(s, c); }
  static int column_bytes(Stmt* s, int c) { return sqlite3_column_bytes(s, c); }
  static std::int64_t changes(Db* db) { return sqlite3_changes64(db); }
  static std::int64_t total_changes(Db* db) { return sqlite3_total_changes64(db); }
  static std::int64_t last_rowid(Db* db) { return sqlite3_last_insert_rowid(db); }
  static int autocommit(Db* db) { return sqlite3_get_autocommit(db); }
  static int limit(Db* db, int id, int v) { return sqlite3_limit(db, id, v); }
  static int extended_result_codes(Db* db, int on) { return sqlite3_extended_result_codes(db, on); }
  static int errcode(Db* db) { return sqlite3_errcode(db); }
  static int extended_errcode(Db* db) { return sqlite3_extended_errcode(db); }
  static int db_readonly(Db* db, const char* name) { return sqlite3_db_readonly(db, name); }
  static int txn_state(Db* db, const char* name) { return sqlite3_txn_state(db, name); }
};

struct Ours {
  using Db = sqlio_db;
  using Stmt = sqlio_stmt;
  static int open(const char* name, Db** db, int flags, const char* vfs = nullptr) {
    return sqlio_open_v2(name, db, flags, vfs);
  }
  static int close(Db* db) { return sqlio_close(db); }
  static int close_v2(Db* db) { return sqlio_close_v2(db); }
  static int prepare(Db* db, const char* sql, int n, Stmt** s, const char** tail) {
    return sqlio_prepare_v2(db, sql, n, s, tail);
  }
  static int step(Stmt* s) { return sqlio_step(s); }
  static int reset(Stmt* s) { return sqlio_reset(s); }
  static int finalize(Stmt* s) { return sqlio_finalize(s); }
  static int readonly(Stmt* s) { return sqlio_stmt_readonly(s); }
  static int bind_int64(Stmt* s, int i, std::int64_t v) { return sqlio_bind_int64(s, i, v); }
  static int bind_null(Stmt* s, int i) { return sqlio_bind_null(s, i); }
  static int bind_double(Stmt* s, int i, double v) { return sqlio_bind_double(s, i, v); }
  static int bind_text(Stmt* s, int i, const char* v, int n, void (*d)(void*)) {
    return sqlio_bind_text(s, i, v, n, d);
  }
  static int bind_blob(Stmt* s, int i, const void* v, int n, void (*d)(void*)) {
    return sqlio_bind_blob(s, i, v, n, d);
  }
  static int parameter_count(Stmt* s) { return sqlio_bind_parameter_count(s); }
  static int clear_bindings(Stmt* s) { return sqlio_clear_bindings(s); }
  static int column_count(Stmt* s) { return sqlio_column_count(s); }
  static const char* column_name(Stmt* s, int c) { return sqlio_column_name(s, c); }
  static int column_type(Stmt* s, int c) { return sqlio_column_type(s, c); }
  static std::int64_t column_int64(Stmt* s, int c) { return sqlio_column_int64(s, c); }
  static double column_double(Stmt* s, int c) { return sqlio_column_double(s, c); }
  static const unsigned char* column_text(Stmt* s, int c) { return sqlio_column_text(s, c); }
  static const void* column_blob(Stmt* s, int c) { return sqlio_column_blob(s, c); }
  static int column_bytes(Stmt* s, int c) { return sqlio_column_bytes(s, c); }
  static std::int64_t changes(Db* db) { return sqlio_changes64(db); }
  static std::int64_t total_changes(Db* db) { return sqlio_total_changes64(db); }
  static std::int64_t last_rowid(Db* db) { return sqlio_last_insert_rowid(db); }
  static int autocommit(Db* db) { return sqlio_get_autocommit(db); }
  static int limit(Db* db, int id, int v) { return sqlio_limit(db, id, v); }
  static int extended_result_codes(Db* db, int on) { return sqlio_extended_result_codes(db, on); }
  static int errcode(Db* db) { return sqlio_errcode(db); }
  static int extended_errcode(Db* db) { return sqlio_extended_errcode(db); }
  static int db_readonly(Db* db, const char* name) { return sqlio_db_readonly(db, name); }
  static int txn_state(Db* db, const char* name) { return sqlio_txn_state(db, name); }
};

class Log {
 public:
  template <typename T>
  void operator()(const std::string& what, T value) {
    lines_.push_back(what + " = " + std::to_string(value));
  }
  void text(const std::string& what, const unsigned char* value) {
    lines_.push_back(what + " = " + (value == nullptr ? "NULL" : "'" + std::string(reinterpret_cast<const char*>(value)) + "'"));
  }
  const std::vector<std::string>& lines() const { return lines_; }

 private:
  std::vector<std::string> lines_;
};

template <typename Api>
std::vector<std::string> scenario(const std::string& dir) {
  using Db = typename Api::Db;
  using Stmt = typename Api::Stmt;
  Log log;
  Db* db = nullptr;
  Stmt* s = nullptr;
  const char* tail = nullptr;
  log("open", Api::open(":memory:", &db, kRwc));
  log("db_readonly", Api::db_readonly(db, "main"));
  log("db_readonly other", Api::db_readonly(db, "nope"));
  log("txn_state", Api::txn_state(db, "MAIN"));
  log("txn_state other", Api::txn_state(db, "nope"));
  log("create", Api::prepare(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT)", -1, &s, nullptr));
  log("create readonly", Api::readonly(s));
  log("create step", Api::step(s));
  log("errcode after DONE", Api::errcode(db));
  log("create finalize", Api::finalize(s));

  // Binding, halted statements, a constraint, reset and finalize.
  log("insert", Api::prepare(db, "INSERT INTO t VALUES (?1, ?2)", -1, &s, nullptr));
  log("parameters", Api::parameter_count(s));
  log("bind 0", Api::bind_int64(s, 0, 1));
  log("errcode", Api::errcode(db));
  log("bind 3", Api::bind_int64(s, 3, 1));
  log("bind 1", Api::bind_int64(s, 1, 1));
  log("bind 2", Api::bind_text(s, 2, "a", -1, SQLIO_TRANSIENT));
  log("step", Api::step(s));
  log("changes", Api::changes(db));
  log("last rowid", Api::last_rowid(db));
  log("bind halted", Api::bind_int64(s, 1, 2));
  log("errcode", Api::errcode(db));
  log("reset", Api::reset(s));
  log("step duplicate", Api::step(s));
  log("errcode", Api::errcode(db));
  log("extended", Api::extended_errcode(db));
  log("changes after failure", Api::changes(db));
  log("total changes", Api::total_changes(db));
  log("reset after failure", Api::reset(s));
  log("errcode after reset", Api::extended_errcode(db));
  log("reset again", Api::reset(s));
  log("clear", Api::clear_bindings(s));
  log("bind null", Api::bind_null(s, 2));
  log("bind 1 again", Api::bind_int64(s, 1, 2));
  log("step null", Api::step(s));
  log("rebind double", Api::reset(s));
  log("bind double", Api::bind_double(s, 1, 3.0));
  log("bind blob", Api::bind_blob(s, 2, "", 0, SQLIO_STATIC));
  log("step double rowid", Api::step(s));
  log("finalize", Api::finalize(s));

  // Columns.
  log("select", Api::prepare(db, "SELECT id, v, 1.5, x'', NULL FROM t ORDER BY id", -1, &s, nullptr));
  log("columns", Api::column_count(s));
  log.text("name 1", reinterpret_cast<const unsigned char*>(Api::column_name(s, 1)));
  log.text("name 9", reinterpret_cast<const unsigned char*>(Api::column_name(s, 9)));
  log("type before step", Api::column_type(s, 0));
  log("errcode", Api::errcode(db));
  log("step row", Api::step(s));
  log("errcode after ROW", Api::errcode(db));
  for (int c = 0; c < 5; ++c) log("type " + std::to_string(c), Api::column_type(s, c));
  log.text("text 0", Api::column_text(s, 0));
  log("bytes 0", Api::column_bytes(s, 0));
  log.text("text 1", Api::column_text(s, 1));
  log("int64 of text", Api::column_int64(s, 1));
  log("double of integer", Api::column_double(s, 0));
  log.text("text 2", Api::column_text(s, 2));
  log("blob 3 is null", Api::column_blob(s, 3) == nullptr ? 1 : 0);
  log("bytes 3", Api::column_bytes(s, 3));
  log.text("text 4", Api::column_text(s, 4));
  log("type 9", Api::column_type(s, 9));
  log("errcode", Api::errcode(db));
  log("step row 2", Api::step(s));
  log("type 1 null", Api::column_type(s, 1));
  log("step row 3", Api::step(s));
  log("text 1 empty blob", Api::column_bytes(s, 1));
  log("step done", Api::step(s));
  log("type after done", Api::column_type(s, 0));
  log("errcode", Api::errcode(db));
  log("readonly", Api::readonly(s));
  log("finalize", Api::finalize(s));
  log("readonly null", Api::readonly(nullptr));

  // Prepare: errors, empty texts, lengths and tails.
  s = reinterpret_cast<Stmt*>(&log);
  log("syntax error", Api::prepare(db, "SELEC 1", -1, &s, nullptr));
  log("stmt null", s == nullptr ? 1 : 0);
  log("errcode", Api::errcode(db));
  s = reinterpret_cast<Stmt*>(&log);
  log("empty", Api::prepare(db, "  ; -- x\n ;", -1, &s, &tail));
  log("stmt null", s == nullptr ? 1 : 0);
  const char* two = "SELECT 1; SELECT 2";
  log("two", Api::prepare(db, two, -1, &s, &tail));
  log("tail", tail - two);
  log("finalize", Api::finalize(s));
  log("nbyte", Api::prepare(db, two, 8, &s, &tail));
  log("tail", tail - two);
  log("finalize", Api::finalize(s));
  const char* one = "SELECT 1";
  log("nbyte past the end", Api::prepare(db, one, 100, &s, &tail));
  log("tail", tail - one);
  log("finalize", Api::finalize(s));
  log("nan", Api::prepare(db, "SELECT ?1", -1, &s, nullptr));
  log("bind nan", Api::bind_double(s, 1, std::nan("")));
  log("step nan", Api::step(s));
  log("nan is null", Api::column_type(s, 0));
  log("finalize", Api::finalize(s));
  log("finalize null", Api::finalize(nullptr));
  log("reset null", Api::reset(nullptr));

  // Transactions.
  log("autocommit", Api::autocommit(db));
  log("begin", Api::prepare(db, "BEGIN", -1, &s, nullptr));
  log("begin step", Api::step(s));
  log("begin finalize", Api::finalize(s));
  log("autocommit in transaction", Api::autocommit(db));
  log("commit", Api::prepare(db, "COMMIT", -1, &s, nullptr));
  log("commit step", Api::step(s));
  log("commit again", Api::step(s));
  log("errcode", Api::errcode(db));
  log("commit finalize", Api::finalize(s));
  log("errcode after finalize", Api::errcode(db));

  // Limits and extended codes.
  Api::limit(db, SQLIO_LIMIT_LENGTH, 5);  // the defaults differ (core/limits.h)
  log("min length", Api::limit(db, SQLIO_LIMIT_LENGTH, -1));
  log("bad limit", Api::limit(db, 99, 1));
  Api::limit(db, SQLIO_LIMIT_COLUMN, 100000);
  log("hard limit", Api::limit(db, SQLIO_LIMIT_COLUMN, -1));
  log("insert", Api::prepare(db, "INSERT INTO t VALUES (?1, ?2)", -1, &s, nullptr));
  destructor_calls = 0;
  static char long_text[] = "0123456789012345678901234567890123456789";
  log("too big", Api::bind_text(s, 2, long_text, -1, count_destructor));
  log("destructor", destructor_calls);
  log("errcode", Api::errcode(db));
  log("bad index", Api::bind_text(s, 7, long_text, 3, count_destructor));
  log("destructor", destructor_calls);
  log("bad index too big", Api::bind_text(s, 7, long_text, -1, SQLIO_STATIC));
  log("reset unstepped", Api::reset(s));
  log("errcode kept by reset", Api::errcode(db));
  log("extended on", Api::extended_result_codes(db, 1));
  log("bind 1", Api::bind_int64(s, 1, 1));
  log("bind 2 before too big", Api::bind_text(s, 2, "kept", -1, SQLIO_STATIC));
  log("too big again", Api::bind_text(s, 2, long_text, -1, SQLIO_STATIC));
  log("step duplicate extended", Api::step(s));
  log("errcode extended", Api::errcode(db));
  log("finalize extended", Api::finalize(s));
  log("unstepped", Api::prepare(db, "SELECT ?1", -1, &s, nullptr));
  log("bind range", Api::bind_int64(s, 5, 1));
  log("finalize unstepped", Api::finalize(s));
  log("errcode kept by finalize", Api::errcode(db));
  log("big while running", Api::prepare(db, "SELECT ?1", -1, &s, nullptr));
  log("step", Api::step(s));
  log("too big while running", Api::bind_text(s, 1, long_text, -1, SQLIO_STATIC));
  log("finalize", Api::finalize(s));
  Api::limit(db, SQLIO_LIMIT_SQL_LENGTH, 10);
  log("sql length", Api::prepare(db, "SELECT 1 + 2 + 3", -1, &s, nullptr));
  Api::limit(db, SQLIO_LIMIT_SQL_LENGTH, 1000);
  log("sql length ok", Api::prepare(db, "SELECT 1", -1, &s, nullptr));
  log("finalize", Api::finalize(s));
  Api::limit(db, SQLIO_LIMIT_EXPR_DEPTH, 3);
  log("depth", Api::prepare(db, "SELECT 1+1+1+1+1", -1, &s, nullptr));
  Api::limit(db, SQLIO_LIMIT_EXPR_DEPTH, 0);  // every expression is too deep (sqlite3ExprCheckHeight)
  log("depth 0", Api::prepare(db, "SELECT 1", -1, &s, nullptr));
  Api::limit(db, SQLIO_LIMIT_EXPR_DEPTH, 1000);
  Api::limit(db, SQLIO_LIMIT_VARIABLE_NUMBER, 2);
  log("variables", Api::prepare(db, "SELECT ?3", -1, &s, nullptr));

  // close with a statement alive, then close_v2.
  log("live", Api::prepare(db, "SELECT 1", -1, &s, nullptr));
  log("close busy", Api::close(db));
  log("errcode", Api::errcode(db));
  log("close_v2", Api::close_v2(db));
  log("step after close_v2", Api::step(s));
  log("finalize closes", Api::finalize(s));

  // Opens that fail.
  db = reinterpret_cast<Db*>(&log);
  log("bad flags and a vfs", Api::open(":memory:", &db, 0, "nope"));
  log("close failed", Api::close(db));
  log("bad flags", Api::open(":memory:", &db, 0));
  log("handle", db != nullptr ? 1 : 0);
  log("errcode", Api::errcode(db));
  log("close failed", Api::close(db));
  const std::string missing = dir + "/missing.db";
  log("missing", Api::open(missing.c_str(), &db, SQLIO_OPEN_READWRITE));
  log("errcode", Api::errcode(db));
  log("close failed", Api::close(db));
  const std::string perm = "file:" + dir + "/x.db?mode=rwc";
  log("perm", Api::open(perm.c_str(), &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_URI));
  log("close failed", Api::close(db));
  // In the temporary directory, so that nothing is created elsewhere if an
  // open wrongly succeeds.
  log("authority", Api::open(("file://host/" + dir + "/x.db").c_str(), &db, kRwc | SQLIO_OPEN_URI));
  log("close failed", Api::close(db));
  log("mode", Api::open(("file:" + dir + "/x.db?mode=x").c_str(), &db, kRwc | SQLIO_OPEN_URI));
  log("close failed", Api::close(db));
  log("vfs", Api::open(("file:" + dir + "/x.db?vfs=nope").c_str(), &db, kRwc | SQLIO_OPEN_URI));
  log("close failed", Api::close(db));
  log("close null", Api::close(nullptr));
  return log.lines();
}

TEST(CApiTest, ScenarioMatchesSqlite) {
  TempDir dir;
  const std::vector<std::string> theirs = scenario<Theirs>(dir.path().string());
  const std::vector<std::string> ours = scenario<Ours>(dir.path().string());
  ASSERT_EQ(theirs.size(), ours.size());
  for (std::size_t i = 0; i < theirs.size(); ++i) EXPECT_EQ(ours[i], theirs[i]) << "call " << i;
}

// FR-API-01, NFR-SEC-02: compare both the preparation and execution of
// DDL and VALUES. Check the effects of a refused statement as well.
template <typename Api>
std::vector<std::string> column_limit_scenario() {
  typename Api::Db* db = nullptr;
  Log log;
  log("open", Api::open(":memory:", &db, kRwc));
  const auto run = [&](const char* sql) {
    typename Api::Stmt* s = nullptr;
    const int rc = Api::prepare(db, sql, -1, &s, nullptr);
    log(sql, rc);
    if (rc != SQLIO_OK) return;
    int step;
    while ((step = Api::step(s)) == SQLIO_ROW) log("value", Api::column_int64(s, 0));
    log("step", step);
    Api::finalize(s);
  };
  run("CREATE TABLE t(a,b)");
  Api::limit(db, SQLIO_LIMIT_COLUMN, 1);
  run("CREATE TABLE q(a,b)");
  run("CREATE TABLE IF NOT EXISTS t(x,y)");
  run("INSERT INTO t VALUES(1,2)");
  run("INSERT INTO t VALUES(3,4),(5,6)");
  run("INSERT INTO t(a) VALUES(7),(8)");
  run("SELECT a FROM t ORDER BY a");
  Api::limit(db, SQLIO_LIMIT_COLUMN, 4);
  run("CREATE TABLE short_table(x)");  // SQLite updates five sqlite_schema columns
  Api::limit(db, SQLIO_LIMIT_COLUMN, 5);
  run("CREATE TABLE five(a,b,c,d,e)");
  run("CREATE TABLE six(a,b,c,d,e,f)");
  run("CREATE TABLE q(a,b)");  // the first CREATE must have left no table
  typename Api::Stmt* pending = nullptr;
  log("prepare DROP", Api::prepare(db, "DROP TABLE five", -1, &pending, nullptr));
  Api::limit(db, SQLIO_LIMIT_COLUMN, 0);
  if (pending != nullptr) {
    log("step prepared DROP", Api::step(pending));
    Api::finalize(pending);
  }
  run("DROP TABLE IF EXISTS missing");
  run("DROP TABLE q");
  Api::limit(db, SQLIO_LIMIT_COLUMN, 2);
  run("DROP TABLE q");
  run("INSERT INTO t VALUES(9,10),(11,12)");
  log("close", Api::close(db));
  return log.lines();
}

TEST(CApiTest, ColumnLimitMatchesSqlite) {
  EXPECT_EQ(column_limit_scenario<Ours>(), column_limit_scenario<Theirs>());
}

// SQLITE_LIMIT_LENGTH during execution (NFR-SEC-02, spec §3.1): every TEXT
// or BLOB a statement makes or reads, and every row it writes, as SQLite's
// VDBE checks them (OP_String8, OP_Concat, function results, OP_Column,
// OP_MakeRecord). Each statement's code and first value, on both libraries.
template <class Api>
std::vector<std::string> length_scenario(const std::string& dir, const char* file) {
  std::vector<std::string> out;
  typename Api::Db* db = nullptr;
  const std::string path = dir + "/" + file;
  Api::open(path.c_str(), &db, kRwc);
  const auto run = [&](const std::string& sql) {
    typename Api::Stmt* st = nullptr;
    const int prepared = Api::prepare(db, sql.c_str(), -1, &st, nullptr);
    int rc = prepared;
    std::string first;
    if (prepared == SQLIO_OK) {
      rc = Api::step(st);
      if (rc == SQLIO_ROW) {
        const unsigned char* text = Api::column_text(st, 0);
        first = text != nullptr ? reinterpret_cast<const char*>(text) : "NULL";
        while ((rc = Api::step(st)) == SQLIO_ROW) {
        }
      }
      rc = Api::finalize(st);
    }
    out.push_back(sql.substr(0, 60) + " -> prepare " + std::to_string(prepared) + ", " + std::to_string(rc) + " " +
                  first);
  };
  // Values on overflow pages, written before the limit is lowered.
  std::string hex5000;
  for (int i = 0; i < 5000; ++i) hex5000 += "62";
  run("CREATE TABLE big(id INTEGER PRIMARY KEY, b, c)");
  run("INSERT INTO big VALUES (1, x'" + hex5000 + "', '" + std::string(5000, 'c') + "')");

  Api::limit(db, SQLIO_LIMIT_LENGTH, 200);
  const std::string s120(120, 'a');
  const std::string s201(201, 'b');
  const std::string hex120 = [] {
    std::string h;
    for (int i = 0; i < 120; ++i) h += "61";
    return h;
  }();
  std::string sum = "1";
  for (int i = 0; i < 100; ++i) sum += "+1";
  // Aliases keep the column names short: a longer name is TOOBIG itself.
  const std::vector<std::string> statements = {
      "SELECT '" + s120 + "' AS v",
      "SELECT '" + s201 + "' AS v",
      "SELECT length('" + s201 + "') AS v",
      "SELECT length('" + s201 + "') + abs(-9223372036854775807 - 1) AS v",  // TOOBIG comes first
      "SELECT '" + s120 + "' || '" + s120 + "' AS v",
      "SELECT length('" + s120 + "' || 'cc') AS v",
      "SELECT upper('" + s120 + "') || lower('" + s120 + "') AS v",
      "SELECT length(x'" + hex120 + hex120 + "') AS v",  // a blob literal over the limit is NULL
      "SELECT CAST(x'" + hex120 + "' AS TEXT) AS v",
      "SELECT CAST(x'" + hex120 + "' || x'" + hex120 + "' AS TEXT) AS v",
      "SELECT coalesce(NULL, '" + s120 + "' || '" + s120 + "') AS v",
      "SELECT CASE WHEN 1 THEN 'x' ELSE '" + s120 + "' || '" + s120 + "' END AS v",
      "SELECT " + sum,  // its column name is 201 bytes
      // Content SQLite does not load from overflow pages: no limit.
      "SELECT typeof(b) AS v FROM big",
      "SELECT length(b) AS v FROM big",
      "SELECT id AS v FROM big WHERE b IS NOT NULL",
      "SELECT id AS v FROM big WHERE c ISNULL",
      "SELECT length(c) AS v FROM big",
      "SELECT b IS NULL AS v FROM big",
      "SELECT typeof(b || '') AS v FROM big",
      // CREATE TABLE: its nested UPDATE text is 3 * name + 118 bytes here.
      "CREATE TABLE " + std::string(27, 'n') + "(a)",
      "CREATE TABLE " + std::string(28, 'm') + "(a)",
      "CREATE TABLE IF NOT EXISTS " + std::string(27, 'n') + "(a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p)",
      "CREATE TABLE t(a)",
      "INSERT INTO t VALUES ('" + std::string(100, 'c') + "')",
      "INSERT INTO t VALUES ('" + std::string(197, 'd') + "')",  // a record of 200 bytes
      "INSERT INTO t VALUES ('" + std::string(198, 'd') + "')",  // of 201
      "INSERT INTO t VALUES (length('" + s201 + "'))",
      "SELECT typeof(a) AS v FROM t WHERE rowid = 2",
      "SELECT a || a AS v FROM t WHERE rowid = 1",
      "SELECT a || a || 'e' AS v FROM t WHERE rowid = 1",
      "SELECT a || 'x' AS v FROM t ORDER BY a",  // the sorter's record holds a and a || 'x'
      "SELECT a AS v FROM t ORDER BY a",
      "SELECT a AS v FROM t ORDER BY a LIMIT 5",  // with a LIMIT the record holds a sequence number too
      "SELECT 1 AS v WHERE 'x' IN ('a', 'b', '" + std::string(199, 'i') + "')",  // a lookup's record
      "SELECT 1 AS v WHERE 'x' IN ('a', '" + std::string(199, 'i') + "')",
      "UPDATE t SET a = a || a WHERE rowid = 1",
      "UPDATE t SET a = a || 'e' WHERE rowid = 1",
      "SELECT length(a) AS v FROM t ORDER BY rowid",
      "INSERT INTO t SELECT a || a FROM t",
      "SELECT rowid AS v FROM t ORDER BY rowid DESC",
      "CREATE TABLE u(id INTEGER PRIMARY KEY, v)",
      "INSERT INTO u VALUES (1, 'x')",
      "INSERT INTO u VALUES (1, '" + std::string(199, 'u') + "')",  // the rowid is taken first
      "INSERT INTO u VALUES (2, 'ok'), (3, '" + std::string(199, 'u') + "')",  // taken back whole
      "SELECT id AS v FROM u ORDER BY id DESC",
      "INSERT INTO u VALUES (5, '" + std::string(196, 'w') + "')",  // a record of 200 bytes (the id is NULL)
      "INSERT INTO u SELECT id + 10, v FROM u WHERE id = 5",  // the temporary row holds 15 too: 201
      "UPDATE u SET id = 1, v = v || 'w' WHERE id = 5",  // the rowid is taken: CONSTRAINT first
      "SELECT id AS v FROM u ORDER BY id DESC",
  };
  for (const std::string& sql : statements) run(sql);
  Api::close(db);
  return out;
}

TEST(CApiTest, LengthLimitHoldsInStatementsAsInSqlite) {
  TempDir dir;
  const std::vector<std::string> theirs = length_scenario<Theirs>(dir.path().string(), "theirs.db");
  const std::vector<std::string> ours = length_scenario<Ours>(dir.path().string(), "ours.db");
  ASSERT_EQ(theirs.size(), ours.size());
  for (std::size_t i = 0; i < theirs.size(); ++i) EXPECT_EQ(ours[i], theirs[i]) << "statement " << i;
  bool too_big = false;
  for (const std::string& line : theirs) too_big = too_big || line.find(", 18 ") != std::string::npos;
  EXPECT_TRUE(too_big) << "the scenario reaches SQLITE_TOOBIG";
}

// --- Helpers for sqlio only --------------------------------------------------------

class Connection {
 public:
  explicit Connection(const std::string& name, int flags = kRwc) {
    rc_ = sqlio_open_v2(name.c_str(), &db_, flags, nullptr);
  }
  ~Connection() {
    if (db_ != nullptr) sqlio_close_v2(db_);
  }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  int open_rc() const { return rc_; }
  sqlio_db* db() const { return db_; }

  // Runs every statement of `sql`; the first failing code, or OK.
  int exec(const char* sql) const {
    const char* rest = sql;
    while (*rest != '\0') {
      sqlio_stmt* s = nullptr;
      int rc = sqlio_prepare_v2(db_, rest, -1, &s, &rest);
      if (rc != SQLIO_OK) return rc;
      if (s == nullptr) break;
      while ((rc = sqlio_step(s)) == SQLIO_ROW) {
      }
      sqlio_finalize(s);
      if (rc != SQLIO_DONE) return rc;
    }
    return SQLIO_OK;
  }
  std::int64_t integer(const char* sql) const {
    sqlio_stmt* s = nullptr;
    if (sqlio_prepare_v2(db_, sql, -1, &s, nullptr) != SQLIO_OK) return -1;
    const std::int64_t v = sqlio_step(s) == SQLIO_ROW ? sqlio_column_int64(s, 0) : -1;
    sqlio_finalize(s);
    return v;
  }
  int errcode() const { return sqlio_errcode(db_); }
  int extended() const { return sqlio_extended_errcode(db_); }

 private:
  sqlio_db* db_ = nullptr;
  int rc_ = SQLIO_ERROR;
};

// FR-API-01: a table cursor holds a read transaction until done, reset
// or finalized. A constant SELECT alone has no database to read.
TEST(CApiTest, TransactionStateIncludesActiveTableReads) {
  cxx::Connection db(":memory:");
  db.exec("CREATE TABLE t(a); INSERT INTO t VALUES (2),(1)");
  auto constant = db.prepare("SELECT 1");
  auto first = db.prepare("SELECT a FROM t");
  auto second = db.prepare("SELECT a FROM t ORDER BY a LIMIT 1");
  ASSERT_TRUE(constant.step());
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_NONE);
  ASSERT_TRUE(first.step());
  EXPECT_TRUE(db.autocommit());
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_READ);
  ASSERT_TRUE(second.step());
  first.reset();
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_READ);
  EXPECT_FALSE(second.step());
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_NONE);
  db.exec("BEGIN IMMEDIATE");
  ASSERT_TRUE(first.step());
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_WRITE);
  db.exec("COMMIT");
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_READ);
  first = cxx::Statement();
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_NONE);
  db.exec("BEGIN");
  ASSERT_TRUE(second.step());
  db.exec("ROLLBACK");
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_READ);
  second.reset();
  EXPECT_EQ(db.txn_state(), SQLIO_TXN_NONE);
}

// A ":memory:" database keeps nothing for a crash (roadmap M5-3b): its
// MemoryVfs does not track durability, so a commit does not copy the whole
// WAL aside (which made each autocommit INSERT cost hundreds of
// microseconds, growing with the WAL). A file's connection has none.
TEST(CApiTest, InMemoryDatabasesDoNotTrackDurability) {
  Connection memory(":memory:");
  ASSERT_EQ(memory.open_rc(), SQLIO_OK);
  const MemoryVfs* vfs = capi::memory_vfs_of(memory.db());
  ASSERT_NE(vfs, nullptr);
  EXPECT_EQ(vfs->durability(), MemoryDurability::kNone);
  ASSERT_EQ(memory.exec("CREATE TABLE t(a)"), SQLIO_OK);
  for (int i = 0; i < 50; ++i) ASSERT_EQ(memory.exec("INSERT INTO t VALUES (1)"), SQLIO_OK);
  EXPECT_EQ(sqlio_total_changes64(memory.db()), 50);
  TempDir dir;
  Connection file((dir.path() / "t.db").string());
  ASSERT_EQ(file.open_rc(), SQLIO_OK);
  EXPECT_EQ(capi::memory_vfs_of(file.db()), nullptr);
}

#define EXPECT_CODES(connection, primary, extended_code)       \
  do {                                                         \
    EXPECT_EQ((connection).errcode(), (primary));              \
    EXPECT_EQ((connection).extended(), (extended_code));       \
  } while (false)

// --- ADR-0008's result-code table, row by row -----------------------------------------

TEST(CApiCodeTableTest, ConflictIsBusySnapshot) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  ASSERT_EQ(a.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, v); INSERT INTO t VALUES (1, 0)"), SQLIO_OK);
  ASSERT_EQ(a.exec("BEGIN; UPDATE t SET v = 1 WHERE id = 1"), SQLIO_OK);
  ASSERT_EQ(b.exec("BEGIN; UPDATE t SET v = 2 WHERE id = 1"), SQLIO_OK);
  ASSERT_EQ(a.exec("COMMIT"), SQLIO_OK);
  EXPECT_EQ(b.exec("COMMIT"), SQLIO_BUSY);
  EXPECT_CODES(b, SQLIO_BUSY, SQLIO_BUSY_SNAPSHOT);
  EXPECT_EQ(sqlio_get_autocommit(b.db()), 1) << "rolled back";
  EXPECT_EQ(b.integer("SELECT v FROM t"), 1);
}

TEST(CApiCodeTableTest, BusyTimeoutIsBusy) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  ASSERT_EQ(a.exec("BEGIN IMMEDIATE"), SQLIO_OK);
  ASSERT_EQ(sqlio_busy_timeout(b.db(), 20), SQLIO_OK);
  EXPECT_EQ(b.exec("BEGIN IMMEDIATE"), SQLIO_BUSY);
  EXPECT_CODES(b, SQLIO_BUSY, SQLIO_BUSY);
  ASSERT_EQ(a.exec("COMMIT"), SQLIO_OK);
  EXPECT_EQ(b.exec("BEGIN IMMEDIATE; COMMIT"), SQLIO_OK);
}

// A table dropped after a transaction's snapshot (spec §9).
TEST(CApiCodeTableTest, SnapshotTooOldIsAbort) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  ASSERT_EQ(a.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1)"), SQLIO_OK);
  ASSERT_EQ(a.exec("BEGIN"), SQLIO_OK);
  ASSERT_EQ(b.exec("DROP TABLE t"), SQLIO_OK);
  EXPECT_EQ(a.exec("SELECT * FROM t"), SQLIO_ABORT);
  EXPECT_CODES(a, SQLIO_ABORT, SQLIO_ABORT);
}

TEST(CApiCodeTableTest, ConstraintsArePrimaryKeyAndRowid) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); CREATE TABLE r(a); INSERT INTO t VALUES (1);"
                   "INSERT INTO r(rowid, a) VALUES (1, 1)"),
            SQLIO_OK);
  EXPECT_EQ(c.exec("INSERT INTO t VALUES (1)"), SQLIO_CONSTRAINT);
  EXPECT_CODES(c, SQLIO_CONSTRAINT, SQLIO_CONSTRAINT_PRIMARYKEY);
  EXPECT_EQ(c.exec("INSERT INTO r(rowid, a) VALUES (1, 2)"), SQLIO_CONSTRAINT);
  EXPECT_CODES(c, SQLIO_CONSTRAINT, SQLIO_CONSTRAINT_ROWID);
}

TEST(CApiCodeTableTest, MismatchErrorAndUnsupported) {
  Connection c(":memory:");
  EXPECT_EQ(c.exec("SELECT 1 LIMIT 'x'"), SQLIO_MISMATCH);
  EXPECT_CODES(c, SQLIO_MISMATCH, SQLIO_MISMATCH);
  EXPECT_EQ(c.exec("SELEC 1"), SQLIO_ERROR);
  EXPECT_CODES(c, SQLIO_ERROR, SQLIO_ERROR);
  EXPECT_EQ(c.exec("CREATE VIEW v AS SELECT 1"), SQLIO_ERROR) << "outside the subset";
  EXPECT_CODES(c, SQLIO_ERROR, SQLIO_ERROR);
}

// AUTOINCREMENT: FULL as soon as the largest rowid is taken (OP_NewRowid
// with P3), as in SQLite.
TEST(CApiCodeTableTest, NoRowidLeftIsFull) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE f(id INTEGER PRIMARY KEY AUTOINCREMENT, a);"
                   "INSERT INTO f VALUES (9223372036854775807, 1)"),
            SQLIO_OK);
  EXPECT_EQ(c.exec("INSERT INTO f(a) VALUES (2)"), SQLIO_FULL);
  EXPECT_CODES(c, SQLIO_FULL, SQLIO_FULL);
}

// Without AUTOINCREMENT, a taken largest rowid makes SQLite try random
// positive rowids up to 2^62 (OP_NewRowid's useRandomRowid; M5-6), FULL only
// after 100 taken ones: inserts go on, each with a new rowid in that range.
TEST(CApiTest, ATakenLargestRowidGivesRandomRowids) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE f(a); INSERT INTO f(rowid, a) VALUES (9223372036854775807, 1)"), SQLIO_OK);
  const auto rows = [&c](const char* sql) {  // count() is outside the subset
    sqlio_stmt* s = nullptr;
    EXPECT_EQ(sqlio_prepare_v2(c.db(), sql, -1, &s, nullptr), SQLIO_OK);
    int n = 0;
    while (sqlio_step(s) == SQLIO_ROW) ++n;
    sqlio_finalize(s);
    return n;
  };
  for (int i = 0; i < 20; ++i) ASSERT_EQ(c.exec("INSERT INTO f(a) VALUES (2)"), SQLIO_OK);
  EXPECT_EQ(rows("SELECT rowid FROM f WHERE rowid BETWEEN 1 AND 4611686018427387904"), 20);
  EXPECT_EQ(rows("SELECT rowid FROM f"), 21);
  ASSERT_EQ(c.exec("BEGIN; INSERT INTO f(a) VALUES (3); INSERT INTO f(a) VALUES (4); COMMIT"), SQLIO_OK);
  EXPECT_EQ(rows("SELECT rowid FROM f"), 23);
}

TEST(CApiCodeTableTest, InterruptFromAnotherThread) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1), (2), (3)"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT a FROM t", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  std::thread other([&] { sqlio_interrupt(c.db()); });
  other.join();
  EXPECT_EQ(sqlio_is_interrupted(c.db()), 1);
  EXPECT_EQ(sqlio_step(s), SQLIO_INTERRUPT);
  EXPECT_CODES(c, SQLIO_INTERRUPT, SQLIO_INTERRUPT);
  EXPECT_EQ(sqlio_finalize(s), SQLIO_INTERRUPT);
  EXPECT_EQ(c.exec("SELECT a FROM t"), SQLIO_OK) << "cleared when a statement starts";
}

// The transaction wrote before the SELECT began: after the ROLLBACK the rest
// of the SELECT is the snapshot's, none of the rolled-back inserts, updates
// or deletes, also with more rows than one buffered batch (M5-6).
TEST(CApiTest, ASelectAfterRollbackShowsNoneOfTheRolledBackWrites) {
  const std::string setup = [] {
    std::string sql = "CREATE TABLE t(v); BEGIN;";
    for (int i = 1; i <= 200; ++i) sql += "INSERT INTO t VALUES ('old" + std::to_string(i) + "');";
    return sql + "COMMIT; BEGIN; INSERT INTO t VALUES ('new'); UPDATE t SET v = 'changed' WHERE rowid = 3;"
                 "UPDATE t SET v = 'changed' WHERE rowid = 150; DELETE FROM t WHERE rowid = 2;"
                 "DELETE FROM t WHERE rowid = 120;";
  }();
  Connection c(":memory:");
  ASSERT_EQ(c.exec(setup.c_str()), SQLIO_OK);
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, setup.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
  sqlio_stmt* s = nullptr;
  sqlite3_stmt* theirs = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT rowid, v FROM t", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT rowid, v FROM t", -1, &theirs, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  ASSERT_EQ(sqlite3_step(theirs), SQLITE_ROW);
  ASSERT_EQ(c.exec("ROLLBACK"), SQLIO_OK);
  ASSERT_EQ(sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
  std::vector<std::string> ours;
  std::vector<std::string> expected;
  int rc = 0;
  while ((rc = sqlio_step(s)) == SQLIO_ROW) {
    ours.push_back(std::to_string(sqlio_column_int64(s, 0)) + "|" +
                   reinterpret_cast<const char*>(sqlio_column_text(s, 1)));
  }
  EXPECT_EQ(rc, SQLIO_DONE);
  while ((rc = sqlite3_step(theirs)) == SQLITE_ROW) {
    expected.push_back(std::to_string(sqlite3_column_int64(theirs, 0)) + "|" +
                       reinterpret_cast<const char*>(sqlite3_column_text(theirs, 1)));
  }
  EXPECT_EQ(rc, SQLITE_DONE);
  EXPECT_EQ(ours.size(), 199u);
  EXPECT_EQ(ours, expected);
  sqlite3_finalize(theirs);
  sqlite3_close(db);
  sqlio_finalize(s);
}

// An interrupted write; a SELECT still pending then fails with INTERRUPT
// too, the flag staying set while a statement runs, as in SQLite (M5-6).
TEST(CApiTest, AnInterruptedWriteAndAPendingSelect) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1), (2), (3); BEGIN; INSERT INTO t VALUES (4)"), SQLIO_OK);
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(a); INSERT INTO t VALUES (1), (2), (3); BEGIN; INSERT INTO t VALUES (4)",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  sqlio_stmt* s = nullptr;
  sqlite3_stmt* theirs = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT a FROM t", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT a FROM t", -1, &theirs, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  ASSERT_EQ(sqlite3_step(theirs), SQLITE_ROW);
  sqlio_interrupt(c.db());
  sqlite3_interrupt(db);
  EXPECT_EQ(c.exec("INSERT INTO t VALUES (5)"), sqlite3_exec(db, "INSERT INTO t VALUES (5)", nullptr, nullptr, nullptr));
  // (SQLite keeps the transaction when the interrupt comes before the write
  // starts, sqlio rolls it back: SQL spec §9.)
  EXPECT_EQ(sqlio_step(s), sqlite3_step(theirs));
  sqlite3_finalize(theirs);
  sqlite3_close(db);
  sqlio_finalize(s);
}

// The same with own inserts the committed rows do not bound, the ROLLBACK
// coming after every number of rows read, to the very end: SQLite re-seeks
// in the rolled-back tree, so none of the inserts ever comes (M5-6).
TEST(CApiTest, ASelectAfterRollbackShowsNoneOfTheRolledBackInserts) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"CREATE TABLE t(v)", "INSERT INTO t VALUES (1), (2), (3)"},  // an empty table
      {"CREATE TABLE t(v); INSERT INTO t(rowid, v) VALUES (1, 1), (2, 2), (3, 3)",
       "INSERT INTO t(rowid, v) VALUES (10, 10), (11, 11), (12, 12)"},  // after the last committed row
      {"CREATE TABLE t(v); INSERT INTO t(rowid, v) VALUES (1, 1), (100, 100), (101, 101)",
       "INSERT INTO t(rowid, v) VALUES (2, 2), (3, 3), (50, 50), (99, 99); DELETE FROM t WHERE rowid = 100"},  // a gap
  };
  for (const auto& one_case : cases) {
    const std::string& setup = one_case.first;  // not bindings: lambdas capture them only from C++20
    const std::string& writes = one_case.second;
    for (const char* order : {"", " ORDER BY rowid DESC"}) {
      for (int read = 1; read <= 7; ++read) {
        SCOPED_TRACE(writes + order + " after " + std::to_string(read) + " rows");
        const std::string select = std::string("SELECT rowid, v FROM t") + order;
        const auto run = [&](auto exec, auto prepare, auto step, auto column, auto finalize, int row_code) {
          std::vector<std::int64_t> rows;
          exec(setup);
          exec("BEGIN; " + writes);
          auto* s = prepare(select);
          int n = 0;
          while (n < read && step(s) == row_code) ++n;
          exec("ROLLBACK");
          while (step(s) == row_code) rows.push_back(column(s));
          finalize(s);
          return rows;
        };
        Connection c(":memory:");
        const std::vector<std::int64_t> ours = run(
            [&](const std::string& sql) { ASSERT_EQ(c.exec(sql.c_str()), SQLIO_OK) << sql; },
            [&](const std::string& sql) {
              sqlio_stmt* st = nullptr;
              EXPECT_EQ(sqlio_prepare_v2(c.db(), sql.c_str(), -1, &st, nullptr), SQLIO_OK);
              return st;
            },
            [](sqlio_stmt* st) { return sqlio_step(st); }, [](sqlio_stmt* st) { return sqlio_column_int64(st, 0); },
            [](sqlio_stmt* st) { sqlio_finalize(st); }, SQLIO_ROW);
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
        const std::vector<std::int64_t> theirs = run(
            [&](const std::string& sql) {
              ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK) << sql;
            },
            [&](const std::string& sql) {
              sqlite3_stmt* st = nullptr;
              EXPECT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr), SQLITE_OK);
              return st;
            },
            [](sqlite3_stmt* st) { return sqlite3_step(st); },
            [](sqlite3_stmt* st) { return sqlite3_column_int64(st, 0); },
            [](sqlite3_stmt* st) { sqlite3_finalize(st); }, SQLITE_ROW);
        sqlite3_close(db);
        EXPECT_EQ(ours, theirs);
      }
    }
  }
}

// A SELECT pending at a ROLLBACK: it reads on unless the transaction changed
// the schema, then ABORT_ROLLBACK, as SQLite's sqlite3RollbackAll (M5-6).
TEST(CApiCodeTableTest, ASelectWhoseTransactionRollsBackIsAbortRollback) {
  // DDL that finds nothing to do changes no schema, as in SQLite.
  for (const char* const work : {"INSERT INTO t VALUES (3)", "CREATE TABLE z(a)", "DROP TABLE y",
                                 "DROP TABLE IF EXISTS nosuch", "CREATE TABLE IF NOT EXISTS y(b)"}) {
    SCOPED_TRACE(work);
    const bool ddl = std::string(work) == "CREATE TABLE z(a)" || std::string(work) == "DROP TABLE y";
    Connection c(":memory:");
    ASSERT_EQ(c.exec("CREATE TABLE t(a); CREATE TABLE y(b); INSERT INTO t VALUES (1), (2)"), SQLIO_OK);
    ASSERT_EQ(c.exec("BEGIN"), SQLIO_OK);
    sqlio_stmt* s = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT a FROM t", -1, &s, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    ASSERT_EQ(c.exec(work), SQLIO_OK);
    ASSERT_EQ(c.exec("ROLLBACK"), SQLIO_OK);

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    sqlite3_extended_result_codes(db, 1);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(a); CREATE TABLE y(b); INSERT INTO t VALUES (1), (2); BEGIN", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    sqlite3_stmt* theirs = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT a FROM t", -1, &theirs, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(theirs), SQLITE_ROW);
    // SQLite refuses a DROP while a statement reads (SQLITE_LOCKED, OP_Destroy;
    // sqlio lets it run, SQL spec §9): its outcome is checked on sqlio alone.
    const bool compared = std::string(work) != "DROP TABLE y";
    if (compared) {
      ASSERT_EQ(sqlite3_exec(db, work, nullptr, nullptr, nullptr), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
    const int their_step = compared ? sqlite3_step(theirs) : SQLITE_ABORT_ROLLBACK;

    if (ddl) {
      EXPECT_EQ(sqlio_step(s), SQLIO_ABORT);
      EXPECT_CODES(c, SQLIO_ABORT, SQLIO_ABORT_ROLLBACK);
      EXPECT_STREQ(sqlio_errstr(sqlio_extended_errcode(c.db())), "abort due to ROLLBACK");
      EXPECT_EQ(their_step, SQLITE_ABORT_ROLLBACK);
    } else {
      ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
      EXPECT_EQ(sqlio_column_int64(s, 0), 2);
      EXPECT_EQ(sqlio_step(s), SQLIO_DONE) << "not the rolled-back row";
      ASSERT_EQ(their_step, SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int64(theirs, 0), 2);
      EXPECT_EQ(sqlite3_step(theirs), SQLITE_DONE);
    }
    sqlite3_finalize(theirs);
    sqlite3_close(db);
    sqlio_finalize(s);
  }
}

// I/O through a MemoryVfs with fault injection: a commit whose WAL write
// fails may or may not be durable (IOERR_FSYNC); the commits after it fail
// before writing anything (IOERR, the outcome known).
TEST(CApiCodeTableTest, IoErrorsAndUnknownOutcomes) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> engine = std::move(Database::open(vfs, "a.db", create)).value();
  sqlio_db* raw = nullptr;
  ASSERT_EQ(capi::open_over(*engine, SQLIO_OPEN_READWRITE, &raw), SQLIO_OK);
  struct Closer {
    sqlio_db* db;
    ~Closer() { sqlio_close(db); }
  } closer{raw};
  sqlio_stmt* s = nullptr;
  const auto run = [&](const char* sql) {
    if (sqlio_prepare_v2(raw, sql, -1, &s, nullptr) != SQLIO_OK) return -1;
    const int rc = sqlio_step(s);
    sqlio_finalize(s);
    return rc;
  };
  ASSERT_EQ(run("CREATE TABLE t(a)"), SQLIO_DONE);
  vfs.fail_operation(VfsOp::kWrite, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_EQ(run("INSERT INTO t VALUES (1)"), SQLIO_IOERR);
  EXPECT_EQ(sqlio_errcode(raw), SQLIO_IOERR);
  EXPECT_EQ(sqlio_extended_errcode(raw), SQLIO_IOERR_FSYNC);
  EXPECT_EQ(run("INSERT INTO t VALUES (2)"), SQLIO_IOERR);
  EXPECT_EQ(sqlio_extended_errcode(raw), SQLIO_IOERR);
}

TEST(CApiCodeTableTest, CorruptAndNotADatabase) {
  TempDir dir;
  const std::string corrupt = dir.file("corrupt.db");
  {
    test_support::OracleDb oracle(corrupt);
    oracle.exec("PRAGMA journal_mode=DELETE; CREATE TABLE t(a); INSERT INTO t VALUES (1)");
  }
  {
    // Page 2, the table's root, becomes garbage.
    std::fstream file(corrupt, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(4096);
    file << std::string(4096, '\x7f');
  }
  Connection c(corrupt);
  ASSERT_EQ(c.open_rc(), SQLIO_OK);
  EXPECT_EQ(c.exec("SELECT * FROM t"), SQLIO_CORRUPT);
  EXPECT_CODES(c, SQLIO_CORRUPT, SQLIO_CORRUPT);

  const std::string junk = dir.file("junk.db");
  {
    std::ofstream out(junk, std::ios::binary);
    out << std::string(4096, 'x');
  }
  // As SQLite, which opens lazily (M5-6): the open succeeds, every statement
  // reads the file again and fails with NOTADB.
  Connection j(junk);
  ASSERT_EQ(j.open_rc(), SQLIO_OK);
  EXPECT_EQ(sqlio_busy_timeout(j.db(), 100), SQLIO_OK);
  EXPECT_EQ(sqlio_txn_state(j.db(), "main"), SQLIO_TXN_NONE);
  EXPECT_EQ(sqlio_db_readonly(j.db(), "main"), 0);
  EXPECT_EQ(sqlio_get_autocommit(j.db()), 1);
  EXPECT_EQ(j.exec("SELECT 1"), SQLIO_NOTADB);
  EXPECT_CODES(j, SQLIO_NOTADB, SQLIO_NOTADB);
  EXPECT_EQ(j.exec("CREATE TABLE t(a)"), SQLIO_NOTADB);
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open_v2(junk.c_str(), &theirs, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_exec(theirs, "SELECT 1", nullptr, nullptr, nullptr), SQLITE_NOTADB);
  sqlite3_close(theirs);
  // Gone meanwhile: still NOTADB, and nothing made in its place.
  std::filesystem::remove(junk);
  EXPECT_EQ(j.exec("SELECT 1"), SQLIO_NOTADB);
  EXPECT_FALSE(std::filesystem::exists(junk));
  // Once the file is a database, the same connection opens it.
  const std::string good = dir.file("good.db");
  {
    test_support::OracleDb oracle(good);
    oracle.exec("PRAGMA journal_mode=DELETE; CREATE TABLE t(a); INSERT INTO t VALUES (7)");
  }
  {
    std::ifstream in(good, std::ios::binary);
    std::ofstream out(junk, std::ios::binary | std::ios::trunc);
    out << in.rdbuf();
  }
  EXPECT_EQ(j.integer("SELECT a FROM t"), 7);
}

// FR-API-01: inspect the applied setting without depending on elapsed time.
TEST(CApiTest, DeferredOpenPreservesBusyTimeout) {
  TempDir dir;
  const std::string path = dir.file("deferred.db");
  for (const int timeout : {5000, 0, 100, -1}) {
    SCOPED_TRACE(timeout);
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << std::string(4096, 'x');
    }
    Connection db(path);
    ASSERT_EQ(db.open_rc(), SQLIO_OK);
    ASSERT_EQ(db.exec("SELECT 1"), SQLIO_NOTADB);
    ASSERT_EQ(capi::busy_timeout_ms(db.db()), -1);
    if (timeout != 5000) {
      ASSERT_EQ(sqlio_busy_timeout(db.db(), timeout), SQLIO_OK);
    }
    std::filesystem::resize_file(path, 0);
    ASSERT_EQ(db.exec("SELECT 1"), SQLIO_OK);
    EXPECT_EQ(capi::busy_timeout_ms(db.db()), timeout < 0 ? 0 : timeout);
  }
}

// FR-API-02: the sign must survive the conversion to the C API's int.
TEST(CApiTest, CxxBusyTimeoutClampsBeforeNarrowing) {
  cxx::Connection db(":memory:");
  for (const auto ms : {-4294967096LL, -1LL, 0LL, 17LL, 2147483648LL}) {
    db.busy_timeout(std::chrono::milliseconds(ms));
    EXPECT_EQ(capi::busy_timeout_ms(db.handle()), ms <= 0 ? 0 : (ms > INT_MAX ? INT_MAX : ms)) << ms;
  }
}

TEST(CApiCodeTableTest, ReadOnlyConnection) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  {
    Connection w(path);
    ASSERT_EQ(w.exec("CREATE TABLE t(a)"), SQLIO_OK);
  }
  Connection c(path, SQLIO_OPEN_READONLY);
  ASSERT_EQ(c.open_rc(), SQLIO_OK);
  EXPECT_EQ(sqlio_db_readonly(c.db(), "main"), 1);
  EXPECT_EQ(c.exec("INSERT INTO t VALUES (1)"), SQLIO_READONLY);
  EXPECT_CODES(c, SQLIO_READONLY, SQLIO_READONLY);
  EXPECT_EQ(c.exec("BEGIN IMMEDIATE"), SQLIO_READONLY);
  EXPECT_EQ(c.exec("SELECT * FROM t"), SQLIO_OK);

  // A file sqlio can read but not write (ADR-0007: auto-vacuum).
  const std::string vacuum = dir.file("vacuum.db");
  {
    test_support::OracleDb oracle(vacuum);
    oracle.exec("PRAGMA auto_vacuum = FULL; CREATE TABLE t(a)");
  }
  Connection v(vacuum);
  ASSERT_EQ(v.open_rc(), SQLIO_OK);
  EXPECT_EQ(sqlio_db_readonly(v.db(), "main"), 1);
  EXPECT_EQ(v.exec("INSERT INTO t VALUES (1)"), SQLIO_READONLY);
  EXPECT_CODES(v, SQLIO_READONLY, SQLIO_READONLY);
  EXPECT_EQ(v.exec("BEGIN IMMEDIATE"), SQLIO_READONLY);
}

TEST(CApiCodeTableTest, LimitsAreTooBigRangeOrError) {
  Connection c(":memory:");
  sqlio_limit(c.db(), SQLIO_LIMIT_SQL_LENGTH, 8);
  EXPECT_EQ(c.exec("SELECT 1 + 1"), SQLIO_TOOBIG);
  EXPECT_CODES(c, SQLIO_TOOBIG, SQLIO_TOOBIG);
  sqlio_limit(c.db(), SQLIO_LIMIT_SQL_LENGTH, 1000);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT ?", -1, &s, nullptr), SQLIO_OK);
  EXPECT_EQ(sqlio_bind_int64(s, 2, 1), SQLIO_RANGE);
  EXPECT_CODES(c, SQLIO_RANGE, SQLIO_RANGE);
  sqlio_limit(c.db(), SQLIO_LIMIT_LENGTH, 30);
  const std::string big(31, 'x');
  EXPECT_EQ(sqlio_bind_text(s, 1, big.c_str(), 31, SQLIO_STATIC), SQLIO_TOOBIG);
  EXPECT_CODES(c, SQLIO_TOOBIG, SQLIO_TOOBIG);
  EXPECT_EQ(sqlio_bind_blob(s, 1, big.c_str(), 30, SQLIO_STATIC), SQLIO_OK);
  sqlio_finalize(s);
  sqlio_limit(c.db(), SQLIO_LIMIT_EXPR_DEPTH, 2);
  EXPECT_EQ(c.exec("SELECT 1 + 1 + 1 + 1"), SQLIO_ERROR);
  EXPECT_CODES(c, SQLIO_ERROR, SQLIO_ERROR);
}

TEST(CApiCodeTableTest, MisuseAndCantOpen) {
  Connection c(":memory:");
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT ?", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  EXPECT_EQ(sqlio_bind_int64(s, 1, 1), SQLIO_MISUSE) << "running";
  EXPECT_CODES(c, SQLIO_MISUSE, SQLIO_MISUSE);
  EXPECT_EQ(sqlio_bind_blob(s, 1, "x", -1, SQLIO_STATIC), SQLIO_MISUSE) << "a negative length";
  sqlio_finalize(s);
  TempDir dir;
  Connection missing(dir.file("missing.db"), SQLIO_OPEN_READWRITE);
  EXPECT_EQ(missing.open_rc(), SQLIO_CANTOPEN);
  EXPECT_CODES(missing, SQLIO_CANTOPEN, SQLIO_CANTOPEN);
  EXPECT_EQ(std::string(sqlio_errmsg(missing.db())).find("missing"), std::string::npos) << "no path in the message";
}

// --- Connections ------------------------------------------------------------------------

TEST(CApiTest, ConnectionsToOneFileShareItsEngine) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  ASSERT_EQ(a.open_rc(), SQLIO_OK);
  ASSERT_EQ(b.open_rc(), SQLIO_OK) << "not locked out by the first";
  ASSERT_EQ(a.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1)"), SQLIO_OK);
  EXPECT_EQ(b.integer("SELECT a FROM t"), 1);
  // A URI to the same file shares it too.
  const std::string uri = "file:" + path + "?mode=ro";
  Connection c(uri, SQLIO_OPEN_READWRITE | SQLIO_OPEN_URI);
  ASSERT_EQ(c.open_rc(), SQLIO_OK);
  EXPECT_EQ(sqlio_db_readonly(c.db(), nullptr), 1);
  EXPECT_EQ(c.integer("SELECT a FROM t"), 1);
}

TEST(CApiTest, AnEngineOpenReadOnlyIsNotSharedForWriting) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  {
    Connection w(path);
    ASSERT_EQ(w.exec("CREATE TABLE t(a)"), SQLIO_OK);
  }
  auto ro = std::make_unique<Connection>(path, SQLIO_OPEN_READONLY);
  ASSERT_EQ(ro->open_rc(), SQLIO_OK);
  Connection refused(path);
  EXPECT_EQ(refused.open_rc(), SQLIO_BUSY);
  ro.reset();
  Connection now(path);
  EXPECT_EQ(now.open_rc(), SQLIO_OK);
}

TEST(CApiTest, MemoryDatabasesArePrivate) {
  Connection a(":memory:");
  Connection b(":memory:");
  ASSERT_EQ(a.exec("CREATE TABLE t(a)"), SQLIO_OK);
  EXPECT_EQ(b.exec("SELECT * FROM t"), SQLIO_ERROR) << "no such table";
  Connection ro(":memory:", SQLIO_OPEN_READONLY);
  ASSERT_EQ(ro.open_rc(), SQLIO_OK);
  EXPECT_EQ(ro.exec("CREATE TABLE t(a)"), SQLIO_READONLY);
}

TEST(CApiTest, CloseV2WaitsForTheLastStatement) {
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(":memory:", &db, kRwc, nullptr), SQLIO_OK);
  sqlio_stmt* first = nullptr;
  sqlio_stmt* second = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(db, "SELECT 1", -1, &first, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_prepare_v2(db, "SELECT 2", -1, &second, nullptr), SQLIO_OK);
  EXPECT_EQ(sqlio_close(db), SQLIO_BUSY);
  EXPECT_STREQ(sqlio_errmsg(db), "unable to close due to unfinalized statements or unfinished backups");
  EXPECT_EQ(sqlio_close_v2(db), SQLIO_OK);
  sqlio_stmt* refused = nullptr;
  EXPECT_EQ(sqlio_prepare_v2(db, "SELECT 3", -1, &refused, nullptr), SQLIO_MISUSE) << "closed";
  EXPECT_EQ(sqlio_step(first), SQLIO_ROW) << "its statements still run";
  EXPECT_EQ(sqlio_finalize(first), SQLIO_OK);
  EXPECT_EQ(sqlio_finalize(second), SQLIO_OK);  // closes it (ASan checks)
}

TEST(CApiTest, TextOfNumbersStaysValidUntilTheRowChanges) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(a, b, c); INSERT INTO t VALUES (12, 0.5, -3), (7, 8, 9)"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT a, b, c FROM t ORDER BY rowid", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  const unsigned char* twelve = sqlio_column_text(s, 0);
  const unsigned char* half = sqlio_column_text(s, 1);
  EXPECT_EQ(sqlio_column_text(s, 0), twelve) << "the same column again";
  EXPECT_EQ(sqlio_column_bytes(s, 2), 2);
  EXPECT_STREQ(reinterpret_cast<const char*>(twelve), "12");
  EXPECT_STREQ(reinterpret_cast<const char*>(half), "0.5");
  EXPECT_EQ(std::memcmp(sqlio_column_blob(s, 2), "-3", 2), 0);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlio_column_text(s, 0)), "7") << "the next row's text";
  EXPECT_EQ(sqlio_column_bytes(s, 1), 1);
  ASSERT_EQ(sqlio_reset(s), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlio_column_text(s, 0)), "12") << "after reset";
  sqlio_finalize(s);
}

// The row and the names a caller holds stay until the statement's own next
// step, reset or finalize: a ROLLBACK on the connection does not free them,
// nor does the re-bind of each run free the column names.
TEST(CApiTest, RowsAndNamesOutliveOtherStatementsAndRuns) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(name TEXT); INSERT INTO t VALUES ('first'), ('second')"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(c.db(), "SELECT name FROM t ORDER BY rowid", -1, &s, nullptr), SQLIO_OK);
  const char* name = sqlio_column_name(s, 0);
  ASSERT_STREQ(name, "name");
  ASSERT_EQ(c.exec("BEGIN"), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  EXPECT_STREQ(name, "name") << "the name survives the run's re-bind";
  EXPECT_EQ(sqlio_column_name(s, 0), name);
  const unsigned char* text = sqlio_column_text(s, 0);
  ASSERT_EQ(c.exec("ROLLBACK"), SQLIO_OK);
  EXPECT_STREQ(reinterpret_cast<const char*>(text), "first") << "the row survives the rollback";
  EXPECT_EQ(sqlio_column_type(s, 0), SQLIO_TEXT);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW) << "reads on after a ROLLBACK that changed no schema (M5-6)";
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlio_column_text(s, 0)), "second");
  EXPECT_EQ(sqlio_step(s), SQLIO_DONE);
  EXPECT_EQ(sqlio_reset(s), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  EXPECT_STREQ(name, "name");
  sqlio_finalize(s);
}

// DDL on a read-only engine fails when it runs, as on a read-only
// connection sharing a writable engine (SQLite fails at step too).
TEST(CApiTest, ReadOnlyDdlFailsAtStepNotAtPrepare) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  {
    Connection w(path);
    ASSERT_EQ(w.exec("CREATE TABLE t(a)"), SQLIO_OK);
  }
  Connection ro(path, SQLIO_OPEN_READONLY);  // opens the engine read-only
  for (const char* sql : {"CREATE TABLE z(a)", "DROP TABLE t"}) {
    sqlio_stmt* s = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(ro.db(), sql, -1, &s, nullptr), SQLIO_OK) << sql;
    EXPECT_EQ(sqlio_step(s), SQLIO_READONLY) << sql;
    sqlio_finalize(s);
  }
}

// What cannot be opened at all, like a directory, is SQLITE_CANTOPEN.
TEST(CApiTest, ADirectoryCannotBeOpened) {
  TempDir dir;
  Connection c(dir.path().string());
  EXPECT_EQ(c.open_rc(), SQLIO_CANTOPEN);
  EXPECT_CODES(c, SQLIO_CANTOPEN, SQLIO_CANTOPEN);
}

TEST(CApiTest, VersionsAndExtendedCodesAtOpen) {
  EXPECT_STREQ(sqlio_libversion(), version_string());
  const Version v = version();
  EXPECT_EQ(sqlio_libversion_number(), v.major * 1000000 + v.minor * 1000 + v.patch);
  EXPECT_EQ(std::string(sqlio_sourceid()).rfind("sqlio " + std::string(version_string()), 0), 0u);
  Connection c(":memory:", kRwc | SQLIO_OPEN_EXRESCODE);
  ASSERT_EQ(c.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); INSERT INTO t VALUES (1)"), SQLIO_OK);
  EXPECT_EQ(c.exec("INSERT INTO t VALUES (1)"), SQLIO_CONSTRAINT_PRIMARYKEY);
  EXPECT_EQ(c.errcode(), SQLIO_CONSTRAINT_PRIMARYKEY);
  EXPECT_NE(sqlio_open_v2(":memory:", nullptr, kRwc, nullptr), SQLIO_OK);
  sqlio_db* db = nullptr;
  EXPECT_EQ(sqlio_open_v2(":memory:", &db, kRwc, "unix"), SQLIO_ERROR);
  EXPECT_STREQ(sqlio_errmsg(db), "no such vfs");
  EXPECT_EQ(sqlio_close(db), SQLIO_OK);
}

// --- Threads ----------------------------------------------------------------------------

// Two connections in two threads write at once. An autocommit statement
// is run again after a conflict a bounded number of times (ADR-0001), then
// fails with SQLITE_BUSY (SQLITE_BUSY_SNAPSHOT); a SQLite retry loop on
// SQLITE_BUSY makes every increment count exactly once.
TEST(CApiThreadTest, TwoConnectionsInTwoThreads) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  {
    Connection setup(path);
    ASSERT_EQ(setup.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, n); INSERT INTO t VALUES (1, 0)"), SQLIO_OK);
  }
  constexpr int kIncrements = 50;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 2; ++i) {
    threads.emplace_back([&] {
      Connection c(path);
      for (int k = 0; k < kIncrements; ++k) {
        int rc = SQLIO_BUSY;
        for (int attempt = 0; attempt < 1000 && rc == SQLIO_BUSY; ++attempt) {
          rc = c.exec("UPDATE t SET n = n + 1 WHERE id = 1");
          if (rc == SQLIO_BUSY && c.extended() != SQLIO_BUSY_SNAPSHOT) failures.fetch_add(1);
        }
        if (rc != SQLIO_OK || sqlio_changes64(c.db()) != 1) failures.fetch_add(1);
      }
    });
  }
  for (std::thread& t : threads) t.join();
  EXPECT_EQ(failures.load(), 0);
  Connection check(path);
  EXPECT_EQ(check.integer("SELECT n FROM t"), 2 * kIncrements);
}

// A thread inside a call on a connection (waiting in BEGIN IMMEDIATE)
// makes another thread's calls on it fail with MISUSE.
TEST(CApiThreadTest, ASecondThreadOnAConnectionIsMisuse) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection holder(path);
  Connection shared(path);
  ASSERT_EQ(holder.exec("BEGIN IMMEDIATE"), SQLIO_OK);
  std::mutex mutex;
  std::condition_variable changed;
  bool queued = false;
  test_points::ScopedHandler handler("transaction.transaction_manager.begin_exclusive.queued", [&] {
    std::lock_guard<std::mutex> lock(mutex);
    queued = true;
    changed.notify_all();
  });
  int waiter_rc = -1;
  std::thread waiter([&] { waiter_rc = shared.exec("BEGIN IMMEDIATE"); });
  struct Cleanup {  // even when an assertion fails: let the waiter finish
    const Connection& holder;
    std::thread& waiter;
    ~Cleanup() {
      holder.exec("COMMIT");
      if (waiter.joinable()) waiter.join();
    }
  } cleanup{holder, waiter};
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return queued; }));
  }
  sqlio_stmt* s = nullptr;
  EXPECT_EQ(sqlio_prepare_v2(shared.db(), "SELECT 1", -1, &s, nullptr), SQLIO_MISUSE);
  EXPECT_EQ(sqlio_busy_timeout(shared.db(), 10), SQLIO_MISUSE);
  EXPECT_EQ(sqlio_txn_state(shared.db(), nullptr), -1);
  EXPECT_EQ(sqlio_close(shared.db()), SQLIO_MISUSE);
  sqlio_interrupt(shared.db());  // any thread may
  ASSERT_EQ(holder.exec("COMMIT"), SQLIO_OK);
  waiter.join();
  EXPECT_EQ(sqlio_column_count(nullptr), 0);
  EXPECT_TRUE(waiter_rc == SQLIO_OK || waiter_rc == SQLIO_INTERRUPT) << waiter_rc;
  EXPECT_EQ(shared.exec(sqlio_get_autocommit(shared.db()) ? "SELECT 1" : "COMMIT"), SQLIO_OK);
}

}  // namespace
}  // namespace sqlio
