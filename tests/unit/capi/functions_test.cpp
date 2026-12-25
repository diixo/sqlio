// Application-defined functions through the C ABI against SQLite 3.55.0
// (roadmap M6-2; FR-API-01, ADR-0008): the same functions, registered on
// both engines, give the same results, argument counts, errors and
// lifetimes; quote() and sqlite_compileoption_used() answer as SQLite's.
// Then what only sqlio has: a function without SQLIO_DETERMINISTIC stops an
// autocommit statement from being retried after a conflict.

#include "sqlio/sqlio.h"
#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <type_traits>
#include <vector>

namespace {

struct Theirs {
  using Db = sqlite3;
  using Stmt = sqlite3_stmt;
  using Ctx = sqlite3_context;
  using Val = sqlite3_value;
  static int open(Db** db) { return sqlite3_open(":memory:", db); }
  static int close(Db* db) { return sqlite3_close(db); }
  static int create(Db* db, const char* name, int n, int flags, void* app, void (*f)(Ctx*, int, Val**),
                    void (*step)(Ctx*, int, Val**), void (*final)(Ctx*), void (*destroy)(void*)) {
    return sqlite3_create_function_v2(db, name, n, flags, app, f, step, final, destroy);
  }
  static int prepare(Db* db, const char* sql, Stmt** s) { return sqlite3_prepare_v2(db, sql, -1, s, nullptr); }
  static int step(Stmt* s) { return sqlite3_step(s); }
  static int reset(Stmt* s) { return sqlite3_reset(s); }
  static int finalize(Stmt* s) { return sqlite3_finalize(s); }
  static int column_count(Stmt* s) { return sqlite3_column_count(s); }
  static int column_type(Stmt* s, int c) { return sqlite3_column_type(s, c); }
  static const unsigned char* column_text(Stmt* s, int c) { return sqlite3_column_text(s, c); }
  static int column_bytes(Stmt* s, int c) { return sqlite3_column_bytes(s, c); }
  static void* user_data(Ctx* c) { return sqlite3_user_data(c); }
  static int value_type(Val* v) { return sqlite3_value_type(v); }
  static std::int64_t value_int64(Val* v) { return sqlite3_value_int64(v); }
  static double value_double(Val* v) { return sqlite3_value_double(v); }
  static const unsigned char* value_text(Val* v) { return sqlite3_value_text(v); }
  static const void* value_blob(Val* v) { return sqlite3_value_blob(v); }
  static int value_bytes(Val* v) { return sqlite3_value_bytes(v); }
  static void result_null(Ctx* c) { sqlite3_result_null(c); }
  static void result_int64(Ctx* c, std::int64_t v) { sqlite3_result_int64(c, v); }
  static void result_double(Ctx* c, double v) { sqlite3_result_double(c, v); }
  static void result_text(Ctx* c, const char* v, int n) { sqlite3_result_text(c, v, n, SQLITE_TRANSIENT); }
  static void result_blob(Ctx* c, const void* v, int n) { sqlite3_result_blob(c, v, n, SQLITE_TRANSIENT); }
  static void result_error(Ctx* c) { sqlite3_result_error(c, "failed", -1); }
  static void result_error_toobig(Ctx* c) { sqlite3_result_error_toobig(c); }
  static void result_error_nomem(Ctx* c) { sqlite3_result_error_nomem(c); }
  static constexpr int kDeterministic = SQLITE_DETERMINISTIC;
  static constexpr int kUtf8 = SQLITE_UTF8;
};

struct Ours {
  using Db = sqlio_db;
  using Stmt = sqlio_stmt;
  using Ctx = sqlio_context;
  using Val = sqlio_value;
  static int open(Db** db) { return sqlio_open_v2(":memory:", db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr); }
  static int close(Db* db) { return sqlio_close(db); }
  static int create(Db* db, const char* name, int n, int flags, void* app, void (*f)(Ctx*, int, Val**),
                    void (*step)(Ctx*, int, Val**), void (*final)(Ctx*), void (*destroy)(void*)) {
    return sqlio_create_function_v2(db, name, n, flags, app, f, step, final, destroy);
  }
  static int prepare(Db* db, const char* sql, Stmt** s) { return sqlio_prepare_v2(db, sql, -1, s, nullptr); }
  static int step(Stmt* s) { return sqlio_step(s); }
  static int reset(Stmt* s) { return sqlio_reset(s); }
  static int finalize(Stmt* s) { return sqlio_finalize(s); }
  static int column_count(Stmt* s) { return sqlio_column_count(s); }
  static int column_type(Stmt* s, int c) { return sqlio_column_type(s, c); }
  static const unsigned char* column_text(Stmt* s, int c) { return sqlio_column_text(s, c); }
  static int column_bytes(Stmt* s, int c) { return sqlio_column_bytes(s, c); }
  static void* user_data(Ctx* c) { return sqlio_user_data(c); }
  static int value_type(Val* v) { return sqlio_value_type(v); }
  static std::int64_t value_int64(Val* v) { return sqlio_value_int64(v); }
  static double value_double(Val* v) { return sqlio_value_double(v); }
  static const unsigned char* value_text(Val* v) { return sqlio_value_text(v); }
  static const void* value_blob(Val* v) { return sqlio_value_blob(v); }
  static int value_bytes(Val* v) { return sqlio_value_bytes(v); }
  static void result_null(Ctx* c) { sqlio_result_null(c); }
  static void result_int64(Ctx* c, std::int64_t v) { sqlio_result_int64(c, v); }
  static void result_double(Ctx* c, double v) { sqlio_result_double(c, v); }
  static void result_text(Ctx* c, const char* v, int n) { sqlio_result_text(c, v, n, SQLIO_TRANSIENT); }
  static void result_blob(Ctx* c, const void* v, int n) { sqlio_result_blob(c, v, n, SQLIO_TRANSIENT); }
  static void result_error(Ctx* c) { sqlio_result_error(c, "failed", -1); }
  static void result_error_toobig(Ctx* c) { sqlio_result_error_toobig(c); }
  static void result_error_nomem(Ctx* c) { sqlio_result_error_nomem(c); }
  static constexpr int kDeterministic = SQLIO_DETERMINISTIC;
  static constexpr int kUtf8 = SQLIO_UTF8;
};

// echo(x...): its first argument back, as the type it came (NULL with none).
template <typename A>
void echo(typename A::Ctx* c, int n, typename A::Val** v) {
  if (n == 0) return A::result_null(c);
  switch (A::value_type(v[0])) {
    case 1: return A::result_int64(c, A::value_int64(v[0]));
    case 2: return A::result_double(c, A::value_double(v[0]));
    case 3: return A::result_text(c, reinterpret_cast<const char*>(A::value_text(v[0])), A::value_bytes(v[0]));
    case 4: return A::result_blob(c, A::value_blob(v[0]), A::value_bytes(v[0]));
    default: return A::result_null(c);
  }
}

// argc(...): how many arguments it got.
template <typename A>
void argc(typename A::Ctx* c, int n, typename A::Val**) {
  A::result_int64(c, n);
}

// probe(x): what each accessor reads of x, as text.
template <typename A>
void probe(typename A::Ctx* c, int, typename A::Val** v) {
  // The type first: SQLite converts a value in place when it is read as
  // text, after which its type is undefined.
  const int type = A::value_type(v[0]);
  const unsigned char* text = A::value_text(v[0]);
  const int bytes = A::value_bytes(v[0]);
  const void* blob = A::value_blob(v[0]);
  char buffer[200];
  std::snprintf(buffer, sizeof buffer, "type=%d int=%lld real=%.17g text=%s bytes=%d blob=%s", type,
                static_cast<long long>(A::value_int64(v[0])), A::value_double(v[0]),
                text == nullptr ? "(null)" : reinterpret_cast<const char*>(text), bytes, blob == nullptr ? "null" : "set");
  A::result_text(c, buffer, -1);
}

// fail(kind): an error of the kind asked.
template <typename A>
void fail(typename A::Ctx* c, int, typename A::Val** v) {
  const std::int64_t kind = A::value_int64(v[0]);
  if (kind == 1) return A::result_error(c);
  if (kind == 2) return A::result_error_toobig(c);
  if (kind == 3) return A::result_error_nomem(c);
  A::result_int64(c, 7);
}

template <typename A>
void constant_x(typename A::Ctx* c, int, typename A::Val**) {
  A::result_text(c, "X", 1);
}

// user(): the pApp it was registered with, as a number.
template <typename A>
void user(typename A::Ctx* c, int, typename A::Val**) {
  A::result_int64(c, *static_cast<int*>(A::user_data(c)));
}

// alt(): 0, 1, 0, 1, ... (a counter in pApp): not deterministic.
template <typename A>
void alt(typename A::Ctx* c, int, typename A::Val**) {
  int* counter = static_cast<int*>(A::user_data(c));
  A::result_int64(c, (*counter)++ % 2);
}

template <typename A>
void step_none(typename A::Ctx*, int, typename A::Val**) {}
template <typename A>
void final_none(typename A::Ctx*) {}

int destroyed = 0;
void count_destroy(void*) { ++destroyed; }

// What a query gives: each row's columns as "type:text", or the step error.
template <typename A>
std::string query(typename A::Db* db, const char* sql) {
  typename A::Stmt* s = nullptr;
  const int rc = A::prepare(db, sql, &s);
  if (rc != 0) return "prepare " + std::to_string(rc);
  std::string out;
  int step;
  while ((step = A::step(s)) == 100) {
    for (int i = 0; i < A::column_count(s); ++i) {
      const int type = A::column_type(s, i);  // before column_text converts it in SQLite
      const unsigned char* t = A::column_text(s, i);
      out += std::to_string(type) + ":" +
             (t == nullptr ? std::string("NULL") : std::string(reinterpret_cast<const char*>(t), A::column_bytes(s, i))) +
             " ";
    }
    out += "| ";
  }
  if (step != 101) out += "step " + std::to_string(step);
  A::finalize(s);
  return out;
}

template <typename A>
std::vector<std::string> scenario() {
  typename A::Db* db = nullptr;
  std::vector<std::string> log;
  const auto add = [&](const std::string& what, int rc) { log.push_back(what + " -> " + std::to_string(rc)); };
  const auto q = [&](const char* sql) { log.push_back(std::string(sql) + " => " + query<A>(db, sql)); };
  add("open", A::open(&db));
  add("echo", A::create(db, "echo", -1, A::kUtf8 | A::kDeterministic, nullptr, echo<A>, nullptr, nullptr, nullptr));
  q("SELECT echo(1), echo(2.5), echo('a'), echo(x'00ff'), echo(NULL), echo(), ECHO(-0.0), Echo(9223372036854775807)");
  q("SELECT echo(CAST(x'610062' AS TEXT))");
  add("argc any", A::create(db, "argc", -1, A::kUtf8, nullptr, argc<A>, nullptr, nullptr, nullptr));
  add("argc 2", A::create(db, "argc", 2, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
  q("SELECT argc(), argc(1), argc(1, 2), argc(1, 2, 3)");  // 2 arguments: the one registered with 2
  add("two", A::create(db, "two", 2, A::kUtf8, nullptr, argc<A>, nullptr, nullptr, nullptr));
  q("SELECT two(1)");  // wrong number of arguments
  q("SELECT nosuch(1)");
  add("probe", A::create(db, "probe", 1, A::kUtf8, nullptr, probe<A>, nullptr, nullptr, nullptr));
  q("SELECT probe(12), probe(1.5), probe('12abc'), probe(' 3.5e1x'), probe(x''), probe(x'4142'), probe(NULL)");
  add("fail", A::create(db, "fail", 1, A::kUtf8, nullptr, fail<A>, nullptr, nullptr, nullptr));
  q("SELECT fail(0)");
  q("SELECT fail(1)");
  q("SELECT fail(2)");
  q("SELECT fail(3)");
  // A function of a built-in's name and count replaces it; removing it
  // brings the built-in back.
  add("lower", A::create(db, "lower", 1, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
  q("SELECT lower('A'), upper('b')");
  add("remove lower", A::create(db, "lower", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
  q("SELECT lower('A')");  // the removed entry still hides the built-in, as in SQLite
  q("SELECT upper('a')");
  add("lower again", A::create(db, "lower", 1, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
  q("SELECT lower('A')");
  add("remove twice", A::create(db, "lower", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
  add("remove twice", A::create(db, "lower", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
  q("SELECT lower('A')");
  // A removed exact count hides a function registered with -1 too.
  add("vary any", A::create(db, "vary", -1, A::kUtf8, nullptr, argc<A>, nullptr, nullptr, nullptr));
  add("vary 1", A::create(db, "vary", 1, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
  add("remove vary 1", A::create(db, "vary", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
  q("SELECT vary(1)");
  q("SELECT vary(1, 2)");
  add("remove missing", A::create(db, "missing", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
  // pApp reaches the function.
  static int seven = 7;
  add("user", A::create(db, "user", 0, A::kUtf8, &seven, user<A>, nullptr, nullptr, nullptr));
  q("SELECT user()");
  // Misuse, each with its xDestroy run.
  destroyed = 0;
  add("nArg -2", A::create(db, "m", -2, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, count_destroy));
  add("nArg 1001", A::create(db, "m", 1001, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, count_destroy));
  add("nArg 1000", A::create(db, "m", 1000, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, nullptr));
  add("name 256", A::create(db, std::string(256, 'n').c_str(), 1, A::kUtf8, nullptr, echo<A>, nullptr, nullptr,
                            count_destroy));
  add("name 255", A::create(db, std::string(255, 'n').c_str(), 1, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, nullptr));
  add("func and final", A::create(db, "m", 1, A::kUtf8, nullptr, echo<A>, nullptr, final_none<A>, count_destroy));
  add("step alone", A::create(db, "m", 1, A::kUtf8, nullptr, nullptr, step_none<A>, nullptr, count_destroy));
  add("null name", A::create(db, nullptr, 1, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, count_destroy));
  log.push_back("destroyed on misuse: " + std::to_string(destroyed));
  // Replacing a function while a statement of the connection runs is BUSY;
  // a new one, or after the reset, is not.
  {
    q("CREATE TABLE r(x)");
    q("INSERT INTO r VALUES (1), (2)");
    typename A::Stmt* s = nullptr;
    A::prepare(db, "SELECT echo(x) FROM r", &s);
    add("step", A::step(s));
    destroyed = 0;
    add("replace while running", A::create(db, "echo", -1, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, count_destroy));
    log.push_back("destroyed on busy: " + std::to_string(destroyed));
    add("new while running", A::create(db, "fresh", 1, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, nullptr));
    A::reset(s);
    add("replace after reset", A::create(db, "echo", -1, A::kUtf8 | A::kDeterministic, nullptr, echo<A>, nullptr,
                                         nullptr, count_destroy));
    A::finalize(s);
  }
  // A prepared statement run again after its function was replaced uses
  // the new one (SQLite prepares it again; sqlio binds it again).
  {
    typename A::Stmt* s = nullptr;
    A::prepare(db, "SELECT argc(x) FROM r WHERE x = 1", &s);
    add("step before", A::step(s));
    log.push_back("value before " + std::string(reinterpret_cast<const char*>(A::column_text(s, 0))));
    A::reset(s);
    add("replace argc", A::create(db, "argc", -1, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
    add("step after", A::step(s));
    log.push_back("value after " + std::string(reinterpret_cast<const char*>(A::column_text(s, 0))));
    A::finalize(s);
  }
  // A term calling a function that is not deterministic is evaluated for
  // each row, not once before the scan (SQLite codes only deterministic
  // terms once); an IN list calling one goes element by element.
  {
    static int counter_theirs = 0;
    static int counter_ours = 0;
    int* counter = std::is_same<A, Theirs>::value ? &counter_theirs : &counter_ours;
    *counter = 0;
    add("alt", A::create(db, "alt", 0, A::kUtf8, counter, alt<A>, nullptr, nullptr, nullptr));
    q("CREATE TABLE d(x)");
    q("INSERT INTO d VALUES (1), (2), (3), (4), (5), (6)");
    q("DELETE FROM d WHERE alt() = 1");
    q("SELECT x FROM d");
    log.push_back("alt calls " + std::to_string(*counter));
    *counter = 0;
    q("SELECT x FROM d WHERE 0 IN (alt(), alt(), 9)");  // the second call only when the first gave 1
    log.push_back("alt calls " + std::to_string(*counter));
  }
  // Overriding or removing a built-in counts as replacing a function: BUSY
  // while a statement runs; removing a built-in never registered hides it;
  // removing a removed one, or registering over it, is no change to a
  // running statement's functions.
  {
    typename A::Stmt* s = nullptr;
    A::prepare(db, "SELECT x FROM r", &s);
    add("step", A::step(s));
    add("override upper while running", A::create(db, "upper", 1, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
    add("remove upper while running", A::create(db, "upper", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
    A::reset(s);
    add("remove upper", A::create(db, "upper", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
    q("SELECT upper('a')");
    add("step", A::step(s));
    add("remove removed upper while running", A::create(db, "upper", 1, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
    add("register over removed upper while running", A::create(db, "upper", 1, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
    A::finalize(s);
    q("SELECT upper('a')");
  }
  // LIKE is the built-in like(Y, X [, Z]): callable as a function; removing
  // it while a statement runs is BUSY; removed, it hides the operator (the
  // three-argument one stays); registered again, it overrides the operator.
  {
    q("SELECT 'abc' LIKE 'a%', like('a%', 'abc'), like('a!%', 'a%', '!'), like('A', 'a'), like(NULL, 'a')");
    typename A::Stmt* s = nullptr;
    A::prepare(db, "SELECT x FROM r", &s);
    add("step", A::step(s));
    add("remove like while running", A::create(db, "like", 2, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
    A::finalize(s);
    add("remove like", A::create(db, "like", 2, A::kUtf8, nullptr, nullptr, nullptr, nullptr, nullptr));
    q("SELECT 'abc' LIKE 'a%'");
    q("SELECT like('a%', 'abc')");
    q("SELECT 'abc' LIKE 'a%' ESCAPE '!'");
    add("like again", A::create(db, "like", 2, A::kUtf8, nullptr, constant_x<A>, nullptr, nullptr, nullptr));
    q("SELECT 'abc' LIKE 'zzz', 'abc' NOT LIKE 'zzz', like('zzz', 'abc')");
  }
  // xDestroy: when replaced (once unused), and when the connection closes.
  destroyed = 0;
  add("replace again", A::create(db, "echo", -1, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, nullptr));
  log.push_back("destroyed on replace: " + std::to_string(destroyed));
  add("to close", A::create(db, "closing", 1, A::kUtf8, nullptr, echo<A>, nullptr, nullptr, count_destroy));
  destroyed = 0;
  add("close", A::close(db));
  log.push_back("destroyed on close: " + std::to_string(destroyed));
  return log;
}

TEST(FunctionsTest, ScenarioMatchesSqlite) {
  const std::vector<std::string> theirs = scenario<Theirs>();
  const std::vector<std::string> ours = scenario<Ours>();
  ASSERT_EQ(ours.size(), theirs.size());
  for (std::size_t i = 0; i < theirs.size(); ++i) EXPECT_EQ(ours[i], theirs[i]) << "line " << i;
}

// quote() and sqlite_compileoption_used() of many values, against SQLite.
TEST(FunctionsTest, BuiltInsMatchSqlite) {
  const char* const kQueries[] = {
      "SELECT quote(NULL), quote(0), quote(-1), quote(9223372036854775807), quote(-9223372036854775808)",
      "SELECT quote(0.0), quote(-0.0), quote(1.0), quote(0.1), quote(1e300), quote(1e-300), quote(49.47)",
      "SELECT quote(1e999), quote(-1e999), quote(1.5e15), quote(123456789012345678.0), quote(2.0/3)",
      "SELECT quote(''), quote('a'), quote('it''s'), quote(''''), quote(CAST(x'610062' AS TEXT))",
      "SELECT quote(x''), quote(x'00'), quote(x'ff0a'), quote(x'0123456789abcdef')",
      "SELECT quote(quote('x')), typeof(quote(1)), quote(CAST(1 AS TEXT)), quote(CAST('5' AS INTEGER))",
      "SELECT sqlite_compileoption_used('ENABLE_MATH_FUNCTIONS') IS NOT NULL, sqlite_compileoption_used(NULL)",
      "SELECT QUOTE(1), Quote(2)",
      "SELECT quote()",
      "SELECT quote(1, 2)",
      "SELECT sqlite_compileoption_used()",
  };
  sqlite3* theirs = nullptr;
  sqlio_db* ours = nullptr;
  ASSERT_EQ(Theirs::open(&theirs), SQLITE_OK);
  ASSERT_EQ(Ours::open(&ours), SQLIO_OK);
  for (const char* sql : kQueries) EXPECT_EQ(query<Ours>(ours, sql), query<Theirs>(theirs, sql)) << sql;
  // sqlio has no compile-time options: 0 where SQLite may say 1.
  EXPECT_EQ(query<Ours>(ours, "SELECT sqlite_compileoption_used('ENABLE_MATH_FUNCTIONS'), "
                              "sqlite_compileoption_used('SQLITE_THREADSAFE'), sqlite_compileoption_used(1)"),
            "1:0 1:0 1:0 | ");
  sqlite3_close(theirs);
  sqlio_close(ours);
}

// --- What only sqlio has: autocommit retries (ADR-0001, ADR-0008) --------------

struct Retry {
  sqlio_db* other = nullptr;  // commits a conflicting write from inside the function
  std::vector<std::string> actions;  // what it commits there, on the first call
  int calls = 0;
};

// bump(x): on its first call, another connection commits writes that make
// the statement's commit conflict.
void bump(sqlio_context* c, int, sqlio_value** v) {
  auto* r = static_cast<Retry*>(sqlio_user_data(c));
  if (r->calls++ == 0) {
    for (const std::string& sql : r->actions) {
      sqlio_stmt* s = nullptr;
      sqlio_prepare_v2(r->other, sql.c_str(), -1, &s, nullptr);
      sqlio_step(s);
      sqlio_finalize(s);
    }
  }
  sqlio_result_int64(c, sqlio_value_int64(v[0]) + 1);
}

std::string run(sqlio_db* db, const char* sql) { return query<Ours>(db, sql); }

const std::vector<std::string> kUpdateRow1 = {"UPDATE t SET a = a + 100 WHERE rowid = 1"};

void retry_case(bool deterministic, int* calls, int* rc, std::string* value,
                const char* statement = "UPDATE t SET a = bump(a) WHERE rowid = 1",
                const std::vector<std::string>& actions = kUpdateRow1, int extra_flags = 0) {
  // Multiple CTest processes run these cases concurrently.
  sqlio::test_support::TempDir dir;
  const std::string path = dir.file("retry.db");
  sqlio_db* db = nullptr;
  sqlio_db* other = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &other, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  sqlio_extended_result_codes(db, 1);
  run(db, "CREATE TABLE t(a)");
  run(db, "INSERT INTO t VALUES (1)");
  run(db, "CREATE TABLE u(b)");
  Retry r;
  r.other = other;
  r.actions = actions;
  ASSERT_EQ(sqlio_create_function_v2(db, "bump", 1,
                                     SQLIO_UTF8 | (deterministic ? SQLIO_DETERMINISTIC : 0) | extra_flags, &r, bump,
                                     nullptr, nullptr, nullptr),
            SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(db, statement, -1, &s, nullptr), SQLIO_OK);
  *rc = sqlio_step(s);
  sqlio_finalize(s);
  *calls = r.calls;
  *value = run(db, "SELECT a FROM t");
  sqlio_close(other);
  sqlio_close(db);
}

TEST(FunctionsTest, ADeterministicFunctionKeepsTheAutocommitRetry) {
  int calls = 0;
  int rc = 0;
  std::string value;
  retry_case(true, &calls, &rc, &value);
  EXPECT_EQ(rc, SQLIO_DONE);
  EXPECT_EQ(calls, 2) << "the statement ran again after the conflict";
  EXPECT_EQ(value, "1:102 | ") << "the retry saw the other commit (101) and added one";
}

TEST(FunctionsTest, ANondeterministicFunctionStopsTheAutocommitRetry) {
  int calls = 0;
  int rc = 0;
  std::string value;
  retry_case(false, &calls, &rc, &value);
  EXPECT_EQ(rc, SQLIO_BUSY_SNAPSHOT) << "the conflict goes to the caller";
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(value, "1:101 | ") << "only the other connection's write";
}

// The mark comes from every place a write evaluates: a WHERE over a range
// (a scan), INSERT ... SELECT's query, INSERT VALUES (its rowid's absent-key
// read conflicts once another connection inserted and deleted that rowid).
// SQLITE_INNOCUOUS keeps the retry, as SQLITE_DETERMINISTIC (ADR-0008).
struct RetryCase {
  const char* name;
  const char* statement;
  std::vector<std::string> actions;
};

TEST(FunctionsTest, EveryWritePathMarksTheCall) {
  const std::vector<RetryCase> cases = {
      {"WHERE over a scan", "UPDATE t SET a = a + 1 WHERE bump(a) > 0", {"UPDATE t SET a = a + 100"}},
      {"INSERT ... SELECT", "INSERT INTO u SELECT bump(a) FROM t", {"UPDATE t SET a = a + 100"}},
      {"INSERT VALUES", "INSERT INTO t(rowid, a) VALUES (50, bump(1))",
       {"INSERT INTO t(rowid, a) VALUES (50, 0)", "DELETE FROM t WHERE rowid = 50"}},
  };
  for (const RetryCase& c : cases) {
    SCOPED_TRACE(c.name);
    int calls = 0;
    int rc = 0;
    std::string value;
    retry_case(false, &calls, &rc, &value, c.statement, c.actions);
    EXPECT_EQ(rc, SQLIO_BUSY_SNAPSHOT) << "not retried";
    EXPECT_EQ(calls, 1);
    retry_case(true, &calls, &rc, &value, c.statement, c.actions);
    EXPECT_EQ(rc, SQLIO_DONE) << "retried";
    EXPECT_GE(calls, 2);
  }
  int calls = 0;
  int rc = 0;
  std::string value;
  retry_case(false, &calls, &rc, &value, "UPDATE t SET a = bump(a) WHERE rowid = 1", kUpdateRow1, SQLIO_INNOCUOUS);
  EXPECT_EQ(rc, SQLIO_DONE) << "INNOCUOUS keeps the retry";
  EXPECT_EQ(calls, 2);
}

// A function registered before a deferred open completes (a file that is
// not a database yet, M5-6) is there once it does.
TEST(FunctionsTest, AFunctionRegisteredBeforeADeferredOpenStays) {
  sqlio::test_support::TempDir dir;
  const std::string path = dir.file("deferred_function.db");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << std::string(4096, 'x');
  }
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(run(db, "SELECT 1"), "prepare 26");  // NOTADB: the open waits
  EXPECT_EQ(sqlio_create_function_v2(db, "echo", 1, SQLIO_UTF8, nullptr, echo<Ours>, nullptr, nullptr, nullptr),
            SQLIO_OK);
  std::filesystem::resize_file(path, 0);  // now an empty file: a new database
  EXPECT_EQ(run(db, "SELECT echo(5)"), "1:5 | ");
  sqlio_close(db);
}

}  // namespace
