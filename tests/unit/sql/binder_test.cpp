// The binder (roadmap M4-6): names, types, result columns, ORDER BY,
// INSERT and UPDATE targets, each compared with SQLite 3.55.0:
// - every text gets SQLite's verdict from sqlite3_prepare_v2 (what SQLite
//   prepares binds here or is UNSUPPORTED; what it refuses is refused),
//   over hand-written cases and generated ones;
// - result columns have SQLite's names (sqlite3_column_name);
// - comparisons compare as in SQLite: the affinity and collation the
//   binder gives them, applied by M4-2's functions to every pair of a
//   table's values, give SQLite's results.

#include "sql/binder.h"

#include "format/sqlite_codec.h"
#include "sql/functions.h"
#include "sql/parser.h"
#include "sql/value.h"
#include "storage/storage.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "transaction/bind_table.h"
#include "transaction/database.h"
#include "vfs/os_vfs.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace sql {
namespace {

using sqlite_format::Value;
using test_support::TempDir;

// The schema of every differential test, in SQLite and in sqlite-mt.
const char* const kSchema =
    "CREATE TABLE t(a INTEGER PRIMARY KEY, b, c TEXT, d REAL COLLATE NOCASE, e INT COLLATE RTRIM);"
    "CREATE TABLE u(x, y NUMERIC, \"Mixed Case\" BLOB);"
    "CREATE TABLE r(rowid TEXT, v);"
    "CREATE TABLE w(k INTEGER PRIMARY KEY, n NOT NULL, m CHECK (m > 0));"
    "CREATE TABLE ix(p, q); CREATE INDEX ix_q ON ix(q);"
    "CREATE TABLE dflt(a, b DEFAULT 5);"
    "CREATE TABLE nn(id INTEGER PRIMARY KEY NOT NULL, v);"
    "CREATE TABLE ck(a CHECK (a > 0), b);"
    "CREATE TABLE wr(k PRIMARY KEY, v) WITHOUT ROWID;"
    "CREATE TABLE oc(id INTEGER PRIMARY KEY ON CONFLICT REPLACE, v);"
    "CREATE TABLE vals(id INTEGER PRIMARY KEY, i INTEGER, t TEXT, n NUMERIC, f REAL, bl BLOB, x,"
    " tn TEXT COLLATE NOCASE, tr TEXT COLLATE RTRIM);";

// SQLite's verdict on a text, and its result column names.
struct Verdict {
  bool ok = false;
  std::string message;
  std::vector<std::string> names;
};

class Fixture {
 public:
  Fixture() {
    if (sqlite3_open(":memory:", &oracle_) != SQLITE_OK) std::abort();
    if (sqlite3_exec(oracle_, kSchema, nullptr, nullptr, nullptr) != SQLITE_OK) std::abort();
    const std::string path = dir_.file("binder.db");
    {
      test_support::OracleDb db(path);
      db.exec(kSchema);
    }
    db_ = std::move(Database::open(vfs_, path)).value();
    txn_ = db_->manager().begin();
    lookup_ = table_lookup(*db_, *txn_);
  }
  ~Fixture() {
    db_->manager().rollback(*txn_);
    txn_.reset();
    db_.reset();
    sqlite3_close(oracle_);
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  Verdict sqlite(const std::string& text) {
    Verdict v;
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(oracle_, text.c_str(), -1, &stmt, nullptr);
    v.ok = rc == SQLITE_OK && stmt != nullptr;
    if (rc != SQLITE_OK) v.message = sqlite3_errmsg(oracle_);
    if (v.ok) {
      for (int i = 0; i < sqlite3_column_count(stmt); ++i) v.names.emplace_back(sqlite3_column_name(stmt, i));
    }
    sqlite3_finalize(stmt);
    return v;
  }

  // Parses and binds; the parse is kept alive in `parsed`.
  Result<BoundStatement> ours(const std::string& text, ParseResult* parsed) {
    *parsed = parse_statement(text);
    if (!parsed->status.ok()) return parsed->status;
    if (!parsed->has_statement) return Status(StatusCode::kMisuse, "no statement");
    return bind_statement(parsed->statement, text, lookup_);
  }

  sqlite3* oracle() { return oracle_; }

 private:
  TempDir dir_;
  OsVfs vfs_;
  sqlite3* oracle_ = nullptr;
  std::unique_ptr<Database> db_;
  std::unique_ptr<Transaction> txn_;
  TableLookup lookup_;
};

Fixture& fixture() {
  static Fixture f;  // one for the test binary
  return f;
}

// One text on both engines; false on a difference.
bool same_verdict(const std::string& text, int* both_ok = nullptr) {
  Fixture& f = fixture();
  const Verdict theirs = f.sqlite(text);
  ParseResult parsed;
  const Result<BoundStatement> ours = f.ours(text, &parsed);
  if (!theirs.ok) {
    EXPECT_FALSE(ours.ok()) << "SQLite refuses (" << theirs.message << "), we bind: " << text;
    return !ours.ok();
  }
  if (!ours.ok()) {
    const bool unsupported = ours.status().code() == StatusCode::kUnsupported;
    EXPECT_TRUE(unsupported) << "SQLite prepares, we refuse (" << ours.status().to_string() << "): " << text;
    return unsupported;
  }
  if (both_ok != nullptr) ++*both_ok;
  if (parsed.statement.kind == StatementKind::kSelect) {
    std::vector<std::string> names;
    for (const ResultItem& r : ours.value().select.results) names.push_back(r.name);
    EXPECT_EQ(names, theirs.names) << text;
    return names == theirs.names;
  }
  return true;
}

// --- Hand-written cases ------------------------------------------------------------------------

TEST(SqlBinderTest, CasesGetSqlitesVerdicts) {
  const std::vector<std::string> cases = {
      // Names: columns, the rowid, the table's names and aliases.
      "SELECT a, b, c FROM t", "SELECT A, B FROM T", "SELECT t.a, main.t.b FROM t", "SELECT x.a FROM t AS x",
      "SELECT t.a FROM t AS x", "SELECT x.b FROM t x WHERE x.a = 1", "SELECT rowid, oid, _rowid_ FROM t",
      "SELECT t.rowid FROM t", "SELECT rowid, v FROM r", "SELECT r.oid FROM r", "SELECT nosuch FROM t",
      "SELECT t.nosuch FROM t", "SELECT u.a FROM t", "SELECT temp.t.a FROM t", "SELECT other.t.a FROM t",
      "SELECT \"Mixed Case\" FROM u", "SELECT \"mixed case\", y FROM u", "SELECT \"b\" FROM t", "SELECT \"zz\" FROM t",
      "SELECT 'zz' FROM t", "SELECT [a], `b` FROM t", "SELECT true, false, TRUE + 1", "SELECT \"true\"",
      "SELECT a FROM nosuch", "SELECT * FROM nosuch", "SELECT a", "SELECT rowid", "SELECT x",
      "SELECT name, type, tbl_name, rootpage, sql FROM sqlite_master", "SELECT sqlite_master.name FROM sqlite_master",
      "SELECT sqlite_schema.name FROM sqlite_master", "SELECT sqlite_master.name FROM sqlite_schema",
      "SELECT s.name FROM sqlite_schema s", "SELECT sqlite_schema.name FROM sqlite_schema s",
      "SELECT * FROM sqlite_schema", "SELECT sqlite_master.* FROM sqlite_schema", "SELECT sqlite_schema.* FROM sqlite_schema",
      "SELECT * FROM main.t", "SELECT * FROM temp.t", "SELECT * FROM other.t", "SELECT * FROM sqlite_temp_master",
      // Stars.
      "SELECT * FROM t", "SELECT t.* FROM t", "SELECT x.* FROM t x", "SELECT t.* FROM t x", "SELECT u.* FROM t",
      "SELECT *", "SELECT t.*", "SELECT *, a FROM t", "SELECT a, *, t.* FROM t", "SELECT * FROM r",
      // Result names.
      "SELECT a AS z FROM t", "SELECT a z, b \"Q\" FROM t", "SELECT 1+1", "SELECT  1 +  1  FROM t",
      "SELECT 1+1 /*c*/ FROM t", "SELECT (a) FROM t", "SELECT +a FROM t", "SELECT a COLLATE nocase FROM t",
      "SELECT rowid FROM t", "SELECT oid FROM u", "SELECT t.rowid FROM t", "SELECT abs(-1), lower('A') AS l FROM t",
      "SELECT b, B FROM t", "SELECT 'x' || c FROM t",
      // Aliases in WHERE and ORDER BY, not in the result.
      "SELECT a AS z FROM t WHERE z > 1", "SELECT a + 1 AS z FROM t WHERE z > 1 ORDER BY z",
      "SELECT a AS z, z FROM t", "SELECT a AS b FROM t WHERE b = 1", "SELECT 1 AS z WHERE z", "SELECT 1 AS z ORDER BY z",
      "SELECT a AS z FROM t ORDER BY z + 1", "SELECT a AS z FROM t ORDER BY t.z", "SELECT a AS z FROM t LIMIT z",
      "SELECT a FROM t LIMIT a", "SELECT a FROM t LIMIT 1 OFFSET b", "SELECT a FROM t LIMIT true",
      // ORDER BY numbers.
      "SELECT a, b FROM t ORDER BY 1", "SELECT a, b FROM t ORDER BY 2 DESC, 1", "SELECT a, b FROM t ORDER BY 3",
      "SELECT a, b FROM t ORDER BY 0", "SELECT a, b FROM t ORDER BY -1", "SELECT a, b FROM t ORDER BY +2",
      "SELECT a, b FROM t ORDER BY - -1", "SELECT a, b FROM t ORDER BY 1 COLLATE nocase",
      "SELECT a, b FROM t ORDER BY 2147483647", "SELECT a, b FROM t ORDER BY 2147483648",
      "SELECT a, b FROM t ORDER BY 99999999999", "SELECT a, b FROM t ORDER BY 0x2", "SELECT a, b FROM t ORDER BY 0x80000000",
      "SELECT a, b FROM t ORDER BY 1.0", "SELECT a, b FROM t ORDER BY '1'", "SELECT a FROM t ORDER BY 65536",
      "SELECT a FROM t ORDER BY 1_0", "SELECT * FROM t ORDER BY 5", "SELECT * FROM t ORDER BY 6", "SELECT 1 ORDER BY 2",
      "SELECT a FROM t ORDER BY 'x' IS NULL", "SELECT a FROM t ORDER BY 2 IS NOT NULL", "SELECT a FROM t ORDER BY 0 AND b",
      "SELECT a FROM t ORDER BY nosuch", "SELECT a FROM t ORDER BY b COLLATE nosuch",
      "SELECT a FROM t ORDER BY 1 COLLATE nosuch",
      // Functions.
      "SELECT abs(a), length(b), lower(c), upper(c), typeof(a) FROM t", "SELECT abs()", "SELECT abs(1, 2)",
      "SELECT abs(*)", "SELECT coalesce(1)", "SELECT coalesce(1, 2, 3)", "SELECT ifnull(1)", "SELECT nullif(1, 2, 3)",
      "SELECT substr('a')", "SELECT substr('a', 1)", "SELECT substr('a', 1, 2, 3)", "SELECT substring('abc', 2)",
      "SELECT round(1.5)", "SELECT round(1.5, 1, 2)", "SELECT ABS(-1), Lower('A')", "SELECT 'a' LIKE 'b' ESCAPE 'c'",
      // Collations.
      "SELECT a FROM t WHERE c = 'x' COLLATE nocase", "SELECT a FROM t WHERE c = 'x' COLLATE NoCase",
      "SELECT a FROM t WHERE c = 'x' COLLATE rtrim", "SELECT a FROM t WHERE c = 'x' COLLATE binary",
      "SELECT a FROM t WHERE c = 'x' COLLATE nosuch", "SELECT 'x' COLLATE nosuch",
      // INSERT.
      "INSERT INTO t VALUES (1, 2, 3, 4, 5)", "INSERT INTO t VALUES (1, 2)", "INSERT INTO t(b, c) VALUES (1, 2)",
      "INSERT INTO t(b, c) VALUES (1)", "INSERT INTO t(b, nosuch) VALUES (1, 2)", "INSERT INTO t(rowid, b) VALUES (1, 2)",
      "INSERT INTO t(a, rowid, oid) VALUES (1, 2, 3)", "INSERT INTO t(b, b) VALUES (1, 2)", "INSERT INTO t(B) VALUES (1)",
      "INSERT INTO r(rowid, v) VALUES ('a', 1)", "INSERT INTO r(oid, v) VALUES (1, 1)", "INSERT INTO t DEFAULT VALUES",
      "INSERT INTO t VALUES (a, 1, 1, 1, 1)", "INSERT INTO t VALUES (true, 1, 1, 1, 1)", "INSERT INTO nosuch VALUES (1)",
      "INSERT INTO t SELECT * FROM t", "INSERT INTO t SELECT a FROM t", "INSERT INTO t(b) SELECT x FROM u",
      "INSERT INTO t(b) SELECT x, y FROM u", "INSERT INTO t SELECT nosuch FROM u", "INSERT INTO u SELECT * FROM u",
      "INSERT INTO sqlite_master VALUES (1, 2, 3, 4, 5)", "INSERT INTO dflt(a) VALUES (1)",
      "INSERT INTO dflt(a, b) VALUES (1, 2)", "INSERT INTO dflt VALUES (1, 2)", "INSERT INTO w VALUES (1, 2, 3)",
      "INSERT INTO ix VALUES (1, 2)", "INSERT INTO t VALUES (1, 2, 3, 4, 5), (6, 7, 8, 9, 10)",
      "INSERT INTO t VALUES ((SELECT 1), 2, 3, 4, 5)",
      // UPDATE and DELETE.
      "UPDATE t SET b = 1", "UPDATE t SET b = c, c = b WHERE a = 1", "UPDATE t SET nosuch = 1", "UPDATE t SET rowid = 2",
      "UPDATE t SET a = a + 1", "UPDATE t SET b = nosuch", "UPDATE t SET b = 1 WHERE nosuch", "UPDATE t SET B = 1, b = 2",
      "UPDATE r SET rowid = 'x'", "UPDATE r SET oid = 1", "UPDATE sqlite_master SET name = 'x'", "UPDATE w SET n = 1",
      "UPDATE nosuch SET a = 1", "UPDATE t SET b = t.c", "UPDATE t SET b = x.c", "DELETE FROM t", "DELETE FROM t WHERE b > 1",
      "DELETE FROM t WHERE nosuch", "DELETE FROM sqlite_master", "DELETE FROM w", "DELETE FROM ix", "DELETE FROM nosuch",
      "DELETE FROM t WHERE t.a = 1", "DELETE FROM t WHERE x.a = 1",
      // Statements without names.
      "BEGIN", "COMMIT", "ROLLBACK", "SELECT ?1 + ?", "SELECT 1 WHERE ? = ?3",
      // Booleans, truth tests, tables without a rowid.
      "SELECT 5 AS true FROM t WHERE b IN (true)", "SELECT b FROM t WHERE b IS TRUE", "SELECT true AS z FROM t WHERE b IS z",
      "SELECT * FROM wr", "SELECT rowid FROM wr", "INSERT INTO wr(rowid, k) VALUES (1, 2)", "UPDATE wr SET rowid = 1",
      "INSERT INTO oc VALUES (1, 2)",
  };
  int both_ok = 0;
  for (const std::string& text : cases) same_verdict(text, &both_ok);
  EXPECT_GT(both_ok, 100);
  // SQLITE_LIMIT_COLUMN for the result: 2000 columns, not 2001.
  for (const int n : {2000, 2001}) {
    std::string wide = "SELECT a";
    for (int i = 1; i < n; ++i) wide += ", a";
    same_verdict(wide + " FROM t");
    same_verdict("SELECT *" + wide.substr(8 + 3 * 4) + " FROM t");  // 5 columns from *, the rest named
  }
}

// --- Generated texts -----------------------------------------------------------------------------

// Every random part is drawn in a statement of its own, so a seed gives the
// same texts with every compiler.
class Generator {
 public:
  explicit Generator(std::uint64_t seed) : rng_(seed) {}

  std::string statement() {
    const std::string table = pick({"t", "u", "r", "t AS x", "t x", "nosuch", "sqlite_schema", "ix", "w"});
    const std::string target = pick({"t", "u", "r", "w", "dflt", "nosuch", "sqlite_master"});
    switch (below(4)) {
      case 0: return select(table);
      case 1: return insert(target, table);
      case 2: {
        std::string s = "UPDATE " + target + " SET ";
        s += pick({"a", "b", "rowid", "oid", "x", "v", "nosuch", "n"});
        s += " = ";
        s += expr(2);
        if (below(2) == 0) {
          s += " WHERE ";
          s += expr(2);
        }
        return s;
      }
      default: {
        std::string s = "DELETE FROM " + target;
        if (below(2) == 0) {
          s += " WHERE ";
          s += expr(2);
        }
        return s;
      }
    }
  }

 private:
  unsigned below(unsigned n) { return static_cast<unsigned>(rng_() % n); }
  std::string pick(const std::vector<std::string>& options) { return options[below(static_cast<unsigned>(options.size()))]; }

  std::string expr(int depth) {
    static const std::vector<std::string> names = {
        "a", "b", "c", "d", "e", "A", "rowid", "oid", "_rowid_", "t.a", "t.b", "x.a", "main.t.c", "temp.t.c", "u.x",
        "nosuch", "z", "true", "FALSE", "\"true\"", "\"b\"", "[c]", "1", "2", "-1", "0x10", "'1'", "1.5", "NULL", "x'01'",
        "?", "?2", "x", "y", "\"Mixed Case\"", "v", "q"};
    if (depth <= 0 || below(3) == 0) return pick(names);
    std::string s;
    switch (below(9)) {
      case 0:
        s = expr(depth - 1);
        s += " " + pick({"=", "<>", "<", ">=", "IS", "IS NOT", "+", "||", "AND"}) + " ";
        s += expr(depth - 1);
        return s;
      case 1:
        s = expr(depth - 1);
        s += " COLLATE " + pick({"nocase", "RTRIM", "binary", "nosuch"});
        return s;
      case 2:
        s = pick({"abs", "length", "lower", "coalesce", "ifnull", "nullif", "substr", "round", "typeof"}) + "(";
        if (below(5) == 0) {
          s += "*";
        } else {
          s += expr(depth - 1);
          if (below(2) == 0) s += ", " + expr(depth - 1);
        }
        return s + ")";
      case 3:
        s = "CAST(" + expr(depth - 1);
        s += " AS " + pick({"TEXT", "INTEGER", "REAL", "BLOB", "NUMERIC"}) + ")";
        return s;
      case 4:
        s = expr(depth - 1);
        s += " BETWEEN " + expr(depth - 1);
        s += " AND " + expr(depth - 1);
        return s;
      case 5:
        s = expr(depth - 1);
        s += " IN (" + expr(depth - 1);
        s += ", " + expr(depth - 1);
        return s + ")";
      case 6:
        s = "CASE " + expr(depth - 1);
        s += " WHEN " + expr(depth - 1);
        return s + " THEN 1 END";
      case 7: return "-" + expr(depth - 1);
      default: return "(" + expr(depth - 1) + ")";
    }
  }

  std::string select(const std::string& table) {
    std::string s = "SELECT ";
    const unsigned n = 1 + below(3);
    for (unsigned i = 0; i < n; ++i) {
      if (i > 0) s += ", ";
      const unsigned k = below(6);
      if (k == 0) {
        s += pick({"*", "t.*", "x.*", "u.*"});
      } else {
        s += expr(2);
        if (k == 1) s += " AS " + pick({"z", "a", "b", "w"});
      }
    }
    if (below(4) != 0) s += " FROM " + table;
    if (below(2) == 0) s += " WHERE " + expr(2);
    if (below(2) == 0) {
      s += " ORDER BY " + pick({"1", "2", "3", "0", "-1", "z", "z COLLATE nocase", "1 COLLATE nosuch", "+1"});
      if (below(2) == 0) s += ", " + expr(1);
    }
    if (below(4) == 0) s += " LIMIT " + expr(1);
    return s;
  }

  std::string insert(const std::string& target, const std::string& table) {
    std::string s = "INSERT INTO " + target;
    const unsigned listed = below(4);
    if (listed > 0) {
      s += "(";
      for (unsigned i = 0; i < listed; ++i) {
        if (i > 0) s += ", ";
        s += pick({"a", "b", "c", "rowid", "oid", "x", "y", "v", "k", "n", "nosuch", "B"});
      }
      s += ")";
    }
    if (below(3) == 0) {
      s += " SELECT " + expr(1);
      if (below(2) == 0) s += ", " + expr(1);
      return s + " FROM " + table;
    }
    const unsigned values = 1 + below(5);
    s += " VALUES (";
    for (unsigned i = 0; i < values; ++i) {
      if (i > 0) s += ", ";
      s += expr(1);
    }
    return s + ")";
  }

  std::mt19937_64 rng_;
};

TEST(SqlBinderTest, GeneratedTextsGetSqlitesVerdicts) {
  Generator gen(61);
  int both_ok = 0;
  int failures = 0;
  for (int i = 0; i < 20000 && failures < 10; ++i) {
    if (!same_verdict(gen.statement(), &both_ok)) ++failures;
  }
  EXPECT_GT(both_ok, 2000);
}

// --- Comparisons compare as in SQLite ----------------------------------------------------------

struct Row {
  std::vector<Value> values;  // id, i, t, n, f, bl, x, tn, tr
};

std::vector<Row> vals_rows(sqlite3* db) {
  std::vector<Row> rows;
  sqlite3_stmt* stmt = nullptr;
  sqlite3_prepare_v2(db, "SELECT id, i, t, n, f, bl, x, tn, tr FROM vals ORDER BY id", -1, &stmt, nullptr);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    Row row;
    for (int c = 0; c < 9; ++c) {
      switch (sqlite3_column_type(stmt, c)) {
        case SQLITE_INTEGER: row.values.push_back(Value::of_integer(sqlite3_column_int64(stmt, c))); break;
        case SQLITE_FLOAT: row.values.push_back(Value::of_real(sqlite3_column_double(stmt, c))); break;
        case SQLITE_TEXT:
          row.values.push_back(Value::of_text(std::string(reinterpret_cast<const char*>(sqlite3_column_text(stmt, c)),
                                                          static_cast<std::size_t>(sqlite3_column_bytes(stmt, c)))));
          break;
        case SQLITE_BLOB:
          row.values.push_back(Value::of_blob(std::string(static_cast<const char*>(sqlite3_column_blob(stmt, c)),
                                                          static_cast<std::size_t>(sqlite3_column_bytes(stmt, c)))));
          break;
        default: row.values.push_back(Value::null()); break;
      }
    }
    rows.push_back(std::move(row));
  }
  sqlite3_finalize(stmt);
  return rows;
}

// SQLite's results of `expr` over vals, as text ("NULL" for NULL).
std::vector<std::string> sqlite_results(sqlite3* db, const std::string& expr) {
  std::vector<std::string> out;
  sqlite3_stmt* stmt = nullptr;
  const std::string text = "SELECT " + expr + " FROM vals ORDER BY id";
  if (sqlite3_prepare_v2(db, text.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return {"error"};
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const unsigned char* v = sqlite3_column_text(stmt, 0);
    out.emplace_back(v != nullptr ? reinterpret_cast<const char*>(v) : "NULL");
  }
  sqlite3_finalize(stmt);
  return out;
}

std::string as_text(const Value& v) {
  switch (v.type) {
    case Value::Type::kNull: return "NULL";
    case Value::Type::kInteger: return std::to_string(v.integer);
    default: return to_text(v);
  }
}

// An operand: a column, a literal, under COLLATE, CAST or unary + and -.
Value operand(const Statement& st, const BoundStatement& b, ExprId id, const Row& row) {
  const Expr& e = st.exprs[static_cast<std::size_t>(id)];
  const BoundExpr& be = b.exprs[static_cast<std::size_t>(id)];
  if (be.ref == Ref::kColumn) return row.values[static_cast<std::size_t>(be.column)];
  if (be.ref == Ref::kRowid) return row.values[0];
  if (be.ref == Ref::kTrue) return Value::of_integer(1);
  if (be.ref == Ref::kFalse) return Value::of_integer(0);
  switch (e.kind) {
    case ExprKind::kInteger: return Value::of_integer(std::stoll(e.text));
    case ExprKind::kFloat: return Value::of_real(std::stod(e.text));
    case ExprKind::kString: return Value::of_text(e.text);
    case ExprKind::kNull: return Value::null();
    case ExprKind::kCollate: return operand(st, b, e.left, row);
    case ExprKind::kCast: return cast(operand(st, b, e.left, row), affinity_of_type(e.text));
    case ExprKind::kUnary:
      if (e.op == Tk::kPlus) return operand(st, b, e.left, row);
      if (e.op == Tk::kMinus) return negate(operand(st, b, e.left, row));
      break;
    default: break;
  }
  ADD_FAILURE() << "not an operand the test evaluates";
  return Value::null();
}

CompareOp compare_op(Tk op) {
  switch (op) {
    case Tk::kEq: return CompareOp::kEq;
    case Tk::kNe: return CompareOp::kNe;
    case Tk::kLt: return CompareOp::kLt;
    case Tk::kLe: return CompareOp::kLe;
    case Tk::kGt: return CompareOp::kGt;
    default: return CompareOp::kGe;
  }
}

// `expr` evaluated with the binder's comparison: a comparison, IS,
// BETWEEN, IN of two elements, CASE x WHEN y, or nullif.
Value evaluate(const Statement& st, const BoundStatement& b, ExprId id, const Row& row) {
  const Expr& e = st.exprs[static_cast<std::size_t>(id)];
  const BoundExpr& be = b.exprs[static_cast<std::size_t>(id)];
  const auto value = [&](ExprId x) { return operand(st, b, x, row); };
  switch (e.kind) {
    case ExprKind::kBinary:
      return compare(compare_op(e.op), value(e.left), value(e.right), be.comparison.affinity, be.comparison.collation);
    case ExprKind::kIs:
    case ExprKind::kIsNot: {
      if (be.truth) {  // TK_TRUTH: x IS TRUE / IS FALSE, NULL being neither
        const Value v = value(e.left);
        const bool null = v.type == Value::Type::kNull;
        const bool truth = !null && is_true(v, false);
        const bool is = be.truth_value ? truth : (!null && !truth);
        return Value::of_integer(is == (e.kind == ExprKind::kIs) ? 1 : 0);
      }
      const bool same = is_same(value(e.left), value(e.right), be.comparison.affinity, be.comparison.collation);
      return Value::of_integer(same == (e.kind == ExprKind::kIs) ? 1 : 0);
    }
    case ExprKind::kIsNull:
    case ExprKind::kNotNull: {  // x IS NULL and x IS NOT NULL, as SQLite folds them
      const bool null = value(e.left).type == Value::Type::kNull;
      return Value::of_integer(null == (e.kind == ExprKind::kIsNull) ? 1 : 0);
    }
    case ExprKind::kBetween: {
      const Value low = compare(CompareOp::kGe, value(e.left), value(e.list[0]), be.elements[0].affinity, be.elements[0].collation);
      const Value high = compare(CompareOp::kLe, value(e.left), value(e.list[1]), be.elements[1].affinity, be.elements[1].collation);
      return logical_and(low, high);
    }
    case ExprKind::kIn: {
      Value any = Value::of_integer(0);
      for (std::size_t i = 0; i < e.list.size(); ++i) {
        any = logical_or(any, compare(CompareOp::kEq, value(e.left), value(e.list[i]), be.comparison.affinity,
                                      be.comparison.collation));
      }
      return any;
    }
    case ExprKind::kCase: {
      const Value eq = compare(CompareOp::kEq, value(e.left), value(e.list[0]), be.elements[0].affinity, be.elements[0].collation);
      return Value::of_integer(is_true(eq, false) ? 1 : 0);
    }
    case ExprKind::kInteger:  // a constant SQLite folded (1 IS NULL)
      return operand(st, b, id, row);
    case ExprKind::kFunction:
      return nullif_function(value(e.list[0]), value(e.list[1]), be.comparison.collation);
    default:
      ADD_FAILURE() << "not an expression the test evaluates";
      return Value::null();
  }
}

TEST(SqlBinderTest, ComparisonsCompareAsInSqlite) {
  Fixture& f = fixture();
  sqlite3_exec(f.oracle(),
               "INSERT INTO vals VALUES (1, 1, '1', 1, 1.0, x'31', 1, 'abc', 'abc');"
               "INSERT INTO vals VALUES (2, '01', '01', '1.0', '1', '1', '1', 'ABC', 'abc  ');"
               "INSERT INTO vals VALUES (3, 2.5, 2.5, 2.5, 2, 2.5, 2.5, 'Abc ', 'ABC');"
               "INSERT INTO vals VALUES (4, 'abc', 'abc', 'abc', 'abc', 'abc', 'abc', 'b', 'b ');"
               "INSERT INTO vals VALUES (5, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);"
               "INSERT INTO vals VALUES (6, x'61', x'61', x'61', x'61', x'61', x'61', 'a', 'a');"
               "INSERT INTO vals VALUES (7, 7, 'xyz', 7, 7, 'xyz', 'XYZ', 'xyz', 'XYZ');",
               nullptr, nullptr, nullptr);
  const std::vector<Row> rows = vals_rows(f.oracle());
  ASSERT_EQ(rows.size(), 7u);
  const std::vector<std::string> operands = {
      "i", "t", "n", "f", "bl", "x", "tn", "tr", "id", "rowid", "1", "'1'", "1.0", "'abc'", "'ABC '", "NULL",
      "+t", "+i", "CAST(i AS TEXT)", "CAST(t AS INTEGER)", "t COLLATE NOCASE", "tr COLLATE BINARY", "-i", "'01'",
      "TRUE", "false", "TRUE COLLATE nocase"};
  const std::vector<std::string> shapes = {"@L = @R", "@L < @R", "@L >= @R", "@L <> @R", "@L IS @R", "@L IS NOT @R",
                                           "@L BETWEEN @R AND @R", "@L IN (@R, '1')",
                                           "CASE @L WHEN @R THEN 1 ELSE 0 END", "nullif(@L, @R)"};
  for (const std::string& shape : shapes) {
    for (const std::string& l : operands) {
      for (const std::string& r : operands) {
        std::string expr;  // the shape with its operands put in
        for (std::size_t i = 0; i < shape.size(); ++i) {
          if (shape[i] == '@') {
            expr += shape[i + 1] == 'L' ? l : r;
            ++i;
          } else {
            expr += shape[i];
          }
        }
        const std::vector<std::string> theirs = sqlite_results(f.oracle(), expr);
        ParseResult parsed;
        const std::string text = "SELECT " + expr + " FROM vals";
        const Result<BoundStatement> bound = f.ours(text, &parsed);
        ASSERT_TRUE(bound.ok()) << text << ": " << bound.status().to_string();
        const ExprId root = bound.value().select.results.at(0).expr;
        std::vector<std::string> ours;
        for (const Row& row : rows) ours.push_back(as_text(evaluate(parsed.statement, bound.value(), root, row)));
        EXPECT_EQ(ours, theirs) << expr;
        if (ours != theirs) return;  // the first difference is enough
      }
    }
  }
}

// --- What the binder gives ---------------------------------------------------------------------

BoundStatement bound_ok(const std::string& text, ParseResult* parsed) {
  Result<BoundStatement> b = fixture().ours(text, parsed);
  if (!b.ok()) throw std::runtime_error(text + ": " + b.status().to_string());
  return std::move(b).value();
}

TEST(SqlBinderTest, NamesBindToColumnsRowidsAliasesAndBooleans) {
  ParseResult p;
  const BoundStatement b = bound_ok("SELECT a, b, rowid, t.c, true AS z FROM t WHERE z AND false ORDER BY z", &p);
  const auto& results = b.select.results;
  ASSERT_EQ(results.size(), 5u);
  const auto ref = [&](ExprId id) { return b.exprs[static_cast<std::size_t>(id)]; };
  EXPECT_EQ(ref(results[0].expr).ref, Ref::kRowid) << "the INTEGER PRIMARY KEY is the rowid";
  EXPECT_EQ(ref(results[0].expr).column, 0);
  EXPECT_EQ(ref(results[1].expr).ref, Ref::kColumn);
  EXPECT_EQ(ref(results[1].expr).column, 1);
  EXPECT_EQ(ref(results[2].expr).ref, Ref::kRowid);
  EXPECT_EQ(ref(results[3].expr).column, 2);
  EXPECT_EQ(ref(results[4].expr).ref, Ref::kTrue);
  const Expr& where = p.statement.exprs[static_cast<std::size_t>(b.select.where)];
  EXPECT_EQ(ref(where.left).ref, Ref::kAlias);
  EXPECT_EQ(ref(where.left).result, 4);
  EXPECT_EQ(ref(where.right).ref, Ref::kFalse);
  ASSERT_EQ(b.select.order_by.size(), 1u);
  EXPECT_EQ(b.select.order_by[0].result, 4);
  const BoundStatement r = bound_ok("SELECT rowid, oid FROM r", &p);
  EXPECT_EQ(r.exprs[static_cast<std::size_t>(r.select.results[0].expr)].ref, Ref::kColumn) << "a column named rowid";
  EXPECT_EQ(r.exprs[static_cast<std::size_t>(r.select.results[1].expr)].ref, Ref::kRowid);
  EXPECT_EQ(r.exprs[static_cast<std::size_t>(r.select.results[1].expr)].column, -1);
}

TEST(SqlBinderTest, ExpressionsHaveSqlitesAffinityAndCollation) {
  ParseResult p;
  const BoundStatement b = bound_ok(
      "SELECT b, c, d, e, a, +c, CAST(b AS TEXT), c COLLATE rtrim, abs(c), lower(d COLLATE binary), d || 'x' FROM t", &p);
  const auto at = [&](std::size_t i) { return b.exprs[static_cast<std::size_t>(b.select.results[i].expr)]; };
  EXPECT_EQ(at(0).affinity, Affinity::kBlob);
  EXPECT_EQ(at(0).collation, std::optional<Collation>(Collation::kBinary));
  EXPECT_EQ(at(1).affinity, Affinity::kText);
  EXPECT_EQ(at(2).affinity, Affinity::kReal);
  EXPECT_EQ(at(2).collation, std::optional<Collation>(Collation::kNocase));
  EXPECT_EQ(at(3).collation, std::optional<Collation>(Collation::kRtrim));
  EXPECT_EQ(at(4).affinity, Affinity::kInteger);
  EXPECT_EQ(at(4).collation, std::nullopt) << "the rowid has no collation";
  EXPECT_EQ(at(5).affinity, Affinity::kNone) << "unary + drops the affinity";
  EXPECT_EQ(at(5).collation, std::optional<Collation>(Collation::kBinary)) << "but keeps the collation";
  EXPECT_EQ(at(6).affinity, Affinity::kText);
  EXPECT_EQ(at(7).affinity, Affinity::kText);
  EXPECT_EQ(at(7).collation, std::optional<Collation>(Collation::kRtrim));
  EXPECT_EQ(at(8).collation, std::nullopt) << "a function without a COLLATE inside";
  EXPECT_EQ(at(9).collation, std::optional<Collation>(Collation::kBinary)) << "a COLLATE inside a function";
  EXPECT_EQ(at(10).collation, std::nullopt);
}

TEST(SqlBinderTest, AnAliasBringsItsCollateIntoComparisons) {
  ParseResult p;
  // resolveAlias puts a copy of the result there, COLLATE and all: on the
  // right, it wins over the left column's collation.
  const BoundStatement b = bound_ok("SELECT c COLLATE rtrim AS z FROM t WHERE d = z", &p);
  EXPECT_EQ(b.exprs[static_cast<std::size_t>(b.select.where)].comparison.collation, Collation::kRtrim);
  const BoundStatement plain = bound_ok("SELECT c AS z FROM t WHERE d = z", &p);
  EXPECT_EQ(plain.exprs[static_cast<std::size_t>(plain.select.where)].comparison.collation, Collation::kNocase);
}

TEST(SqlBinderTest, TruthTestsAndBooleansAsSqliteResolvesThem) {
  ParseResult p;
  const auto where = [&](const BoundStatement& b) { return b.exprs[static_cast<std::size_t>(b.select.where)]; };
  EXPECT_TRUE(where(bound_ok("SELECT b FROM t WHERE b IS TRUE", &p)).truth);
  EXPECT_TRUE(where(bound_ok("SELECT b FROM t WHERE b IS NOT false COLLATE nocase", &p)).truth);
  EXPECT_FALSE(where(bound_ok("SELECT b FROM t WHERE b IS +TRUE", &p)).truth);
  EXPECT_FALSE(where(bound_ok("SELECT b FROM t WHERE b IS 1", &p)).truth);
  const BoundStatement alias = bound_ok("SELECT true AS z FROM t WHERE b IS z", &p);
  EXPECT_TRUE(where(alias).truth) << "an alias of TRUE";
  EXPECT_TRUE(where(alias).truth_value);
  EXPECT_FALSE(where(bound_ok("SELECT 1 AS z FROM t WHERE b IS z", &p)).truth);
  // `b IN (true)` is `b = +true`, whose TRUE the parser's constant test made
  // a boolean: an alias named true no longer takes it.
  const BoundStatement folded = bound_ok("SELECT 5 AS true FROM t WHERE b IN (true)", &p);
  const Expr& eq = p.statement.exprs[static_cast<std::size_t>(folded.select.where)];
  const Expr& plus = p.statement.exprs[static_cast<std::size_t>(eq.right)];
  EXPECT_EQ(folded.exprs[static_cast<std::size_t>(plus.left)].ref, Ref::kTrue);
}

// A deep expression (SQLite's limit is a height of 1000) binds without
// deep recursion, and its collation is found at the bottom.
TEST(SqlBinderTest, DeepExpressionsBind) {
  std::string deep = "c COLLATE rtrim";
  for (int i = 0; i < 990; ++i) deep += " + 1";
  ParseResult p;
  const BoundStatement b = bound_ok("SELECT a FROM t WHERE b = " + deep, &p);
  EXPECT_EQ(b.exprs[static_cast<std::size_t>(b.select.where)].comparison.collation, Collation::kRtrim);
  same_verdict("SELECT a FROM t WHERE b = " + deep);
}

TEST(SqlBinderTest, OrderByTermsSortByResultsOrExpressions) {
  ParseResult p;
  const BoundStatement b =
      bound_ok("SELECT d AS z, c FROM t ORDER BY 2 DESC NULLS FIRST, z, z COLLATE rtrim, b + 1, 1 COLLATE binary", &p);
  const auto& o = b.select.order_by;
  ASSERT_EQ(o.size(), 5u);
  EXPECT_EQ(o[0].result, 1);
  EXPECT_EQ(o[0].order, SortOrder::kDesc);
  EXPECT_EQ(o[0].nulls, NullsOrder::kFirst);
  EXPECT_EQ(o[1].result, 0);
  EXPECT_EQ(o[1].collation, Collation::kNocase) << "the result's collation";
  EXPECT_EQ(o[2].result, 0);
  EXPECT_EQ(o[2].collation, Collation::kRtrim) << "the term's COLLATE";
  EXPECT_EQ(o[3].result, -1);
  EXPECT_NE(o[3].expr, kNoExpr);
  EXPECT_EQ(o[4].collation, Collation::kBinary);
  const BoundStatement star = bound_ok("SELECT * FROM t ORDER BY 4, 1", &p);
  EXPECT_EQ(star.select.order_by[0].collation, Collation::kNocase) << "a column * gave";
  EXPECT_EQ(star.select.order_by[1].collation, Collation::kBinary) << "the INTEGER PRIMARY KEY";
}

TEST(SqlBinderTest, InsertAndUpdateTargets) {
  ParseResult p;
  const BoundStatement plain = bound_ok("INSERT INTO t VALUES (1, 2, 3, 4, 5)", &p);
  EXPECT_EQ(plain.insert.column_values, (std::vector<std::int32_t>{0, 1, 2, 3, 4}));
  EXPECT_EQ(plain.insert.rowid_value, 0);
  const BoundStatement listed = bound_ok("INSERT INTO t(c, a, rowid, c, b) VALUES (1, 2, 3, 4, 5)", &p);
  EXPECT_EQ(listed.insert.column_values, (std::vector<std::int32_t>{1, 4, 0, -1, -1}))
      << "a column takes its first place";
  EXPECT_EQ(listed.insert.rowid_value, 2) << "the rowid its last";
  const BoundStatement rowid_first = bound_ok("INSERT INTO t(rowid, a) VALUES (1, 2)", &p);
  EXPECT_EQ(rowid_first.insert.rowid_value, 1) << "the INTEGER PRIMARY KEY after rowid";
  const BoundStatement no_rowid = bound_ok("INSERT INTO u(y) VALUES (1)", &p);
  EXPECT_EQ(no_rowid.insert.column_values, (std::vector<std::int32_t>{-1, 0, -1}));
  EXPECT_EQ(no_rowid.insert.rowid_value, -1);
  const BoundStatement select = bound_ok("INSERT INTO u SELECT a, b, c FROM t", &p);
  EXPECT_EQ(select.insert.select.results.size(), 3u);
  EXPECT_EQ(select.insert.rowid_value, -1);
  const BoundStatement update = bound_ok("UPDATE t SET c = 1, a = 2, c = 3, oid = 4", &p);
  EXPECT_EQ(update.update.column_values[1], kNoExpr);
  EXPECT_NE(update.update.column_values[2], kNoExpr);
  EXPECT_EQ(p.statement.exprs[static_cast<std::size_t>(update.update.column_values[2])].text, "3") << "the last SET";
  EXPECT_EQ(p.statement.exprs[static_cast<std::size_t>(update.update.rowid_value)].text, "4");
  const BoundStatement key = bound_ok("UPDATE t SET a = 5", &p);
  EXPECT_EQ(key.update.column_values[0], kNoExpr) << "the INTEGER PRIMARY KEY is the rowid";
  EXPECT_NE(key.update.rowid_value, kNoExpr);
}

TEST(SqlBinderTest, TablesTheSubsetCannotUseAreUnsupported) {
  ParseResult p;
  const auto code = [&](const std::string& text) { return fixture().ours(text, &p).status().code(); };
  EXPECT_EQ(code("SELECT * FROM ix"), StatusCode::kUnsupported) << "indexes: M6";
  EXPECT_EQ(code("INSERT INTO w VALUES (1, 2, 3)"), StatusCode::kUnsupported) << "NOT NULL and CHECK: M6";
  EXPECT_EQ(code("UPDATE w SET m = 1"), StatusCode::kUnsupported);
  EXPECT_EQ(code("DELETE FROM w"), StatusCode::kOk);
  EXPECT_EQ(code("INSERT INTO ck VALUES (1, 2)"), StatusCode::kUnsupported) << "CHECK alone";
  EXPECT_EQ(code("INSERT INTO oc VALUES (1, 2)"), StatusCode::kUnsupported) << "ON CONFLICT REPLACE on the key";
  EXPECT_EQ(code("SELECT * FROM wr"), StatusCode::kUnsupported) << "WITHOUT ROWID";
  EXPECT_EQ(code("SELECT rowid FROM wr"), StatusCode::kUnsupported);
  EXPECT_EQ(code("INSERT INTO nn VALUES (1, 2)"), StatusCode::kOk) << "NOT NULL on the rowid holds anyway";
  EXPECT_EQ(code("SELECT * FROM w"), StatusCode::kOk);
  EXPECT_EQ(code("INSERT INTO dflt(a) VALUES (1)"), StatusCode::kUnsupported) << "DEFAULT: M6";
  EXPECT_EQ(code("INSERT INTO dflt(b, a) VALUES (1, 2)"), StatusCode::kOk);
  EXPECT_EQ(code("DELETE FROM sqlite_master"), StatusCode::kError);
  EXPECT_EQ(code("SELECT * FROM temp.t"), StatusCode::kUnsupported);
  EXPECT_EQ(code("SELECT 'a' COLLATE nosuch"), StatusCode::kUnsupported);
}

}  // namespace
}  // namespace sql
}  // namespace sqlite_mt
