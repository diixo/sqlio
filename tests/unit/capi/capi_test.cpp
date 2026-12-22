// The C ABI (FR-API-01; ADR-0010, ADR-0008; roadmap M4-10):
// - one scenario of API calls run on SQLite 3.55.0 and on sqlite-mt, with
//   the same return values, error codes and column values;
// - every row of ADR-0008's result-code table provoked through the ABI,
//   checking errcode and extended_errcode;
// - connections: shared engines, read-only connections, private
//   in-memory databases, URIs, close and close_v2, bound values;
// - threads: two connections writing at once, a second thread refused
//   with MISUSE, interrupt from another thread.

#include "sqlite_mt/sqlite_mt.h"

#include "capi/testing.h"
#include "core/test_points.h"
#include "sqlite_mt/version.h"
#include "support/sqlite_oracle.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using test_support::TempDir;

constexpr int kRwc = SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_CREATE;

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
  using Db = sqlite_mt_db;
  using Stmt = sqlite_mt_stmt;
  static int open(const char* name, Db** db, int flags, const char* vfs = nullptr) {
    return sqlite_mt_open_v2(name, db, flags, vfs);
  }
  static int close(Db* db) { return sqlite_mt_close(db); }
  static int close_v2(Db* db) { return sqlite_mt_close_v2(db); }
  static int prepare(Db* db, const char* sql, int n, Stmt** s, const char** tail) {
    return sqlite_mt_prepare_v2(db, sql, n, s, tail);
  }
  static int step(Stmt* s) { return sqlite_mt_step(s); }
  static int reset(Stmt* s) { return sqlite_mt_reset(s); }
  static int finalize(Stmt* s) { return sqlite_mt_finalize(s); }
  static int readonly(Stmt* s) { return sqlite_mt_stmt_readonly(s); }
  static int bind_int64(Stmt* s, int i, std::int64_t v) { return sqlite_mt_bind_int64(s, i, v); }
  static int bind_null(Stmt* s, int i) { return sqlite_mt_bind_null(s, i); }
  static int bind_double(Stmt* s, int i, double v) { return sqlite_mt_bind_double(s, i, v); }
  static int bind_text(Stmt* s, int i, const char* v, int n, void (*d)(void*)) {
    return sqlite_mt_bind_text(s, i, v, n, d);
  }
  static int bind_blob(Stmt* s, int i, const void* v, int n, void (*d)(void*)) {
    return sqlite_mt_bind_blob(s, i, v, n, d);
  }
  static int parameter_count(Stmt* s) { return sqlite_mt_bind_parameter_count(s); }
  static int clear_bindings(Stmt* s) { return sqlite_mt_clear_bindings(s); }
  static int column_count(Stmt* s) { return sqlite_mt_column_count(s); }
  static const char* column_name(Stmt* s, int c) { return sqlite_mt_column_name(s, c); }
  static int column_type(Stmt* s, int c) { return sqlite_mt_column_type(s, c); }
  static std::int64_t column_int64(Stmt* s, int c) { return sqlite_mt_column_int64(s, c); }
  static double column_double(Stmt* s, int c) { return sqlite_mt_column_double(s, c); }
  static const unsigned char* column_text(Stmt* s, int c) { return sqlite_mt_column_text(s, c); }
  static const void* column_blob(Stmt* s, int c) { return sqlite_mt_column_blob(s, c); }
  static int column_bytes(Stmt* s, int c) { return sqlite_mt_column_bytes(s, c); }
  static std::int64_t changes(Db* db) { return sqlite_mt_changes64(db); }
  static std::int64_t total_changes(Db* db) { return sqlite_mt_total_changes64(db); }
  static std::int64_t last_rowid(Db* db) { return sqlite_mt_last_insert_rowid(db); }
  static int autocommit(Db* db) { return sqlite_mt_get_autocommit(db); }
  static int limit(Db* db, int id, int v) { return sqlite_mt_limit(db, id, v); }
  static int extended_result_codes(Db* db, int on) { return sqlite_mt_extended_result_codes(db, on); }
  static int errcode(Db* db) { return sqlite_mt_errcode(db); }
  static int extended_errcode(Db* db) { return sqlite_mt_extended_errcode(db); }
  static int db_readonly(Db* db, const char* name) { return sqlite_mt_db_readonly(db, name); }
  static int txn_state(Db* db, const char* name) { return sqlite_mt_txn_state(db, name); }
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
  log("bind 2", Api::bind_text(s, 2, "a", -1, SQLITE_MT_TRANSIENT));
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
  log("bind blob", Api::bind_blob(s, 2, "", 0, SQLITE_MT_STATIC));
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
  Api::limit(db, SQLITE_MT_LIMIT_LENGTH, 5);  // the defaults differ (core/limits.h)
  log("min length", Api::limit(db, SQLITE_MT_LIMIT_LENGTH, -1));
  log("bad limit", Api::limit(db, 99, 1));
  Api::limit(db, SQLITE_MT_LIMIT_COLUMN, 100000);
  log("hard limit", Api::limit(db, SQLITE_MT_LIMIT_COLUMN, -1));
  log("insert", Api::prepare(db, "INSERT INTO t VALUES (?1, ?2)", -1, &s, nullptr));
  destructor_calls = 0;
  static char long_text[] = "0123456789012345678901234567890123456789";
  log("too big", Api::bind_text(s, 2, long_text, -1, count_destructor));
  log("destructor", destructor_calls);
  log("errcode", Api::errcode(db));
  log("bad index", Api::bind_text(s, 7, long_text, 3, count_destructor));
  log("destructor", destructor_calls);
  log("bad index too big", Api::bind_text(s, 7, long_text, -1, SQLITE_MT_STATIC));
  log("reset unstepped", Api::reset(s));
  log("errcode kept by reset", Api::errcode(db));
  log("extended on", Api::extended_result_codes(db, 1));
  log("bind 1", Api::bind_int64(s, 1, 1));
  log("bind 2 before too big", Api::bind_text(s, 2, "kept", -1, SQLITE_MT_STATIC));
  log("too big again", Api::bind_text(s, 2, long_text, -1, SQLITE_MT_STATIC));
  log("step duplicate extended", Api::step(s));
  log("errcode extended", Api::errcode(db));
  log("finalize extended", Api::finalize(s));
  log("unstepped", Api::prepare(db, "SELECT ?1", -1, &s, nullptr));
  log("bind range", Api::bind_int64(s, 5, 1));
  log("finalize unstepped", Api::finalize(s));
  log("errcode kept by finalize", Api::errcode(db));
  log("big while running", Api::prepare(db, "SELECT ?1", -1, &s, nullptr));
  log("step", Api::step(s));
  log("too big while running", Api::bind_text(s, 1, long_text, -1, SQLITE_MT_STATIC));
  log("finalize", Api::finalize(s));
  Api::limit(db, SQLITE_MT_LIMIT_SQL_LENGTH, 10);
  log("sql length", Api::prepare(db, "SELECT 1 + 2 + 3", -1, &s, nullptr));
  Api::limit(db, SQLITE_MT_LIMIT_SQL_LENGTH, 1000);
  log("sql length ok", Api::prepare(db, "SELECT 1", -1, &s, nullptr));
  log("finalize", Api::finalize(s));
  Api::limit(db, SQLITE_MT_LIMIT_EXPR_DEPTH, 3);
  log("depth", Api::prepare(db, "SELECT 1+1+1+1+1", -1, &s, nullptr));
  Api::limit(db, SQLITE_MT_LIMIT_EXPR_DEPTH, 0);  // every expression is too deep (sqlite3ExprCheckHeight)
  log("depth 0", Api::prepare(db, "SELECT 1", -1, &s, nullptr));
  Api::limit(db, SQLITE_MT_LIMIT_EXPR_DEPTH, 1000);
  Api::limit(db, SQLITE_MT_LIMIT_VARIABLE_NUMBER, 2);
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
  log("missing", Api::open(missing.c_str(), &db, SQLITE_MT_OPEN_READWRITE));
  log("errcode", Api::errcode(db));
  log("close failed", Api::close(db));
  const std::string perm = "file:" + dir + "/x.db?mode=rwc";
  log("perm", Api::open(perm.c_str(), &db, SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_URI));
  log("close failed", Api::close(db));
  // In the temporary directory, so that nothing is created elsewhere if an
  // open wrongly succeeds.
  log("authority", Api::open(("file://host/" + dir + "/x.db").c_str(), &db, kRwc | SQLITE_MT_OPEN_URI));
  log("close failed", Api::close(db));
  log("mode", Api::open(("file:" + dir + "/x.db?mode=x").c_str(), &db, kRwc | SQLITE_MT_OPEN_URI));
  log("close failed", Api::close(db));
  log("vfs", Api::open(("file:" + dir + "/x.db?vfs=nope").c_str(), &db, kRwc | SQLITE_MT_OPEN_URI));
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
    if (prepared == SQLITE_MT_OK) {
      rc = Api::step(st);
      if (rc == SQLITE_MT_ROW) {
        const unsigned char* text = Api::column_text(st, 0);
        first = text != nullptr ? reinterpret_cast<const char*>(text) : "NULL";
        while ((rc = Api::step(st)) == SQLITE_MT_ROW) {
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

  Api::limit(db, SQLITE_MT_LIMIT_LENGTH, 200);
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

// --- Helpers for sqlite-mt only --------------------------------------------------------

class Connection {
 public:
  explicit Connection(const std::string& name, int flags = kRwc) {
    rc_ = sqlite_mt_open_v2(name.c_str(), &db_, flags, nullptr);
  }
  ~Connection() {
    if (db_ != nullptr) sqlite_mt_close_v2(db_);
  }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  int open_rc() const { return rc_; }
  sqlite_mt_db* db() const { return db_; }

  // Runs every statement of `sql`; the first failing code, or OK.
  int exec(const char* sql) const {
    const char* rest = sql;
    while (*rest != '\0') {
      sqlite_mt_stmt* s = nullptr;
      int rc = sqlite_mt_prepare_v2(db_, rest, -1, &s, &rest);
      if (rc != SQLITE_MT_OK) return rc;
      if (s == nullptr) break;
      while ((rc = sqlite_mt_step(s)) == SQLITE_MT_ROW) {
      }
      sqlite_mt_finalize(s);
      if (rc != SQLITE_MT_DONE) return rc;
    }
    return SQLITE_MT_OK;
  }
  std::int64_t integer(const char* sql) const {
    sqlite_mt_stmt* s = nullptr;
    if (sqlite_mt_prepare_v2(db_, sql, -1, &s, nullptr) != SQLITE_MT_OK) return -1;
    const std::int64_t v = sqlite_mt_step(s) == SQLITE_MT_ROW ? sqlite_mt_column_int64(s, 0) : -1;
    sqlite_mt_finalize(s);
    return v;
  }
  int errcode() const { return sqlite_mt_errcode(db_); }
  int extended() const { return sqlite_mt_extended_errcode(db_); }

 private:
  sqlite_mt_db* db_ = nullptr;
  int rc_ = SQLITE_MT_ERROR;
};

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
  ASSERT_EQ(a.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, v); INSERT INTO t VALUES (1, 0)"), SQLITE_MT_OK);
  ASSERT_EQ(a.exec("BEGIN; UPDATE t SET v = 1 WHERE id = 1"), SQLITE_MT_OK);
  ASSERT_EQ(b.exec("BEGIN; UPDATE t SET v = 2 WHERE id = 1"), SQLITE_MT_OK);
  ASSERT_EQ(a.exec("COMMIT"), SQLITE_MT_OK);
  EXPECT_EQ(b.exec("COMMIT"), SQLITE_MT_BUSY);
  EXPECT_CODES(b, SQLITE_MT_BUSY, SQLITE_MT_BUSY_SNAPSHOT);
  EXPECT_EQ(sqlite_mt_get_autocommit(b.db()), 1) << "rolled back";
  EXPECT_EQ(b.integer("SELECT v FROM t"), 1);
}

TEST(CApiCodeTableTest, BusyTimeoutIsBusy) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  ASSERT_EQ(a.exec("BEGIN IMMEDIATE"), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_busy_timeout(b.db(), 20), SQLITE_MT_OK);
  EXPECT_EQ(b.exec("BEGIN IMMEDIATE"), SQLITE_MT_BUSY);
  EXPECT_CODES(b, SQLITE_MT_BUSY, SQLITE_MT_BUSY);
  ASSERT_EQ(a.exec("COMMIT"), SQLITE_MT_OK);
  EXPECT_EQ(b.exec("BEGIN IMMEDIATE; COMMIT"), SQLITE_MT_OK);
}

// A table dropped after a transaction's snapshot (spec §9).
TEST(CApiCodeTableTest, SnapshotTooOldIsAbort) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  ASSERT_EQ(a.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1)"), SQLITE_MT_OK);
  ASSERT_EQ(a.exec("BEGIN"), SQLITE_MT_OK);
  ASSERT_EQ(b.exec("DROP TABLE t"), SQLITE_MT_OK);
  EXPECT_EQ(a.exec("SELECT * FROM t"), SQLITE_MT_ABORT);
  EXPECT_CODES(a, SQLITE_MT_ABORT, SQLITE_MT_ABORT);
}

TEST(CApiCodeTableTest, ConstraintsArePrimaryKeyAndRowid) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); CREATE TABLE r(a); INSERT INTO t VALUES (1);"
                   "INSERT INTO r(rowid, a) VALUES (1, 1)"),
            SQLITE_MT_OK);
  EXPECT_EQ(c.exec("INSERT INTO t VALUES (1)"), SQLITE_MT_CONSTRAINT);
  EXPECT_CODES(c, SQLITE_MT_CONSTRAINT, SQLITE_MT_CONSTRAINT_PRIMARYKEY);
  EXPECT_EQ(c.exec("INSERT INTO r(rowid, a) VALUES (1, 2)"), SQLITE_MT_CONSTRAINT);
  EXPECT_CODES(c, SQLITE_MT_CONSTRAINT, SQLITE_MT_CONSTRAINT_ROWID);
}

TEST(CApiCodeTableTest, MismatchErrorAndUnsupported) {
  Connection c(":memory:");
  EXPECT_EQ(c.exec("SELECT 1 LIMIT 'x'"), SQLITE_MT_MISMATCH);
  EXPECT_CODES(c, SQLITE_MT_MISMATCH, SQLITE_MT_MISMATCH);
  EXPECT_EQ(c.exec("SELEC 1"), SQLITE_MT_ERROR);
  EXPECT_CODES(c, SQLITE_MT_ERROR, SQLITE_MT_ERROR);
  EXPECT_EQ(c.exec("CREATE VIEW v AS SELECT 1"), SQLITE_MT_ERROR) << "outside the subset";
  EXPECT_CODES(c, SQLITE_MT_ERROR, SQLITE_MT_ERROR);
}

TEST(CApiCodeTableTest, NoRowidLeftIsFull) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE f(a); INSERT INTO f(rowid, a) VALUES (9223372036854775807, 1)"), SQLITE_MT_OK);
  EXPECT_EQ(c.exec("INSERT INTO f(a) VALUES (2)"), SQLITE_MT_FULL);
  EXPECT_CODES(c, SQLITE_MT_FULL, SQLITE_MT_FULL);
}

TEST(CApiCodeTableTest, InterruptFromAnotherThread) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1), (2), (3)"), SQLITE_MT_OK);
  sqlite_mt_stmt* s = nullptr;
  ASSERT_EQ(sqlite_mt_prepare_v2(c.db(), "SELECT a FROM t", -1, &s, nullptr), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  std::thread other([&] { sqlite_mt_interrupt(c.db()); });
  other.join();
  EXPECT_EQ(sqlite_mt_is_interrupted(c.db()), 1);
  EXPECT_EQ(sqlite_mt_step(s), SQLITE_MT_INTERRUPT);
  EXPECT_CODES(c, SQLITE_MT_INTERRUPT, SQLITE_MT_INTERRUPT);
  EXPECT_EQ(sqlite_mt_finalize(s), SQLITE_MT_INTERRUPT);
  EXPECT_EQ(c.exec("SELECT a FROM t"), SQLITE_MT_OK) << "cleared when a statement starts";
}

TEST(CApiCodeTableTest, ASelectWhoseTransactionRollsBackIsAbortRollback) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1), (2)"), SQLITE_MT_OK);
  ASSERT_EQ(c.exec("BEGIN"), SQLITE_MT_OK);
  sqlite_mt_stmt* s = nullptr;
  ASSERT_EQ(sqlite_mt_prepare_v2(c.db(), "SELECT a FROM t", -1, &s, nullptr), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  ASSERT_EQ(c.exec("ROLLBACK"), SQLITE_MT_OK);
  EXPECT_EQ(sqlite_mt_step(s), SQLITE_MT_ABORT);
  EXPECT_CODES(c, SQLITE_MT_ABORT, SQLITE_MT_ABORT_ROLLBACK);
  EXPECT_STREQ(sqlite_mt_errstr(sqlite_mt_extended_errcode(c.db())), "abort due to ROLLBACK");
  sqlite_mt_finalize(s);
}

// I/O through a MemoryVfs with fault injection: a commit whose WAL write
// fails may or may not be durable (IOERR_FSYNC); the commits after it fail
// before writing anything (IOERR, the outcome known).
TEST(CApiCodeTableTest, IoErrorsAndUnknownOutcomes) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> engine = std::move(Database::open(vfs, "a.db", create)).value();
  sqlite_mt_db* raw = nullptr;
  ASSERT_EQ(capi::open_over(*engine, SQLITE_MT_OPEN_READWRITE, &raw), SQLITE_MT_OK);
  struct Closer {
    sqlite_mt_db* db;
    ~Closer() { sqlite_mt_close(db); }
  } closer{raw};
  sqlite_mt_stmt* s = nullptr;
  const auto run = [&](const char* sql) {
    if (sqlite_mt_prepare_v2(raw, sql, -1, &s, nullptr) != SQLITE_MT_OK) return -1;
    const int rc = sqlite_mt_step(s);
    sqlite_mt_finalize(s);
    return rc;
  };
  ASSERT_EQ(run("CREATE TABLE t(a)"), SQLITE_MT_DONE);
  vfs.fail_operation(VfsOp::kWrite, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_EQ(run("INSERT INTO t VALUES (1)"), SQLITE_MT_IOERR);
  EXPECT_EQ(sqlite_mt_errcode(raw), SQLITE_MT_IOERR);
  EXPECT_EQ(sqlite_mt_extended_errcode(raw), SQLITE_MT_IOERR_FSYNC);
  EXPECT_EQ(run("INSERT INTO t VALUES (2)"), SQLITE_MT_IOERR);
  EXPECT_EQ(sqlite_mt_extended_errcode(raw), SQLITE_MT_IOERR);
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
  ASSERT_EQ(c.open_rc(), SQLITE_MT_OK);
  EXPECT_EQ(c.exec("SELECT * FROM t"), SQLITE_MT_CORRUPT);
  EXPECT_CODES(c, SQLITE_MT_CORRUPT, SQLITE_MT_CORRUPT);

  const std::string junk = dir.file("junk.db");
  {
    std::ofstream out(junk, std::ios::binary);
    out << std::string(4096, 'x');
  }
  Connection j(junk);
  EXPECT_EQ(j.open_rc(), SQLITE_MT_NOTADB);
  EXPECT_CODES(j, SQLITE_MT_NOTADB, SQLITE_MT_NOTADB);
}

TEST(CApiCodeTableTest, ReadOnlyConnection) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  {
    Connection w(path);
    ASSERT_EQ(w.exec("CREATE TABLE t(a)"), SQLITE_MT_OK);
  }
  Connection c(path, SQLITE_MT_OPEN_READONLY);
  ASSERT_EQ(c.open_rc(), SQLITE_MT_OK);
  EXPECT_EQ(sqlite_mt_db_readonly(c.db(), "main"), 1);
  EXPECT_EQ(c.exec("INSERT INTO t VALUES (1)"), SQLITE_MT_READONLY);
  EXPECT_CODES(c, SQLITE_MT_READONLY, SQLITE_MT_READONLY);
  EXPECT_EQ(c.exec("BEGIN IMMEDIATE"), SQLITE_MT_READONLY);
  EXPECT_EQ(c.exec("SELECT * FROM t"), SQLITE_MT_OK);

  // A file sqlite-mt can read but not write (ADR-0007: auto-vacuum).
  const std::string vacuum = dir.file("vacuum.db");
  {
    test_support::OracleDb oracle(vacuum);
    oracle.exec("PRAGMA auto_vacuum = FULL; CREATE TABLE t(a)");
  }
  Connection v(vacuum);
  ASSERT_EQ(v.open_rc(), SQLITE_MT_OK);
  EXPECT_EQ(sqlite_mt_db_readonly(v.db(), "main"), 1);
  EXPECT_EQ(v.exec("INSERT INTO t VALUES (1)"), SQLITE_MT_READONLY);
  EXPECT_CODES(v, SQLITE_MT_READONLY, SQLITE_MT_READONLY);
  EXPECT_EQ(v.exec("BEGIN IMMEDIATE"), SQLITE_MT_READONLY);
}

TEST(CApiCodeTableTest, LimitsAreTooBigRangeOrError) {
  Connection c(":memory:");
  sqlite_mt_limit(c.db(), SQLITE_MT_LIMIT_SQL_LENGTH, 8);
  EXPECT_EQ(c.exec("SELECT 1 + 1"), SQLITE_MT_TOOBIG);
  EXPECT_CODES(c, SQLITE_MT_TOOBIG, SQLITE_MT_TOOBIG);
  sqlite_mt_limit(c.db(), SQLITE_MT_LIMIT_SQL_LENGTH, 1000);
  sqlite_mt_stmt* s = nullptr;
  ASSERT_EQ(sqlite_mt_prepare_v2(c.db(), "SELECT ?", -1, &s, nullptr), SQLITE_MT_OK);
  EXPECT_EQ(sqlite_mt_bind_int64(s, 2, 1), SQLITE_MT_RANGE);
  EXPECT_CODES(c, SQLITE_MT_RANGE, SQLITE_MT_RANGE);
  sqlite_mt_limit(c.db(), SQLITE_MT_LIMIT_LENGTH, 30);
  const std::string big(31, 'x');
  EXPECT_EQ(sqlite_mt_bind_text(s, 1, big.c_str(), 31, SQLITE_MT_STATIC), SQLITE_MT_TOOBIG);
  EXPECT_CODES(c, SQLITE_MT_TOOBIG, SQLITE_MT_TOOBIG);
  EXPECT_EQ(sqlite_mt_bind_blob(s, 1, big.c_str(), 30, SQLITE_MT_STATIC), SQLITE_MT_OK);
  sqlite_mt_finalize(s);
  sqlite_mt_limit(c.db(), SQLITE_MT_LIMIT_EXPR_DEPTH, 2);
  EXPECT_EQ(c.exec("SELECT 1 + 1 + 1 + 1"), SQLITE_MT_ERROR);
  EXPECT_CODES(c, SQLITE_MT_ERROR, SQLITE_MT_ERROR);
}

TEST(CApiCodeTableTest, MisuseAndCantOpen) {
  Connection c(":memory:");
  sqlite_mt_stmt* s = nullptr;
  ASSERT_EQ(sqlite_mt_prepare_v2(c.db(), "SELECT ?", -1, &s, nullptr), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  EXPECT_EQ(sqlite_mt_bind_int64(s, 1, 1), SQLITE_MT_MISUSE) << "running";
  EXPECT_CODES(c, SQLITE_MT_MISUSE, SQLITE_MT_MISUSE);
  EXPECT_EQ(sqlite_mt_bind_blob(s, 1, "x", -1, SQLITE_MT_STATIC), SQLITE_MT_MISUSE) << "a negative length";
  sqlite_mt_finalize(s);
  TempDir dir;
  Connection missing(dir.file("missing.db"), SQLITE_MT_OPEN_READWRITE);
  EXPECT_EQ(missing.open_rc(), SQLITE_MT_CANTOPEN);
  EXPECT_CODES(missing, SQLITE_MT_CANTOPEN, SQLITE_MT_CANTOPEN);
  EXPECT_EQ(std::string(sqlite_mt_errmsg(missing.db())).find("missing"), std::string::npos) << "no path in the message";
}

// --- Connections ------------------------------------------------------------------------

TEST(CApiTest, ConnectionsToOneFileShareItsEngine) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  Connection a(path);
  Connection b(path);
  ASSERT_EQ(a.open_rc(), SQLITE_MT_OK);
  ASSERT_EQ(b.open_rc(), SQLITE_MT_OK) << "not locked out by the first";
  ASSERT_EQ(a.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1)"), SQLITE_MT_OK);
  EXPECT_EQ(b.integer("SELECT a FROM t"), 1);
  // A URI to the same file shares it too.
  const std::string uri = "file:" + path + "?mode=ro";
  Connection c(uri, SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_URI);
  ASSERT_EQ(c.open_rc(), SQLITE_MT_OK);
  EXPECT_EQ(sqlite_mt_db_readonly(c.db(), nullptr), 1);
  EXPECT_EQ(c.integer("SELECT a FROM t"), 1);
}

TEST(CApiTest, AnEngineOpenReadOnlyIsNotSharedForWriting) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  {
    Connection w(path);
    ASSERT_EQ(w.exec("CREATE TABLE t(a)"), SQLITE_MT_OK);
  }
  auto ro = std::make_unique<Connection>(path, SQLITE_MT_OPEN_READONLY);
  ASSERT_EQ(ro->open_rc(), SQLITE_MT_OK);
  Connection refused(path);
  EXPECT_EQ(refused.open_rc(), SQLITE_MT_BUSY);
  ro.reset();
  Connection now(path);
  EXPECT_EQ(now.open_rc(), SQLITE_MT_OK);
}

TEST(CApiTest, MemoryDatabasesArePrivate) {
  Connection a(":memory:");
  Connection b(":memory:");
  ASSERT_EQ(a.exec("CREATE TABLE t(a)"), SQLITE_MT_OK);
  EXPECT_EQ(b.exec("SELECT * FROM t"), SQLITE_MT_ERROR) << "no such table";
  Connection ro(":memory:", SQLITE_MT_OPEN_READONLY);
  ASSERT_EQ(ro.open_rc(), SQLITE_MT_OK);
  EXPECT_EQ(ro.exec("CREATE TABLE t(a)"), SQLITE_MT_READONLY);
}

TEST(CApiTest, CloseV2WaitsForTheLastStatement) {
  sqlite_mt_db* db = nullptr;
  ASSERT_EQ(sqlite_mt_open_v2(":memory:", &db, kRwc, nullptr), SQLITE_MT_OK);
  sqlite_mt_stmt* first = nullptr;
  sqlite_mt_stmt* second = nullptr;
  ASSERT_EQ(sqlite_mt_prepare_v2(db, "SELECT 1", -1, &first, nullptr), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_prepare_v2(db, "SELECT 2", -1, &second, nullptr), SQLITE_MT_OK);
  EXPECT_EQ(sqlite_mt_close(db), SQLITE_MT_BUSY);
  EXPECT_STREQ(sqlite_mt_errmsg(db), "unable to close due to unfinalized statements or unfinished backups");
  EXPECT_EQ(sqlite_mt_close_v2(db), SQLITE_MT_OK);
  sqlite_mt_stmt* refused = nullptr;
  EXPECT_EQ(sqlite_mt_prepare_v2(db, "SELECT 3", -1, &refused, nullptr), SQLITE_MT_MISUSE) << "closed";
  EXPECT_EQ(sqlite_mt_step(first), SQLITE_MT_ROW) << "its statements still run";
  EXPECT_EQ(sqlite_mt_finalize(first), SQLITE_MT_OK);
  EXPECT_EQ(sqlite_mt_finalize(second), SQLITE_MT_OK);  // closes it (ASan checks)
}

TEST(CApiTest, TextOfNumbersStaysValidUntilTheRowChanges) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(a, b, c); INSERT INTO t VALUES (12, 0.5, -3), (7, 8, 9)"), SQLITE_MT_OK);
  sqlite_mt_stmt* s = nullptr;
  ASSERT_EQ(sqlite_mt_prepare_v2(c.db(), "SELECT a, b, c FROM t ORDER BY rowid", -1, &s, nullptr), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  const unsigned char* twelve = sqlite_mt_column_text(s, 0);
  const unsigned char* half = sqlite_mt_column_text(s, 1);
  EXPECT_EQ(sqlite_mt_column_text(s, 0), twelve) << "the same column again";
  EXPECT_EQ(sqlite_mt_column_bytes(s, 2), 2);
  EXPECT_STREQ(reinterpret_cast<const char*>(twelve), "12");
  EXPECT_STREQ(reinterpret_cast<const char*>(half), "0.5");
  EXPECT_EQ(std::memcmp(sqlite_mt_column_blob(s, 2), "-3", 2), 0);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite_mt_column_text(s, 0)), "7") << "the next row's text";
  EXPECT_EQ(sqlite_mt_column_bytes(s, 1), 1);
  ASSERT_EQ(sqlite_mt_reset(s), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  EXPECT_STREQ(reinterpret_cast<const char*>(sqlite_mt_column_text(s, 0)), "12") << "after reset";
  sqlite_mt_finalize(s);
}

// The row and the names a caller holds stay until the statement's own next
// step, reset or finalize: a ROLLBACK on the connection does not free them,
// nor does the re-bind of each run free the column names.
TEST(CApiTest, RowsAndNamesOutliveOtherStatementsAndRuns) {
  Connection c(":memory:");
  ASSERT_EQ(c.exec("CREATE TABLE t(name TEXT); INSERT INTO t VALUES ('first'), ('second')"), SQLITE_MT_OK);
  sqlite_mt_stmt* s = nullptr;
  ASSERT_EQ(sqlite_mt_prepare_v2(c.db(), "SELECT name FROM t ORDER BY rowid", -1, &s, nullptr), SQLITE_MT_OK);
  const char* name = sqlite_mt_column_name(s, 0);
  ASSERT_STREQ(name, "name");
  ASSERT_EQ(c.exec("BEGIN"), SQLITE_MT_OK);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  EXPECT_STREQ(name, "name") << "the name survives the run's re-bind";
  EXPECT_EQ(sqlite_mt_column_name(s, 0), name);
  const unsigned char* text = sqlite_mt_column_text(s, 0);
  ASSERT_EQ(c.exec("ROLLBACK"), SQLITE_MT_OK);
  EXPECT_STREQ(reinterpret_cast<const char*>(text), "first") << "the row survives the rollback";
  EXPECT_EQ(sqlite_mt_column_type(s, 0), SQLITE_MT_TEXT);
  EXPECT_EQ(sqlite_mt_step(s), SQLITE_MT_ABORT);
  EXPECT_EQ(sqlite_mt_reset(s), SQLITE_MT_ABORT);
  ASSERT_EQ(sqlite_mt_step(s), SQLITE_MT_ROW);
  EXPECT_STREQ(name, "name");
  sqlite_mt_finalize(s);
}

// DDL on a read-only engine fails when it runs, as on a read-only
// connection sharing a writable engine (SQLite fails at step too).
TEST(CApiTest, ReadOnlyDdlFailsAtStepNotAtPrepare) {
  TempDir dir;
  const std::string path = dir.file("a.db");
  {
    Connection w(path);
    ASSERT_EQ(w.exec("CREATE TABLE t(a)"), SQLITE_MT_OK);
  }
  Connection ro(path, SQLITE_MT_OPEN_READONLY);  // opens the engine read-only
  for (const char* sql : {"CREATE TABLE z(a)", "DROP TABLE t"}) {
    sqlite_mt_stmt* s = nullptr;
    ASSERT_EQ(sqlite_mt_prepare_v2(ro.db(), sql, -1, &s, nullptr), SQLITE_MT_OK) << sql;
    EXPECT_EQ(sqlite_mt_step(s), SQLITE_MT_READONLY) << sql;
    sqlite_mt_finalize(s);
  }
}

// What cannot be opened at all, like a directory, is SQLITE_CANTOPEN.
TEST(CApiTest, ADirectoryCannotBeOpened) {
  TempDir dir;
  Connection c(dir.path().string());
  EXPECT_EQ(c.open_rc(), SQLITE_MT_CANTOPEN);
  EXPECT_CODES(c, SQLITE_MT_CANTOPEN, SQLITE_MT_CANTOPEN);
}

TEST(CApiTest, VersionsAndExtendedCodesAtOpen) {
  EXPECT_STREQ(sqlite_mt_libversion(), version_string());
  const Version v = version();
  EXPECT_EQ(sqlite_mt_libversion_number(), v.major * 1000000 + v.minor * 1000 + v.patch);
  EXPECT_EQ(std::string(sqlite_mt_sourceid()).rfind("sqlite-mt " + std::string(version_string()), 0), 0u);
  Connection c(":memory:", kRwc | SQLITE_MT_OPEN_EXRESCODE);
  ASSERT_EQ(c.exec("CREATE TABLE t(id INTEGER PRIMARY KEY); INSERT INTO t VALUES (1)"), SQLITE_MT_OK);
  EXPECT_EQ(c.exec("INSERT INTO t VALUES (1)"), SQLITE_MT_CONSTRAINT_PRIMARYKEY);
  EXPECT_EQ(c.errcode(), SQLITE_MT_CONSTRAINT_PRIMARYKEY);
  EXPECT_NE(sqlite_mt_open_v2(":memory:", nullptr, kRwc, nullptr), SQLITE_MT_OK);
  sqlite_mt_db* db = nullptr;
  EXPECT_EQ(sqlite_mt_open_v2(":memory:", &db, kRwc, "unix"), SQLITE_MT_ERROR);
  EXPECT_STREQ(sqlite_mt_errmsg(db), "no such vfs");
  EXPECT_EQ(sqlite_mt_close(db), SQLITE_MT_OK);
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
    ASSERT_EQ(setup.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, n); INSERT INTO t VALUES (1, 0)"), SQLITE_MT_OK);
  }
  constexpr int kIncrements = 50;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 2; ++i) {
    threads.emplace_back([&] {
      Connection c(path);
      for (int k = 0; k < kIncrements; ++k) {
        int rc = SQLITE_MT_BUSY;
        for (int attempt = 0; attempt < 1000 && rc == SQLITE_MT_BUSY; ++attempt) {
          rc = c.exec("UPDATE t SET n = n + 1 WHERE id = 1");
          if (rc == SQLITE_MT_BUSY && c.extended() != SQLITE_MT_BUSY_SNAPSHOT) failures.fetch_add(1);
        }
        if (rc != SQLITE_MT_OK || sqlite_mt_changes64(c.db()) != 1) failures.fetch_add(1);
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
  ASSERT_EQ(holder.exec("BEGIN IMMEDIATE"), SQLITE_MT_OK);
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
  sqlite_mt_stmt* s = nullptr;
  EXPECT_EQ(sqlite_mt_prepare_v2(shared.db(), "SELECT 1", -1, &s, nullptr), SQLITE_MT_MISUSE);
  EXPECT_EQ(sqlite_mt_busy_timeout(shared.db(), 10), SQLITE_MT_MISUSE);
  EXPECT_EQ(sqlite_mt_txn_state(shared.db(), nullptr), -1);
  EXPECT_EQ(sqlite_mt_close(shared.db()), SQLITE_MT_MISUSE);
  sqlite_mt_interrupt(shared.db());  // any thread may
  ASSERT_EQ(holder.exec("COMMIT"), SQLITE_MT_OK);
  waiter.join();
  EXPECT_EQ(sqlite_mt_column_count(nullptr), 0);
  EXPECT_TRUE(waiter_rc == SQLITE_MT_OK || waiter_rc == SQLITE_MT_INTERRUPT) << waiter_rc;
  EXPECT_EQ(shared.exec(sqlite_mt_get_autocommit(shared.db()) ? "SELECT 1" : "COMMIT"), SQLITE_MT_OK);
}

}  // namespace
}  // namespace sqlite_mt
