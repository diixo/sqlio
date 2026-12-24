// Named parameters and sqlio_complete against SQLite 3.55.0 (roadmap M5-5;
// FR-API-01): sqlio_bind_parameter_count, _name and _index give what
// sqlite3_bind_parameter_count, _name and _index give for the same SQL, and
// sqlio_complete answers as sqlite3_complete for any text.

#include "sqlio/sqlio.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace {

struct Both {
  sqlite3* theirs = nullptr;
  sqlio_db* ours = nullptr;
  Both() {
    EXPECT_EQ(sqlite3_open(":memory:", &theirs), SQLITE_OK);
    EXPECT_EQ(sqlio_open_v2(":memory:", &ours, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
    EXPECT_EQ(sqlite3_exec(theirs, "CREATE TABLE t(a, b)", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlio_stmt* s = nullptr;
    EXPECT_EQ(sqlio_prepare_v2(ours, "CREATE TABLE t(a, b)", -1, &s, nullptr), SQLIO_OK);
    EXPECT_EQ(sqlio_step(s), SQLIO_DONE);
    sqlio_finalize(s);
  }
  ~Both() {
    sqlite3_close(theirs);
    sqlio_close_v2(ours);
  }
};

std::string or_null(const char* s) { return s == nullptr ? "(null)" : std::string(s); }

// The parameters of `sql` as each engine numbers and names them.
void expect_same_parameters(Both& both, const std::string& sql) {
  SCOPED_TRACE(sql);
  sqlite3_stmt* theirs = nullptr;
  sqlio_stmt* ours = nullptr;
  const int their_rc = sqlite3_prepare_v2(both.theirs, sql.c_str(), -1, &theirs, nullptr);
  const int our_rc = sqlio_prepare_v2(both.ours, sql.c_str(), -1, &ours, nullptr);
  ASSERT_EQ(our_rc, their_rc) << sqlite3_errmsg(both.theirs) << " / " << sqlio_errmsg(both.ours);
  if (their_rc != SQLITE_OK) return;
  const int count = sqlite3_bind_parameter_count(theirs);
  EXPECT_EQ(sqlio_bind_parameter_count(ours), count);
  std::vector<std::string> names;
  for (int i = -1; i <= count + 1; ++i) {
    const std::string name = or_null(sqlite3_bind_parameter_name(theirs, i));
    EXPECT_EQ(or_null(sqlio_bind_parameter_name(ours, i)), name) << "parameter " << i;
    if (name != "(null)") names.push_back(name);
  }
  names.insert(names.end(), {":missing", "a", "?", "?1", ":A", "", "$a::b", "@a"});
  for (const std::string& name : names) {
    EXPECT_EQ(sqlio_bind_parameter_index(ours, name.c_str()), sqlite3_bind_parameter_index(theirs, name.c_str()))
        << "name " << name;
  }
  sqlite3_finalize(theirs);
  sqlio_finalize(ours);
}

TEST(ParametersTest, NumbersAndNamesMatchSqlite) {
  Both both;
  for (const char* sql : {
           "SELECT 1",
           "SELECT ?",
           "SELECT ?, ?, ?",
           "SELECT :a",
           "SELECT @a",
           "SELECT $a",
           "SELECT #a",
           "SELECT :a, :a, :b",
           "SELECT :a, ?, :a, ?",
           "SELECT ?, :a, ?3, :b",
           "SELECT ?2, ?2, ?",
           "SELECT ?5",
           "SELECT ?3, ?1",
           "SELECT ?1, :a, ?1",
           "SELECT :a, ?1",
           "SELECT ?2, :a",
           "SELECT :a, @a, $a, #a",
           "SELECT :A, :a",
           "SELECT $a::b, $a::b(c), $a(x)",
           "SELECT :ab_1, :ab_1, :ab_2",
           "SELECT :é, :é",
           "INSERT INTO t VALUES (:a, :b)",
           "UPDATE t SET a = :x WHERE b = :y AND a = :x",
           "DELETE FROM t WHERE a = @v OR b = $v",
           "SELECT a FROM t WHERE a IN (:p, ?, :p) LIMIT :n OFFSET ?",
           "SELECT ?32766",
           "SELECT ?32767",
           "SELECT ?32766, :a",
           "SELECT ?32765, :a, :b",
           "SELECT ?0",
           "SELECT #1",
       }) {
    expect_same_parameters(both, sql);
  }
}

TEST(ParametersTest, NullArguments) {
  EXPECT_EQ(sqlio_bind_parameter_name(nullptr, 1), nullptr);
  EXPECT_EQ(sqlio_bind_parameter_index(nullptr, ":a"), 0);
  Both both;
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(both.ours, "SELECT :a", -1, &s, nullptr), SQLIO_OK);
  EXPECT_EQ(sqlio_bind_parameter_index(s, nullptr), 0);
  sqlio_finalize(s);
}

TEST(ParametersTest, NamedParametersBindByNumber) {
  Both both;
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(both.ours, "SELECT :a, @b, :a, ?", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_bind_parameter_count(s), 3);
  ASSERT_EQ(sqlio_bind_int64(s, sqlio_bind_parameter_index(s, ":a"), 7), SQLIO_OK);
  ASSERT_EQ(sqlio_bind_int64(s, sqlio_bind_parameter_index(s, "@b"), 8), SQLIO_OK);
  ASSERT_EQ(sqlio_bind_int64(s, 3, 9), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  EXPECT_EQ(sqlio_column_int64(s, 0), 7);
  EXPECT_EQ(sqlio_column_int64(s, 1), 8);
  EXPECT_EQ(sqlio_column_int64(s, 2), 7);
  EXPECT_EQ(sqlio_column_int64(s, 3), 9);
  sqlio_finalize(s);
}

TEST(CompleteTest, FixedCasesMatchSqlite) {
  for (const char* sql : {
           "", ";", " ; ", "SELECT 1", "SELECT 1;", "SELECT 1; ", "SELECT 1;\n", "SELECT 1; SELECT", "SELECT ';'",
           "SELECT ';';", "SELECT \"a;\";", "SELECT [a;];", "SELECT `a;`;", "SELECT 'unterminated;",
           "SELECT 1; -- comment", "SELECT 1 -- comment;", "SELECT 1; /* c */", "SELECT 1; /* unterminated",
           "SELECT 1 /* ; */", "SELECT 1 /* ; */;", "-- only a comment", "-- c\n;", "/* c */ ;", "SELECT 1;\v",
           "CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1; END;",
           "CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1;",
           "CREATE TRIGGER x AFTER INSERT ON t BEGIN SELECT 1; END",
           "CREATE TEMP TRIGGER x AFTER INSERT ON t BEGIN SELECT 1; END;",
           "CREATE TEMPORARY TRIGGER x BEGIN SELECT 1; END ;",
           "create trigger x begin select 1; end;", "CREATE TABLE t(a);", "CREATE TABLE trigger(a);",
           "EXPLAIN SELECT 1;", "EXPLAIN CREATE TRIGGER x BEGIN SELECT 1; END;", "EXPLAIN", "END;", "trigger;",
           "CREATE TRIGGER x BEGIN SELECT 'END;'; END;", "CREATE TRIGGER x BEGIN SELECT 1; END; SELECT 2;",
           "SELECT 1;;", "\xc3\xa9;", "SELECT :a;", "SELECT 1 - - 1;", "SELECT 4/2;",
           "CREATE TRIGGER x BEGIN SELECT 1; END x;", "CREATE TRIGGER x BEGIN SELECT 1; END 1;",
           "CREATE TRIGGER x BEGIN SELECT 1; END; END;", "CREATE TRIGGER x BEGIN SELECT 1; ; END ;",
           "CREATE TRIGGER x BEGIN SELECT 1; END explain;", "CREATE TEMP x;", "CREATE x;", "EXPLAIN x;",
           "CREATE TEMP TRIGGER x BEGIN SELECT 1;", "CREATE TEMPORARY TRIGGER x BEGIN SELECT 1;",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_EQ(sqlio_complete(sql), sqlite3_complete(sql));
  }
  EXPECT_EQ(sqlio_complete(nullptr), 0);
}

TEST(CompleteTest, RandomTextsMatchSqlite) {
  // Texts made of the pieces the state machine reacts to.
  const std::vector<std::string> pieces = {
      ";", " ", "\n", "\t", "\r", "\f", "\v", "'", "\"", "`", "[", "]", "/*", "*/", "*", "/", "--", "-",
      "create", "CREATE", "temp", "TEMPORARY", "trigger", "Trigger", "end", "END", "explain", "select", "x",
      "1", "$a", "_", "(", ")", "\xc3\xa9", "createx", "ends",
  };
  std::mt19937 rng(20261224);
  for (int i = 0; i < 20000; ++i) {
    std::string sql = rng() % 3 == 0 ? "CREATE TRIGGER x BEGIN " : "";  // reach the trigger states often
    const int n = static_cast<int>(rng() % 12);
    for (int j = 0; j < n; ++j) sql += pieces[rng() % pieces.size()];
    SCOPED_TRACE(sql);
    ASSERT_EQ(sqlio_complete(sql.c_str()), sqlite3_complete(sql.c_str()));
  }
}

}  // namespace
