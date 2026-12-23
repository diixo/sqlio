// The planner and executor (roadmap M4-7), compared with SQLite 3.55.0 on
// the same data: two copies of one file SQLite wrote, one for each engine,
// get the same statements; results (typed values, in order under ORDER BY,
// as multisets otherwise), error classes, change counts and the tables'
// contents after every write must agree. Then what SQLite cannot show:
// what a statement reads (and so validates), statement atomicity,
// interrupts, sqlite_schema as a transaction sees it.

#include "exec/executor.h"

#include "exec/planner.h"

#include "format/sqlite_codec.h"
#include "sql/binder.h"
#include "sql/parser.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "transaction/bind_table.h"
#include "transaction/database.h"
#include "vfs/os_vfs.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace exec {
namespace {

using sqlite_format::Value;
using test_support::TempDir;

const char* const kSchema =
    "CREATE TABLE t(id INTEGER PRIMARY KEY, a, b TEXT, c NUMERIC, d REAL, e TEXT COLLATE NOCASE, f INT COLLATE RTRIM);"
    "CREATE TABLE n(x, y);";

// Rows of every storage class, mixed across columns.
std::string data_sql() {
  const std::vector<std::string> values = {"NULL", "1", "-2", "3.5", "'1'", "'01'", "'abc'", "'ABC'", "'abc '",
                                           "x'61'", "2.0", "'2.0'", "9223372036854775807", "'b'", "0", "''"};
  std::mt19937_64 rng(77);
  std::string sql;
  for (int id = 1; id <= 40; ++id) {
    sql += "INSERT INTO t VALUES (" + std::to_string(id * 2);
    for (int c = 0; c < 6; ++c) sql += ", " + values[rng() % values.size()];
    sql += ");";
    const std::string x = values[rng() % values.size()];
    const std::string y = values[rng() % values.size()];
    sql += "INSERT INTO n VALUES (" + x + ", " + y + ");";
  }
  return sql;
}

struct Outcome {
  StatusCode code = StatusCode::kOk;
  std::string message;
  std::vector<std::vector<Value>> rows;
  std::int64_t changes = 0;
};

bool same_value(const Value& a, const Value& b) {
  if (a.type != b.type) return false;
  switch (a.type) {
    case Value::Type::kInteger: return a.integer == b.integer;
    case Value::Type::kReal: return a.real == b.real || (a.real != a.real && b.real != b.real);
    case Value::Type::kNull: return true;
    default: return a.bytes == b.bytes;
  }
}

bool same_rows(const std::vector<Value>& a, const std::vector<Value>& b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!same_value(a[i], b[i])) return false;
  }
  return true;
}

std::string show(const std::vector<std::vector<Value>>& rows) {
  std::string out;
  for (const auto& row : rows) {
    out += "(";
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i > 0) out += ", ";
      const Value& v = row[i];
      switch (v.type) {
        case Value::Type::kNull: out += "NULL"; break;
        case Value::Type::kInteger: out += std::to_string(v.integer); break;
        case Value::Type::kReal: out += std::to_string(v.real) + "r"; break;
        case Value::Type::kText: out += "'" + v.bytes + "'"; break;
        default: out += "x'" + v.bytes + "'"; break;
      }
    }
    out += ") ";
  }
  return out;
}

// SQLite's engine.
class Theirs {
 public:
  explicit Theirs(const std::string& path) {
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) std::abort();
  }
  ~Theirs() { sqlite3_close(db_); }
  Theirs(const Theirs&) = delete;
  Theirs& operator=(const Theirs&) = delete;

  Outcome run(const std::string& text, const std::vector<Value>& parameters = {}) {
    Outcome o;
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(db_, text.c_str(), -1, &stmt, nullptr);
    if (rc == SQLITE_OK) {
      for (std::size_t i = 0; i < parameters.size(); ++i) bind(stmt, static_cast<int>(i + 1), parameters[i]);
      while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::vector<Value> row;
        for (int c = 0; c < sqlite3_column_count(stmt); ++c) row.push_back(column(stmt, c));
        o.rows.push_back(std::move(row));
      }
      if (rc == SQLITE_DONE) rc = SQLITE_OK;
    }
    if (rc != SQLITE_OK) {
      o.message = sqlite3_errmsg(db_);
      switch (sqlite3_errcode(db_) & 0xff) {
        case SQLITE_MISMATCH: o.code = StatusCode::kMismatch; break;
        case SQLITE_CONSTRAINT: o.code = StatusCode::kConstraint; break;
        default: o.code = StatusCode::kError; break;
      }
      o.rows.clear();
    } else {
      o.changes = sqlite3_changes64(db_);
    }
    sqlite3_finalize(stmt);
    return o;
  }

 private:
  static void bind(sqlite3_stmt* stmt, int i, const Value& v) {
    switch (v.type) {
      case Value::Type::kNull: sqlite3_bind_null(stmt, i); break;
      case Value::Type::kInteger: sqlite3_bind_int64(stmt, i, v.integer); break;
      case Value::Type::kReal: sqlite3_bind_double(stmt, i, v.real); break;
      case Value::Type::kText: sqlite3_bind_text(stmt, i, v.bytes.data(), static_cast<int>(v.bytes.size()), SQLITE_TRANSIENT); break;
      default: sqlite3_bind_blob(stmt, i, v.bytes.data(), static_cast<int>(v.bytes.size()), SQLITE_TRANSIENT); break;
    }
  }
  static Value column(sqlite3_stmt* stmt, int c) {
    switch (sqlite3_column_type(stmt, c)) {
      case SQLITE_INTEGER: return Value::of_integer(sqlite3_column_int64(stmt, c));
      case SQLITE_FLOAT: return Value::of_real(sqlite3_column_double(stmt, c));
      case SQLITE_TEXT:
        return Value::of_text(std::string(reinterpret_cast<const char*>(sqlite3_column_text(stmt, c)),
                                          static_cast<std::size_t>(sqlite3_column_bytes(stmt, c))));
      case SQLITE_BLOB: {
        const char* p = static_cast<const char*>(sqlite3_column_blob(stmt, c));
        return Value::of_blob(std::string(p == nullptr ? "" : p, static_cast<std::size_t>(sqlite3_column_bytes(stmt, c))));
      }
      default: return Value::null();
    }
  }
  sqlite3* db_ = nullptr;
};

// sqlite-mt's engine: each statement in a transaction of its own
// (committed if it succeeds), or in `txn` when given.
class Ours {
 public:
  explicit Ours(const std::string& path) : db_(std::move(Database::open(vfs_, path)).value()) {}

  Database& db() { return *db_; }

  Outcome run(const std::string& text, const std::vector<Value>& parameters = {}, Transaction* txn = nullptr,
              const std::atomic<bool>* interrupted = nullptr) {
    std::unique_ptr<Transaction> own;
    if (txn == nullptr) {
      own = db_->manager().begin();
      txn = own.get();
    }
    Outcome o = execute(text, parameters, *txn, interrupted);
    if (own) {
      if (o.code == StatusCode::kOk) {
        const Status committed = db_->manager().commit(*own);
        if (!committed.ok()) {
          o.code = committed.code();
          o.message = committed.to_string();
        }
      } else {
        db_->manager().rollback(*own);
      }
    }
    return o;
  }

 private:
  Outcome execute(const std::string& text, const std::vector<Value>& parameters, Transaction& txn,
                  const std::atomic<bool>* interrupted) {
    Outcome o;
    const sql::ParseResult parsed = sql::parse_statement(text);
    const auto fail = [&o](const Status& s) {
      o.code = s.code();
      o.message = s.to_string();
      o.rows.clear();
      return o;
    };
    if (!parsed.status.ok()) return fail(parsed.status);
    Result<sql::BoundStatement> bound = sql::bind_statement(parsed.statement, text, table_lookup(*db_, txn));
    if (!bound.ok()) return fail(bound.status());
    Context c;
    c.db = db_.get();
    c.txn = &txn;
    c.statement = &parsed.statement;
    c.bound = &bound.value();
    c.parameters = &parameters;
    c.interrupted = interrupted;
    if (parsed.statement.kind == sql::StatementKind::kSelect) {
      Result<std::unique_ptr<Query>> query = run_select(c);
      if (!query.ok()) return fail(query.status());
      for (;;) {
        std::vector<Value> row;
        Result<bool> found = query.value()->next(&row);
        if (!found.ok()) return fail(found.status());
        if (!found.value()) break;
        o.rows.push_back(std::move(row));
      }
      return o;
    }
    WriteResult written;
    const Status status = run_write(c, &written);
    if (!status.ok()) return fail(status);
    o.changes = written.changes;
    return o;
  }

  OsVfs vfs_;
  std::unique_ptr<Database> db_;
};

// Two copies of one file, one per engine.
class Pair {
 public:
  explicit Pair(const std::string& extra = std::string()) {
    const std::string theirs = dir_.file("theirs.db");
    const std::string ours = dir_.file("ours.db");
    {
      test_support::OracleDb db(theirs);
      db.exec(std::string(kSchema) + data_sql() + extra);
    }
    std::filesystem::copy_file(theirs, ours);
    theirs_ = std::make_unique<Theirs>(theirs);
    ours_ = std::make_unique<Ours>(ours);
  }
  Theirs& theirs() { return *theirs_; }
  Ours& ours() { return *ours_; }

  // Texts both ran, both refused with one class, and we left UNSUPPORTED.
  int both_ok = 0;
  int both_failed = 0;
  int unsupported = 0;

  // One text on both; false on a difference.
  bool same(const std::string& text, const std::vector<Value>& parameters = {}) {
    const Outcome t = theirs_->run(text, parameters);
    const Outcome o = ours_->run(text, parameters);
    if (o.code == StatusCode::kUnsupported) ++unsupported;
    if (o.code == StatusCode::kOk && t.code == StatusCode::kOk) ++both_ok;
    if (o.code == t.code && o.code != StatusCode::kOk) ++both_failed;
    if (t.code != StatusCode::kOk || o.code != StatusCode::kOk) {
      if (o.code == StatusCode::kUnsupported && t.code != StatusCode::kOk) return true;
      if (o.code == StatusCode::kUnsupported && t.code == StatusCode::kOk) {
        ADD_FAILURE() << "SQLite runs it, we say UNSUPPORTED (" << o.message << "): " << text;
        return false;
      }
      EXPECT_EQ(status_code_name(o.code), status_code_name(t.code))
          << text << "\n  SQLite: " << t.message << "\n  ours: " << o.message;
      return o.code == t.code;
    }
    // sqlite3_changes keeps the last write's count through a SELECT.
    const bool writes = text.rfind("SELECT", 0) != 0;
    if (writes && o.changes != t.changes) {
      ADD_FAILURE() << "changes " << o.changes << " vs SQLite's " << t.changes << ": " << text;
      return false;
    }
    std::vector<std::vector<Value>> ours_rows = o.rows;
    std::vector<std::vector<Value>> theirs_rows = t.rows;
    const bool ordered = text.find("ORDER BY") != std::string::npos;
    if (!ordered) {
      const auto by_text = [](const std::vector<Value>& a, const std::vector<Value>& b) {
        return show({a}) < show({b});
      };
      std::sort(ours_rows.begin(), ours_rows.end(), by_text);
      std::sort(theirs_rows.begin(), theirs_rows.end(), by_text);
    }
    bool equal = ours_rows.size() == theirs_rows.size();
    for (std::size_t i = 0; equal && i < ours_rows.size(); ++i) equal = same_rows(ours_rows[i], theirs_rows[i]);
    EXPECT_TRUE(equal) << text << "\n  SQLite: " << show(t.rows) << "\n  ours:   " << show(o.rows);
    return equal;
  }

  // The tables' contents agree (n's rowids may differ: spec §9).
  bool same_contents() {
    return same("SELECT id, a, b, c, d, e, f FROM t ORDER BY id") && same("SELECT x, y FROM n");
  }

 private:
  TempDir dir_;
  std::unique_ptr<Theirs> theirs_;
  std::unique_ptr<Ours> ours_;
};

// --- Hand-written cases ------------------------------------------------------------------------

TEST(ExecutorTest, SelectsGiveSqlitesRows) {
  Pair p("INSERT INTO t(id, d) VALUES (999, 9007199254740992.0);");
  const std::vector<std::string> cases = {
      "SELECT * FROM t", "SELECT id, a, b FROM t WHERE id = 4", "SELECT * FROM t WHERE id > 70",
      "SELECT * FROM t WHERE id < 10 OR id > 75", "SELECT * FROM t WHERE id BETWEEN 10 AND 20",
      "SELECT * FROM t WHERE id >= 10.5 AND id <= '20'", "SELECT * FROM t WHERE id = '6'", "SELECT * FROM t WHERE id = 6.0",
      "SELECT * FROM t WHERE id = 6.5", "SELECT * FROM t WHERE id > 'a'", "SELECT * FROM t WHERE id < 'a'",
      "SELECT * FROM t WHERE id = NULL", "SELECT * FROM t WHERE rowid > 9223372036854775807",
      "SELECT * FROM t WHERE id < -9223372036854775808", "SELECT * FROM t WHERE id > 1e30", "SELECT * FROM t WHERE id < 1e30",
      "SELECT * FROM t WHERE a = 1", "SELECT * FROM t WHERE b = 1", "SELECT * FROM t WHERE c = '1'",
      "SELECT * FROM t WHERE d > 1", "SELECT * FROM t WHERE e = 'ABC'", "SELECT * FROM t WHERE f = 'abc'",
      "SELECT * FROM t WHERE a IN (1, '1', 2.0)", "SELECT * FROM t WHERE c IN (1, '1', 2.0, 'abc')",
      "SELECT * FROM t WHERE d IN ('1', 2, '3.5')", "SELECT * FROM t WHERE b IN (1, 2, 3)", "SELECT * FROM t WHERE e IN ('abc', 'b', 'x')",
      "SELECT * FROM t WHERE a NOT IN (1, NULL, 3)", "SELECT * FROM t WHERE a IN (1, b)",
      "SELECT a + 1, b || 'x', c * 2, -d, typeof(e), length(f) FROM t", "SELECT abs(a), round(d, 1), upper(e) FROM t",
      "SELECT coalesce(a, b, 'none'), ifnull(c, 0), nullif(e, 'abc') FROM t", "SELECT * FROM t WHERE e LIKE 'a%'",
      "SELECT CASE a WHEN 1 THEN 'one' WHEN 'abc' THEN 'abc' ELSE 'other' END FROM t",
      "SELECT CASE WHEN a > 1 THEN 1 END, a IS NULL, a IS TRUE, b IS NOT FALSE FROM t",
      // IS [NOT] DISTINCT FROM, the substring alias (from the Gate M4 audit).
      "SELECT a IS DISTINCT FROM b, a IS NOT DISTINCT FROM b, NULL IS DISTINCT FROM a FROM t",
      "SELECT id FROM t WHERE e IS NOT DISTINCT FROM 'abc'", "SELECT substring(e, 2), substring(e, -2, 1) FROM t",
      "SELECT * FROM t ORDER BY a, id", "SELECT * FROM t ORDER BY a DESC, id", "SELECT * FROM t ORDER BY e, id",
      "SELECT * FROM t ORDER BY f DESC, id", "SELECT * FROM t ORDER BY b COLLATE nocase, id",
      "SELECT * FROM t ORDER BY a NULLS LAST, id", "SELECT * FROM t ORDER BY a DESC NULLS FIRST, id",
      "SELECT a AS z, id FROM t ORDER BY z, 2", "SELECT e, id FROM t ORDER BY 1 COLLATE binary, 2",
      "SELECT * FROM t ORDER BY id LIMIT 5", "SELECT * FROM t ORDER BY id LIMIT 5 OFFSET 3", "SELECT * FROM t ORDER BY id LIMIT 3, 5",
      "SELECT * FROM t ORDER BY id LIMIT -1 OFFSET 38", "SELECT * FROM t ORDER BY id LIMIT 2 OFFSET -5",
      "SELECT id FROM t WHERE d IN ('9007199254740993', 1, 2)", "SELECT id FROM t WHERE d IN ('9007199254740993', 1)",
      "SELECT * FROM t LIMIT 5 OFFSET 3", "SELECT * FROM t LIMIT 2, 3", "SELECT * FROM t LIMIT -7 OFFSET 39",
      "SELECT * FROM t LIMIT 0", "SELECT * FROM t LIMIT '3'", "SELECT * FROM t LIMIT 2.0", "SELECT * FROM t LIMIT 2.5",
      "SELECT * FROM t LIMIT 'x'", "SELECT * FROM t LIMIT NULL", "SELECT * FROM t LIMIT 1 OFFSET 'x'",
      "SELECT 1 + 1", "SELECT 1 WHERE 0", "SELECT 1 LIMIT 0", "SELECT 9223372036854775807 + 1, -9223372036854775808",
      "SELECT 9223372036854775808, -9223372036854775809, 0x10, -0x10", "SELECT abs(-9223372036854775808)",
      "SELECT abs(a) FROM t WHERE 0", "SELECT x, y FROM n WHERE x = y", "SELECT x FROM n ORDER BY x, y, rowid",
      "SELECT ?1 + 1, ?2, typeof(?3)", "SELECT * FROM t WHERE id = ?1", "SELECT ?4, typeof(?9)",
      // What is not needed is not evaluated (abs overflows if it is).
      "SELECT ?1 = 9 AND abs(-9223372036854775808)", "SELECT ?1 = 8 OR abs(-9223372036854775808)",
      "SELECT ?1 BETWEEN 9 AND abs(-9223372036854775808)", "SELECT coalesce(?1, abs(-9223372036854775808))",
      "SELECT ifnull(?1, abs(-9223372036854775808))", "SELECT CASE ?1 WHEN 8 THEN 1 ELSE abs(-9223372036854775808) END",
      "SELECT CASE WHEN ?1 = 8 THEN 1 ELSE abs(-9223372036854775808) END", "SELECT ?1 IN (8, abs(-9223372036854775808))",
      "SELECT ?1 = 8 AND abs(-9223372036854775808)", "SELECT coalesce(?3, abs(-9223372036854775808))",
      "SELECT ?1 IN (1, 2, 8, abs(-9223372036854775808))",
      "SELECT a FROM t WHERE ?1 = 9 AND abs(-9223372036854775808)", "SELECT a FROM t WHERE ?1 = 8 OR abs(-9223372036854775808)",
      "SELECT a FROM t WHERE id < 0 AND abs(-9223372036854775808) = 1", "SELECT a FROM t WHERE id > abs(-9223372036854775808)",
      "SELECT a FROM t WHERE ?1 BETWEEN 9 AND abs(-9223372036854775808)",
      "SELECT CASE WHEN ?1 = 9 AND abs(-9223372036854775808) THEN 1 ELSE 0 END",
      "SELECT a FROM t WHERE NOT (?1 = 8 OR abs(-9223372036854775808))",
      "SELECT a FROM t WHERE a = 'none' AND abs(-9223372036854775808 + id - id) = 1",
      // NULL under NOT, as jumps keep it apart from false.
      "SELECT id FROM t WHERE a NOT BETWEEN 1 AND 5", "SELECT id FROM t WHERE NOT (a = 1 AND b = '1')",
      "SELECT id FROM t WHERE NOT (a = 1 OR c = 1)", "SELECT id FROM t WHERE NOT NOT (a = 1 AND b IS NULL)",
      "SELECT id, CASE WHEN NOT (a > 0 AND b > 0) THEN 1 ELSE 0 END FROM t",
      "SELECT id FROM t WHERE (a = 1 AND b > 0) IS FALSE", "SELECT id FROM t WHERE (a = 1 OR b > 0) IS NOT TRUE",
      "SELECT id FROM t WHERE NOT ((a = 1 OR c > 0) IS NOT FALSE)",
      // AND and OR with an operand always true or false (sqlite3ExprSimplifiedAndOr).
      "SELECT abs(a + id - id) IN () FROM t WHERE id = 2", "SELECT ?3 AND 0, 0 AND ?3, ?3 OR 1, ?3 AND 1, ?3 OR 0, ?3 AND true",
      "SELECT abs(-9223372036854775808 + ?1 - ?1) AND 0", "SELECT abs(-9223372036854775808 + ?1 - ?1) OR 1",
      "SELECT a FROM t WHERE abs(-9223372036854775808 + id - id) OR 1",
      "SELECT 0 AS z, a FROM t WHERE abs(-9223372036854775808 + id - id) AND z",
      "SELECT 1 AS z, a FROM t WHERE abs(-9223372036854775808 + id - id) OR z",
      // LIMIT 0 stops before OFFSET and before reading.
      "SELECT * FROM t LIMIT 0 OFFSET 'x'", "SELECT abs(-9223372036854775808 + id - id) FROM t ORDER BY 1 LIMIT 0",
      "SELECT * FROM t LIMIT ?1 - 8 OFFSET 'x'",
      // IN: every element even for a NULL left operand; a lookup's values first.
      "SELECT ?3 IN (1, abs(-9223372036854775808 + ?1 - ?1))", "SELECT ?3 IN (1, 2, abs(-9223372036854775808 + ?1 - ?1))",
      // Hexadecimal literals SQLite refuses.
      "SELECT 0x10000000000000000", "SELECT -0x8000000000000000", "SELECT 0x8000000000000000, -0x7fffffffffffffff",
      // Only the rowid bounds SQLite seeks with are evaluated before the rows.
      "SELECT a FROM t WHERE id = 1 AND id < abs(-9223372036854775808 + ?1 - ?1)",
      "SELECT a FROM t WHERE id = 3 AND id > abs(-9223372036854775808 + ?1 - ?1)",
  };
  for (const std::string& text : cases) p.same(text, {Value::of_integer(8), Value::of_text("x"), Value::null()});
  EXPECT_GT(p.both_ok, 60);
  EXPECT_EQ(p.unsupported, 0);
}

TEST(ExecutorTest, WritesChangeTheTablesAsInSqlite) {
  Pair p;
  const std::vector<std::string> cases = {
      "INSERT INTO t VALUES (1, 'a', 'b', 'c', 'd', 'e', 'f')", "INSERT INTO t VALUES (1, 'dup', 0, 0, 0, 0, 0)",
      "INSERT INTO t(id, a) VALUES ('3', 1)", "INSERT INTO t(id, a) VALUES (5.0, 1)", "INSERT INTO t(id, a) VALUES (7.5, 1)",
      "INSERT INTO t(id, a) VALUES ('x', 1)", "INSERT INTO t(id, b, c, d) VALUES (9, 1, '2', '3')",
      "INSERT INTO t(id, b, c, d) VALUES (11, 1.5, '2.0', 4), (13, x'01', 'abc', 'abc')",
      "INSERT INTO t VALUES (15, 1, 1, 1, 1, 1, 1), (2, 1, 1, 1, 1, 1, 1)", "INSERT INTO t(rowid, a) VALUES (17, 'r')",
      "INSERT INTO t SELECT id + 1000, a, b, c, d, e, f FROM t WHERE id < 20", "INSERT INTO n VALUES (1, 2)",
      "INSERT INTO n SELECT a, b FROM t WHERE id < 10", "INSERT INTO n DEFAULT VALUES", "INSERT INTO n(rowid, x) VALUES (1, 1)",
      "UPDATE t SET a = 'u' WHERE id = 4", "UPDATE t SET b = c, c = b WHERE id > 60", "UPDATE t SET d = '7' WHERE id < 10",
      "UPDATE t SET id = id + 1 WHERE id = 6", "UPDATE t SET id = 8 WHERE id = 10", "UPDATE t SET id = NULL WHERE id = 12",
      "UPDATE t SET id = 'x' WHERE id = 12", "UPDATE t SET id = id - 1 WHERE id BETWEEN 20 AND 30",
      "UPDATE t SET id = id + 2 WHERE id BETWEEN 40 AND 50", "UPDATE t SET a = a || a", "UPDATE n SET y = x WHERE y IS NULL",
      "UPDATE t SET a = abs(-9223372036854775808) WHERE id = 14", "UPDATE t SET a = 1 WHERE 0",
      "UPDATE t SET a = abs(-9223372036854775808 + id - id), id = 'x' WHERE id = 18",
      "INSERT INTO t(id, a) VALUES (20, 0), (21, abs(-9223372036854775808))",
      "INSERT INTO n SELECT x, abs(-9223372036854775808 + rowid - rowid) FROM n WHERE rowid > 1000",
      "DELETE FROM t WHERE NOT (a = 1 AND b = '1')", "INSERT INTO n SELECT x, y FROM n",
      "DELETE FROM t WHERE id = 16", "DELETE FROM t WHERE a = 1", "DELETE FROM t WHERE id > 1000", "DELETE FROM n WHERE x IS NULL",
      "DELETE FROM t WHERE id BETWEEN 60 AND 64",
  };
  for (const std::string& text : cases) {
    p.same(text);
    if (!p.same_contents()) break;
  }
  EXPECT_GT(p.both_failed, 8) << "constraint and mismatch errors";
  EXPECT_EQ(p.unsupported, 0);
}

// A statement decodes only the columns it reads (M4.5-6): each column here
// is read in one place only (the result, WHERE, ORDER BY, a function, `*`,
// a copy by INSERT ... SELECT, the old row an UPDATE rewrites), and the
// results and tables equal SQLite's.
TEST(ExecutorTest, EachColumnIsThereForWhatReadsIt) {
  Pair p;
  const std::vector<std::string> reads = {
      "SELECT f FROM t", "SELECT id FROM t WHERE e = 'abc'", "SELECT id FROM t ORDER BY d, id",
      "SELECT id, typeof(c), length(b) FROM t", "SELECT a AS z FROM t ORDER BY z, id", "SELECT * FROM t WHERE id > 60",
      "SELECT id FROM t WHERE id BETWEEN 10 AND 30 ORDER BY f DESC, id LIMIT 3", "SELECT rowid, id FROM t WHERE b IS NULL",
      "SELECT x FROM n WHERE y = 1",
  };
  for (const std::string& text : reads) p.same(text);
  const std::vector<std::string> writes = {
      "INSERT INTO t SELECT * FROM t WHERE id < 10 AND 0", "INSERT INTO t SELECT id + 500, a, b, c, d, e, f FROM t WHERE c = 1",
      "INSERT INTO n SELECT f, e FROM t WHERE id < 20", "INSERT INTO n SELECT * FROM n WHERE x IS NOT NULL",
      "UPDATE t SET a = 'u' WHERE f IS NOT NULL",
      "UPDATE t SET b = 1 WHERE id = 8", "DELETE FROM t WHERE e = 'abc'",
  };
  for (const std::string& text : writes) {
    p.same(text);
    ASSERT_TRUE(p.same_contents()) << text;
  }
  EXPECT_EQ(p.unsupported, 0);
}

// The planner's ranges, exactly: the rows that can match and no more, so
// that a statement reads (and validates) only those.
TEST(ExecutorTest, ThePlannerReadsOnlyTheRowsThatCanMatch) {
  sql::BindTable t;
  t.name = "t";
  t.columns = {sql::BindColumn{"id", sql::Affinity::kInteger, "BINARY", false},
               sql::BindColumn{"a", sql::Affinity::kBlob, "BINARY", false}};
  t.rowid_alias = 0;
  const sql::TableLookup lookup = [&t](const std::string&) { return Result<std::optional<sql::BindTable>>(t); };
  const std::vector<Value> parameters = {Value::of_integer(8)};
  const auto planned = [&](const std::string& where) {
    const std::string text = "SELECT a FROM t WHERE " + where;
    const sql::ParseResult parsed = sql::parse_statement(text);
    if (!parsed.status.ok()) throw std::runtime_error(text);
    const Result<sql::BoundStatement> bound = sql::bind_statement(parsed.statement, text, lookup);
    if (!bound.ok()) throw std::runtime_error(text);
    Evaluator evaluator(parsed.statement, bound.value(), parameters, &bound.value().select.results);
    const Result<Access> access =
        plan_access(parsed.statement, bound.value(), &bound.value().select.results, bound.value().select.where, evaluator);
    if (!access.ok()) throw std::runtime_error(text);
    return access.value();
  };
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  struct Case {
    const char* where;
    bool empty;
    std::int64_t low;
    std::int64_t high;
  };
  const std::vector<Case> cases = {
      {"id = 5", false, 5, 5}, {"id < 10", false, kMin, 9}, {"id <= 10", false, kMin, 10}, {"id > 5", false, 6, kMax},
      {"id >= 5", false, 5, kMax}, {"5 < id", false, 6, kMax}, {"10 >= id", false, kMin, 10}, {"id > 5.5", false, 6, kMax},
      {"id < 5.5", false, kMin, 5}, {"id >= 5.5", false, 6, kMax}, {"id <= 5.5", false, kMin, 5}, {"id = 5.5", true, 0, 0},
      {"id = 5.0", false, 5, 5}, {"id = '7'", false, 7, 7}, {"id > 'a'", true, 0, 0}, {"id >= 'a'", true, 0, 0},
      {"id < 'a'", false, kMin, kMax}, {"id = NULL", true, 0, 0}, {"id < NULL", true, 0, 0},
      {"id BETWEEN 3 AND 7", false, 3, 7}, {"id > 3 AND id < 7 AND a = 1", false, 4, 6}, {"id > 7 AND id < 3", true, 0, 0},
      {"0", true, 0, 0}, {"?1 = 8 AND id > 1", false, 2, kMax}, {"?1 = 9", true, 0, 0}, {"a = 1", false, kMin, kMax},
      {"id > a", false, kMin, kMax}, {"id < -9223372036854775808", true, 0, 0}, {"id > 9223372036854775807", true, 0, 0},
      {"id > 1e30", true, 0, 0}, {"id < 1e30", false, kMin, kMax}, {"id > -1e30", false, kMin, kMax}, {"id = ?1", false, 8, 8},
      {"id IN (1, 2)", false, kMin, kMax}, {"id > 3 OR id < 1", false, kMin, kMax},
  };
  for (const Case& c : cases) {
    const Access a = planned(c.where);
    EXPECT_EQ(a.empty, c.empty) << c.where;
    if (!c.empty && !a.empty) {
      EXPECT_EQ(a.low, c.low) << c.where;
      EXPECT_EQ(a.high, c.high) << c.where;
    }
  }
}

// --- Generated statements ----------------------------------------------------------------------

// Every random part is drawn in a statement of its own (reproducible).
class Generator {
 public:
  explicit Generator(std::uint64_t seed) : rng_(seed) {}

  std::string statement() {
    switch (below(6)) {
      case 0: return insert();
      case 1: return update();
      case 2: return remove();
      default: return select();
    }
  }

 private:
  unsigned below(unsigned n) { return static_cast<unsigned>(rng_() % n); }
  std::string pick(const std::vector<std::string>& o) { return o[below(static_cast<unsigned>(o.size()))]; }

  std::string value() {
    return pick({"NULL", "1", "2", "-1", "2.5", "'1'", "'2.5'", "'abc'", "'ABC'", "'abc '", "x'61'", "0", "''", "?1", "?2"});
  }
  std::string column() { return pick({"a", "b", "c", "d", "e", "f", "id"}); }

  std::string predicate(int depth) {
    if (depth <= 0 || below(3) == 0) {
      std::string s = column();
      switch (below(6)) {
        case 0: s += " IS NULL"; return s;
        case 1:
          s += " IN (" + value();
          s += ", " + value();
          s += ", " + value();
          return s + ")";
        case 2:
          s += pick({" BETWEEN ", " NOT BETWEEN "});
          s += value();
          s += " AND " + value();
          return s;
        default:
          s += " " + pick({"=", "<", ">=", "<>", "IS", "IS NOT"}) + " ";
          s += below(4) == 0 ? column() : value();
          return s;
      }
    }
    if (below(4) == 0) {
      std::string s = "NOT (" + predicate(depth - 1);
      return s + ")";
    }
    std::string s = predicate(depth - 1);
    s += pick({" AND ", " OR "});
    s += predicate(depth - 1);
    return s;
  }

  std::string expression() {
    switch (below(5)) {
      case 0: {
        std::string s = column();
        s += " " + pick({"+", "-", "*", "||"}) + " ";
        return s + value();
      }
      case 1: return pick({"abs", "typeof", "length", "upper", "lower"}) + "(" + column() + ")";
      case 2: {
        std::string s = "coalesce(" + column();
        return s + ", " + value() + ")";
      }
      default: return column();
    }
  }

  std::string select() {
    std::string s = "SELECT ";
    s += below(3) == 0 ? std::string("*") : expression() + ", " + expression() + ", id";
    s += " FROM t";
    if (below(4) != 0) s += " WHERE " + predicate(2);
    if (below(2) == 0) {
      s += " ORDER BY " + pick({"a", "b", "c", "d", "e", "f", "e COLLATE binary", "f COLLATE nocase", "b COLLATE rtrim"});
      s += pick({"", " DESC", " NULLS LAST", " DESC NULLS FIRST"});
      s += ", id";  // a total order
      if (below(3) == 0) {
        s += " LIMIT " + std::to_string(below(10));
        s += " OFFSET " + std::to_string(below(5));
      }
    }
    return s;
  }

  std::string insert() {
    std::string s = "INSERT INTO t(id, a, b, c, d, e, f) VALUES (" + pick({"'5'", "7", "100", "101", "2.0", "3.5", "'x'", "4"});
    for (int i = 0; i < 6; ++i) s += ", " + value();
    return s + ")";
  }

  std::string update() {
    std::string s = "UPDATE t SET ";
    s += column();
    s += " = " + pick({value(), expression()});
    if (below(3) != 0) s += " WHERE " + predicate(1);
    return s;
  }

  std::string remove() { return "DELETE FROM t WHERE " + predicate(1); }

  std::mt19937_64 rng_;
};

TEST(ExecutorTest, GeneratedStatementsMatchSqlite) {
  Pair p;
  Generator gen(71);
  int failures = 0;
  for (int i = 0; i < 1500 && failures < 5; ++i) {
    const std::string text = gen.statement();
    if (!p.same(text, {Value::of_integer(2), Value::of_text("abc")})) ++failures;
    if (text.rfind("SELECT", 0) != 0 && !p.same_contents()) ++failures;
  }
  std::cout << "[ executor ] both ran " << p.both_ok << ", both refused " << p.both_failed << ", UNSUPPORTED "
            << p.unsupported << "\n";
  EXPECT_GT(p.both_ok, 2000);
  EXPECT_GT(p.both_failed, 20);
  EXPECT_EQ(p.unsupported, 0);
}

// A taken rowid is SQLITE_CONSTRAINT_PRIMARYKEY with an INTEGER PRIMARY KEY,
// SQLITE_CONSTRAINT_ROWID without (sqlite3RowidConstraint).
TEST(ExecutorTest, TakenRowidsAreTheirConstraintKind) {
  sqlite3* raw = nullptr;
  TempDir dir;
  const std::string path = dir.file("kinds.db");
  ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
  sqlite3_exec(raw, "CREATE TABLE t(id INTEGER PRIMARY KEY, a); CREATE TABLE n(x); INSERT INTO t VALUES (1, 1);"
               "INSERT INTO n(rowid, x) VALUES (1, 1);", nullptr, nullptr, nullptr);
  EXPECT_NE(sqlite3_exec(raw, "INSERT INTO t VALUES (1, 2)", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_extended_errcode(raw), SQLITE_CONSTRAINT_PRIMARYKEY);
  EXPECT_NE(sqlite3_exec(raw, "INSERT INTO n(rowid, x) VALUES (1, 2)", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_EQ(sqlite3_extended_errcode(raw), SQLITE_CONSTRAINT_ROWID);
  sqlite3_close(raw);
  Ours ours(path);
  const Outcome key = ours.run("INSERT INTO t VALUES (1, 2)");
  EXPECT_EQ(key.code, StatusCode::kConstraint);
  EXPECT_NE(key.message.find(kPrimaryKeyConflict.message()), std::string::npos) << key.message;
  const Outcome rowid = ours.run("UPDATE n SET rowid = 1 WHERE rowid = 2 OR x = 1");
  EXPECT_EQ(rowid.code, StatusCode::kOk) << "its own rowid";
  ASSERT_EQ(ours.run("INSERT INTO n(rowid, x) VALUES (2, 2)").code, StatusCode::kOk);
  const Outcome moved = ours.run("UPDATE n SET rowid = 1 WHERE rowid = 2");
  EXPECT_EQ(moved.code, StatusCode::kConstraint);
  EXPECT_NE(moved.message.find(kRowidConflict.message()), std::string::npos) << moved.message;
}

TEST(ExecutorTest, SqliteSchemaIsReadAsTheTransactionSeesIt) {
  Pair p("CREATE TABLE s(k INTEGER PRIMARY KEY AUTOINCREMENT, v); INSERT INTO s(v) VALUES (1);");
  p.same("SELECT type, name, tbl_name, rootpage, sql FROM sqlite_master");
  p.same("SELECT name FROM sqlite_schema WHERE type = 'table' ORDER BY name");
  Ours& ours = p.ours();
  auto txn = ours.db().manager().begin();
  ASSERT_TRUE(ours.db().create_table(*txn, "CREATE TABLE fresh(a)").ok());
  const Outcome seen = ours.run("SELECT name, rootpage FROM sqlite_master WHERE name = 'fresh'", {}, txn.get());
  ASSERT_EQ(seen.code, StatusCode::kOk) << seen.message;
  ASSERT_EQ(seen.rows.size(), 1u) << "its own DDL";
  EXPECT_EQ(seen.rows[0][1].integer, 0) << "no root page before commit";
  EXPECT_EQ(ours.run("SELECT rowid FROM sqlite_master", {}, txn.get()).code, StatusCode::kUnsupported);
  ASSERT_TRUE(ours.db().manager().commit(*txn).ok());
  const Outcome after = ours.run("SELECT rootpage FROM sqlite_master WHERE name = 'fresh'");
  ASSERT_EQ(after.rows.size(), 1u);
  EXPECT_GT(after.rows[0][0].integer, 1) << "the page the commit gave it";
}

// --- What a statement reads, atomicity, interrupts ---------------------------------------------

TEST(ExecutorTest, APointReadConflictsOnlyWithItsRow) {
  Pair p;
  Ours& ours = p.ours();
  auto reader = ours.db().manager().begin();
  ASSERT_EQ(ours.run("SELECT a FROM t WHERE id = 4", {}, reader.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("INSERT INTO n VALUES (1, 1)", {}, reader.get()).code, StatusCode::kOk);  // a write: validated
  ASSERT_EQ(ours.run("UPDATE t SET a = 'other' WHERE id = 6").code, StatusCode::kOk);
  EXPECT_EQ(ours.db().manager().commit(*reader).code(), StatusCode::kOk) << "another row";

  auto again = ours.db().manager().begin();
  ASSERT_EQ(ours.run("SELECT a FROM t WHERE id = 4", {}, again.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("INSERT INTO n VALUES (1, 1)", {}, again.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("UPDATE t SET a = 'changed' WHERE id = 4").code, StatusCode::kOk);
  EXPECT_EQ(ours.db().manager().commit(*again).code(), StatusCode::kConflict) << "its row";

  auto scan = ours.db().manager().begin();
  ASSERT_EQ(ours.run("SELECT a FROM t WHERE a = 1", {}, scan.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("INSERT INTO n VALUES (1, 1)", {}, scan.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("UPDATE t SET b = 'any' WHERE id = 80").code, StatusCode::kOk);
  EXPECT_EQ(ours.db().manager().commit(*scan).code(), StatusCode::kConflict) << "a full scan reads every row";

  auto range = ours.db().manager().begin();
  ASSERT_EQ(ours.run("SELECT a FROM t WHERE id BETWEEN 10 AND 20", {}, range.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("INSERT INTO n VALUES (1, 1)", {}, range.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("UPDATE t SET b = 'outside' WHERE id = 30").code, StatusCode::kOk);
  EXPECT_EQ(ours.db().manager().commit(*range).code(), StatusCode::kOk) << "outside the range";
}

// A LIMIT without ORDER BY stops the reading: rows past the batches read
// are not validated, so a concurrent change to them does not conflict.
TEST(ExecutorTest, ALimitStopsTheReading) {
  Pair p("WITH RECURSIVE c(x) AS (SELECT 1000 UNION ALL SELECT x + 1 FROM c WHERE x < 1400) "
         "INSERT INTO t(id) SELECT x FROM c;");
  Ours& ours = p.ours();
  auto early = ours.db().manager().begin();
  ASSERT_EQ(ours.run("SELECT id FROM t LIMIT 1", {}, early.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("INSERT INTO n VALUES (1, 1)", {}, early.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("UPDATE t SET a = 'late' WHERE id = 1400").code, StatusCode::kOk);
  EXPECT_EQ(ours.db().manager().commit(*early).code(), StatusCode::kOk) << "a row it never read";

  auto sorted = ours.db().manager().begin();
  ASSERT_EQ(ours.run("SELECT id FROM t ORDER BY a LIMIT 1", {}, sorted.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("INSERT INTO n VALUES (1, 1)", {}, sorted.get()).code, StatusCode::kOk);
  ASSERT_EQ(ours.run("UPDATE t SET a = 'later' WHERE id = 1400").code, StatusCode::kOk);
  EXPECT_EQ(ours.db().manager().commit(*sorted).code(), StatusCode::kConflict) << "ORDER BY reads every row";
}

// INSERT ... SELECT from the table it writes reads all its rows first
// (SQLite's temporary table): a table larger than one batch doubles once.
// Which rows an ORDER BY evaluates (found by M4-11a's generator): an ORDER
// BY that the rowid order satisfies needs no sort, so LIMIT stops the
// reading, and DESC reads backwards; a sort with LIMIT keeps the first
// LIMIT+OFFSET rows and computes the result of a row only if its key
// enters them. abs(INT64_MIN) is an error, so the rows evaluated show.
TEST(ExecutorTest, AnOrderByEvaluatesTheRowsSqliteEvaluates) {
  Pair p("CREATE TABLE o(id INTEGER PRIMARY KEY, c, d TEXT);"
         "INSERT INTO o VALUES (3, 'a', 'x'), (13, 5, 'y'), (15, 12, 'x'), (18, -9223372036854775808, 'z'),"
         " (21, 7, 'y');"
         "CREATE TABLE q(c, d);"
         "INSERT INTO q(rowid, c, d) VALUES (1, -9223372036854775808, 1), (2, 2, 2), (3, 3, 3);"
         // Rows whose ORDER BY order differs from their rowid order.
         "CREATE TABLE r(id INTEGER PRIMARY KEY, c, d TEXT);"
         "INSERT INTO r VALUES (3, 'a', 'x'), (15, 12, 'X'), (18, -9223372036854775808, 'X');"
         "CREATE TABLE s(id INTEGER PRIMARY KEY, c, v);"
         "INSERT INTO s VALUES (1, 5, 1), (2, '5', -9223372036854775808);"
         "CREATE TABLE u(id INTEGER PRIMARY KEY, c, d);"
         "INSERT INTO u VALUES (1, -9223372036854775808, NULL), (2, 1, NULL);");
  const std::vector<std::string> cases = {
      // The rowid order satisfies it: no sort.
      "SELECT abs(c) FROM o ORDER BY id LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY id LIMIT 3 OFFSET 1",
      "SELECT abs(c) FROM o ORDER BY rowid, c LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY id COLLATE nocase LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY id NULLS LAST LIMIT 2",
      "SELECT abs(c), id FROM o ORDER BY 2 LIMIT 2",
      "SELECT abs(c) AS a, id AS k FROM o ORDER BY k LIMIT 2",
      "SELECT abs(c) FROM o WHERE id > 5 ORDER BY id LIMIT 1",
      "SELECT abs(c) FROM q ORDER BY rowid DESC LIMIT 2",
      "SELECT abs(c) FROM q ORDER BY oid DESC NULLS FIRST LIMIT 1",
      "SELECT abs(c) FROM o ORDER BY id DESC LIMIT 1",
      "SELECT abs(c) FROM o WHERE abs(c) < 10 ORDER BY id DESC LIMIT 1",
      "SELECT abs(c) FROM q WHERE abs(c) < 10 ORDER BY rowid DESC LIMIT 2",
      // A term held equal by WHERE, then the rowid.
      "SELECT abs(c) FROM o WHERE d = 'x' ORDER BY d, id LIMIT 1",
      "SELECT abs(c) FROM o WHERE 'x' = d ORDER BY d, id LIMIT 1",
      "SELECT abs(c) FROM o WHERE d IS 'y' ORDER BY d DESC, id LIMIT 1",
      "SELECT abs(c) FROM o WHERE d ISNULL ORDER BY d, id LIMIT 1",
      "SELECT abs(c) FROM o WHERE d = 'x' COLLATE nocase ORDER BY d, id LIMIT 1",
      "SELECT abs(c) FROM o WHERE d = 1 ORDER BY d, id LIMIT 1",
      "SELECT abs(c) FROM o WHERE d = 'x' AND id > 0 ORDER BY d, id LIMIT 1",
      // Not satisfied: a sort; the result only for rows that enter.
      "SELECT abs(c) FROM o ORDER BY 1+1, id LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY 'x' LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY 'x' LIMIT 2 OFFSET 1",
      "SELECT abs(c) FROM o ORDER BY +id LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY d, id LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY d DESC, id LIMIT 1",
      "SELECT abs(c) FROM o ORDER BY -id LIMIT 2",
      "SELECT abs(c) FROM o ORDER BY abs(c) LIMIT 1",
      "SELECT id FROM o ORDER BY abs(c) LIMIT 1",
      "SELECT abs(c) FROM o ORDER BY c IS NULL, id LIMIT 4",
      "SELECT abs(c) FROM o ORDER BY id + 0 LIMIT -1",
      "SELECT abs(c) FROM o ORDER BY 'x', id LIMIT 9223372036854775807 OFFSET 9223372036854775807",
      "SELECT abs(c) FROM o ORDER BY 1+1 LIMIT 2 OFFSET -5",
      "SELECT abs(c) FROM o WHERE d = 'x' ORDER BY c, id LIMIT 1",
      // One row by its rowid: no sort, so ORDER BY is not evaluated.
      "SELECT id FROM o WHERE id = 18 ORDER BY abs(c)",
      // Satisfied by the rowid, the terms after it are never evaluated.
      "SELECT id FROM o ORDER BY id, abs(c)",
      "SELECT id FROM o ORDER BY id DESC, abs(c)",
      "SELECT id FROM o ORDER BY id COLLATE nocase, abs(c)",
      "SELECT id AS k FROM o ORDER BY k COLLATE rtrim DESC, abs(c)",
      // The WHERE term must compare with the ORDER BY collation, and its
      // constant have no affinity or the column's.
      "SELECT abs(c) FROM r WHERE d = 'x' COLLATE nocase ORDER BY d, id LIMIT 1",
      "SELECT abs(c) FROM r WHERE d = 'X' ORDER BY d, id LIMIT 1",
      "SELECT abs(v) FROM s WHERE c = CAST(5 AS INTEGER) ORDER BY c DESC, id LIMIT 1",
      "SELECT abs(v) FROM s WHERE c = 5 ORDER BY c DESC, id LIMIT 1",
      "SELECT abs(v) FROM s WHERE c IS 5 ORDER BY c DESC, id LIMIT 1",
      // Terms held by WHERE, then the rowid: the term after it is never
      // evaluated (a sort would evaluate it on every row).
      "SELECT id FROM o WHERE d = 'z' ORDER BY d, id, abs(c)",
      "SELECT id FROM o WHERE 'z' = d ORDER BY d, id, abs(c)",
      "SELECT id FROM o WHERE d IS 'z' ORDER BY d, id, abs(c)",
      "SELECT id FROM u WHERE d ISNULL ORDER BY d, id, abs(c)",
      "SELECT id FROM u WHERE d IS NULL ORDER BY d DESC, id DESC, abs(c)",
      "SELECT id FROM o WHERE d = 'z' ORDER BY d",
      // No FROM: the ORDER BY is never evaluated (nOBSat).
      "SELECT 1 ORDER BY abs(-9223372036854775808)",
      // A column `*` gave, by its number.
      "SELECT * FROM o ORDER BY 1, abs(c)",
      "SELECT *, abs(c) FROM o ORDER BY 1 DESC LIMIT 1",
      "SELECT o.* FROM o WHERE d = 'z' ORDER BY 3, 1, abs(c)",
      // One row only through rowid = or IS (WHERE_ONEROW); a range that
      // holds one rowid is sorted.
      "SELECT id FROM o WHERE id IS 18 ORDER BY abs(c)",
      "SELECT id FROM o WHERE id COLLATE nocase = 18 ORDER BY abs(c)",
      "SELECT id FROM o WHERE id IS TRUE ORDER BY id DESC",
      "SELECT id FROM o WHERE id IS NOT FALSE AND rowid IS 1 = 0 ORDER BY id",
      "SELECT id FROM o WHERE d IS TRUE ORDER BY d, id, abs(c)",
      "SELECT id FROM o WHERE id BETWEEN 18 AND 18 ORDER BY abs(c)",
      "SELECT id FROM o WHERE id >= 18 AND id <= 18 ORDER BY abs(c)",
      // A WHERE column under COLLATE is still the column.
      "SELECT abs(c) FROM r WHERE d COLLATE nocase = 'x' ORDER BY d COLLATE nocase, id LIMIT 1",
      "SELECT abs(c) FROM r WHERE d COLLATE nocase = 'x' AND d = 'X' ORDER BY d, id LIMIT 1",
      "SELECT id FROM r WHERE d COLLATE nocase = 'x' ORDER BY d COLLATE nocase, id, abs(c)",
      "SELECT id FROM r WHERE 'x' = d COLLATE nocase ORDER BY d COLLATE nocase, id, abs(c)",
      // INSERT ... SELECT: in the table's column order the result comes
      // before the keys (dest.iSdst); otherwise as a SELECT.
      "INSERT INTO n SELECT abs(c), 1 FROM o ORDER BY 'x' LIMIT 1",
      "INSERT INTO n(x) SELECT abs(c) FROM o ORDER BY 'x' LIMIT 1",
      "INSERT INTO n(y, x) SELECT abs(c), 1 FROM o ORDER BY 'x' LIMIT 1",
      "INSERT INTO n(rowid, x) SELECT id + 1000, abs(c) FROM o ORDER BY 'x' LIMIT 1",
  };
  for (const std::string& text : cases) EXPECT_TRUE(p.same(text)) << text;
}

// A function under COLLATE is hidden from the parser's folding, as in
// SQLite (EP_HasFunc is not set on a COLLATE node): the folded operand's
// names are never resolved.
TEST(ExecutorTest, CollateHidesAFunctionFromFolding) {
  Pair p;
  for (const char* text : {"SELECT id FROM t WHERE (ifnull('', nosuch) COLLATE nocase) IN ()",
                           "SELECT (abs(nosuch) COLLATE nocase) NOT IN ()", "SELECT abs(nosuch) IN ()",
                           "SELECT 0 AND (abs(nosuch) COLLATE nocase)", "SELECT 0 AND abs(nosuch)",
                           "SELECT ((abs(nosuch) COLLATE nocase) + 1) IN ()"}) {
    EXPECT_TRUE(p.same(text)) << text;
  }
}

TEST(ExecutorTest, AnInsertFromItsOwnTableReadsBeforeWriting) {
  Pair p("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300) "
         "INSERT INTO n SELECT x, x FROM c;");
  p.same("INSERT INTO n SELECT x, y FROM n");
  p.same_contents();
}

TEST(ExecutorTest, AFailedStatementTakesBackOnlyItsOwnWrites) {
  Pair p;
  Ours& ours = p.ours();
  auto txn = ours.db().manager().begin();
  ASSERT_EQ(ours.run("INSERT INTO t(id, a) VALUES (1, 'kept')", {}, txn.get()).code, StatusCode::kOk);
  const Outcome failed = ours.run("INSERT INTO t(id, a) VALUES (3, 'gone'), (5, 'gone'), (1, 'dup')", {}, txn.get());
  EXPECT_EQ(failed.code, StatusCode::kConstraint);
  const Outcome update = ours.run("UPDATE t SET a = 'gone', id = id + 2 WHERE id < 10", {}, txn.get());
  EXPECT_EQ(update.code, StatusCode::kConstraint) << "2 moves onto 4";
  const Outcome rows = ours.run("SELECT id, a FROM t WHERE id < 10 ORDER BY id", {}, txn.get());
  ASSERT_EQ(rows.code, StatusCode::kOk);
  ASSERT_GE(rows.rows.size(), 2u);
  EXPECT_EQ(rows.rows[0][1].bytes, "kept");
  for (const auto& row : rows.rows) EXPECT_NE(row[1].bytes, "gone");
  ASSERT_TRUE(ours.db().manager().commit(*txn).ok());
  EXPECT_EQ(ours.run("SELECT count(*) FROM t").code, StatusCode::kUnsupported) << "aggregates: not M4";
}

TEST(ExecutorTest, InterruptsStopBetweenRows) {
  Pair p;
  std::atomic<bool> interrupted{true};
  EXPECT_EQ(p.ours().run("SELECT * FROM t", {}, nullptr, &interrupted).code, StatusCode::kInterrupted);
  EXPECT_EQ(p.ours().run("DELETE FROM t", {}, nullptr, &interrupted).code, StatusCode::kInterrupted);
  EXPECT_TRUE(p.same_contents()) << "the delete took nothing";
}

}  // namespace
}  // namespace exec
}  // namespace sqlite_mt
