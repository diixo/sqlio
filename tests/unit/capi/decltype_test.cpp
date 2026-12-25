// sqlio_column_decltype against SQLite 3.55.0 (roadmap M6-2b; FR-API-01):
// the same statements on the same schema give each result column the same
// declared type, or none, as sqlite3_column_decltype (columnTypeImpl).

#include "sqlio/sqlio.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

const char* const kSchema[] = {
    ("CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT, b varchar(10), c, d Decimal ( 10 , 2 ), e \"weird type\", "
     "f integer, g BLOB, h REAL, i datetime, j bool, k unsigned big int)"),
    "CREATE TABLE u(x int, y)",  // no INTEGER PRIMARY KEY: the rowid alone
    "CREATE TABLE v(k Integer Primary Key, z)",  // a standard type is kept as "INTEGER" (sqlite3StdType)
    "CREATE TABLE w(a \"\", b '', c ``, d [], e)",  // a type that dequotes to nothing is "", no type NULL
    // A PRIMARY KEY that is not the rowid (x int PRIMARY KEY, INTEGER PRIMARY
    // KEY DESC) needs an index: with M6-5.
};

const char* const kQueries[] = {
    "SELECT * FROM t",
    "SELECT id, rowid, _rowid_, oid, a, b, c, d, e, f, g, h, i, j, k FROM t",
    "SELECT a AS renamed, (b), a COLLATE NOCASE, +a, -f, CAST(a AS TEXT), a || b, 1, 'x', NULL, ? FROM t",
    "SELECT t.a, t.id, main.t.b FROM t",
    "SELECT abs(f), typeof(a), coalesce(a, b), lower(a) FROM t",
    "SELECT * FROM u",
    "SELECT x, y, rowid FROM u",
    "SELECT * FROM v",
    "SELECT k, z, rowid, k AS kk, v.k FROM v",
    "SELECT * FROM w",
    "SELECT * FROM sqlite_schema",
    "SELECT name, rootpage, sql FROM sqlite_master",
    "SELECT 1, 'a'",
    "SELECT a FROM t WHERE id = 1 ORDER BY b LIMIT 1",
};

std::string or_null(const char* s) { return s == nullptr ? "(null)" : std::string(s); }

TEST(DecltypeTest, MatchesSqlite) {
  sqlite3* theirs = nullptr;
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &theirs), SQLITE_OK);
  ASSERT_EQ(sqlio_open_v2(":memory:", &ours, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  for (const char* ddl : kSchema) {
    ASSERT_EQ(sqlite3_exec(theirs, ddl, nullptr, nullptr, nullptr), SQLITE_OK) << ddl;
    sqlio_stmt* s = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(ours, ddl, -1, &s, nullptr), SQLIO_OK) << ddl << ": " << sqlio_errmsg(ours);
    EXPECT_EQ(sqlio_step(s), SQLIO_DONE);
    sqlio_finalize(s);
  }
  for (const char* sql : kQueries) {
    SCOPED_TRACE(sql);
    sqlite3_stmt* t = nullptr;
    sqlio_stmt* o = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(theirs, sql, -1, &t, nullptr), SQLITE_OK) << sqlite3_errmsg(theirs);
    ASSERT_EQ(sqlio_prepare_v2(ours, sql, -1, &o, nullptr), SQLIO_OK) << sqlio_errmsg(ours);
    const int n = sqlite3_column_count(t);
    ASSERT_EQ(sqlio_column_count(o), n);
    for (int i = -1; i <= n; ++i) {
      EXPECT_EQ(or_null(sqlio_column_decltype(o, i)), or_null(sqlite3_column_decltype(t, i))) << "column " << i;
    }
    sqlite3_finalize(t);
    sqlio_finalize(o);
  }
  sqlite3_close(theirs);
  sqlio_close(ours);
}

void null_function(sqlio_context* context, int /*argc*/, sqlio_value** /*argv*/) { sqlio_result_null(context); }

void run(sqlio_db* db, const char* sql) {
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(db, sql, -1, &s, nullptr), SQLIO_OK) << sql << ": " << sqlio_errmsg(db);
  EXPECT_EQ(sqlio_step(s), SQLIO_DONE) << sql << ": " << sqlio_errmsg(db);
  sqlio_finalize(s);
}

// A declared type's pointer stays valid, and the same, across steps, resets,
// runs in new transactions, a schema change and a binding again (a new
// function makes every statement bind again)
// (as SQLite's, which lives as long as the prepared statement).
TEST(DecltypeTest, APointerLastsAsLongAsTheStatement) {
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(":memory:", &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  run(db, "CREATE TABLE t(a TEXT, b varchar(10))");
  run(db, "INSERT INTO t VALUES ('x', 'y'), ('z', 'w')");
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(db, "SELECT a, b, a || b FROM t", -1, &s, nullptr), SQLIO_OK);
  const char* a = sqlio_column_decltype(s, 0);
  const char* b = sqlio_column_decltype(s, 1);
  ASSERT_STREQ(a, "TEXT");
  ASSERT_STREQ(b, "varchar(10)");
  EXPECT_EQ(sqlio_column_decltype(s, 2), nullptr);
  for (int pass = 0; pass < 3; ++pass) {
    SCOPED_TRACE(pass);
    if (pass == 1) run(db, "BEGIN");
    if (pass == 2) {
      run(db, "CREATE TABLE other(x)");
      ASSERT_EQ(sqlio_create_function_v2(db, "f", 0, SQLIO_UTF8, nullptr, null_function, nullptr, nullptr, nullptr),
                SQLIO_OK);  // the statement binds again
    }
    EXPECT_EQ(sqlio_step(s), SQLIO_ROW);
    EXPECT_EQ(sqlio_column_decltype(s, 0), a);
    EXPECT_EQ(sqlio_step(s), SQLIO_ROW);
    EXPECT_EQ(sqlio_step(s), SQLIO_DONE);
    EXPECT_EQ(sqlio_column_decltype(s, 1), b);
    EXPECT_EQ(sqlio_reset(s), SQLIO_OK);
    if (pass == 1) run(db, "COMMIT");
    EXPECT_STREQ(a, "TEXT");
    EXPECT_STREQ(b, "varchar(10)");
  }
  sqlio_finalize(s);
  sqlio_close(db);
}

}  // namespace
