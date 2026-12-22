// Differential libFuzzer target for the SQL parser (roadmap M4-3;
// docs/sql/spec.md §1, §2, §8): a text SQLite rejects at parse time must be
// rejected; a text SQLite accepts must parse or be UNSUPPORTED (or exceed
// sqlite-mt's nesting limit, a documented difference), and when both take a
// statement the prepare tails match. The input is either raw text or, to
// reach deeper into the grammar, a sequence of SQL tokens picked by its
// bytes. A third kind of input puts the tokens in a CREATE TABLE column's
// CHECK: whenever SQLite creates that table, the text it stores must read
// back as a table definition (the catalog's ParseMode::kSchema, M4-4).
// Statements are bound too (M4-6), on the same tables as SQLite's: what
// SQLite prepares must bind or be UNSUPPORTED, and what it refuses for any
// reason past the grammar must not bind.
// SQLite is the test oracle only (ADR-0007). A difference aborts.

#include "schema/table_schema.h"
#include "sql/binder.h"
#include "sql/parser.h"
#include "support/sqlite_verdict.h"

#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>

namespace {

using namespace sqlite_mt::sql;  // NOLINT(google-build-using-namespace)

[[noreturn]] void fail(const char* what, const std::string& text) {
  std::fprintf(stderr, "sql_parse_fuzz: %s: %s\n", what, text.c_str());
  std::abort();
}


const char* const kTokens[] = {
    "SELECT", "FROM", "WHERE", "ORDER", "BY", "LIMIT", "OFFSET", "AS", "ALL", "DISTINCT", "INSERT", "INTO",
    "VALUES", "DEFAULT", "UPDATE", "SET", "DELETE", "CREATE", "TABLE", "DROP", "IF", "NOT", "EXISTS", "PRIMARY",
    "KEY", "AUTOINCREMENT", "ASC", "DESC", "NULLS", "FIRST", "LAST", "BEGIN", "COMMIT", "END", "ROLLBACK",
    "TRANSACTION", "AND", "OR", "IS", "NULL", "IN", "BETWEEN", "LIKE", "ESCAPE", "COLLATE", "CAST", "CASE", "WHEN",
    "THEN", "ELSE", "ISNULL", "NOTNULL", "DISTINCT", "TRUE", "replace", "key", "left", "glob", "over", "filter",
    "window", "INDEXED", "abs", "coalesce", "substr", "count", "t", "u", "a", "b", "x", "\"q\"", "[s]", "'s'",
    "1", "0", "1.5", "1_0", "0x1", "x'00'", "?", "?2", "(", ")", ",", ";", ".", "*", "+", "-", "~", "=", "<>",
    "<", ">=", "||", "&", "<<", "%", "/", "--c\n", "/*c*/", "WITH", "JOIN", "ON", "GROUP", "UNION", "RETURNING",
    "INTEGER", "TEXT", "VARCHAR", "TEMP", "VIEW", "INDEX", "EXPLAIN", "PRAGMA", "RAISE", "current_time", ":a",
    "GENERATED", "ALWAYS", "MATCH", "\"true\"", "false", "FROM t", "1e5", "-- x", "IS NOT DISTINCT FROM"};
constexpr std::size_t kTokenCount = sizeof kTokens / sizeof kTokens[0];

const char* const kSchema = "CREATE TABLE t(a INTEGER PRIMARY KEY, b, c TEXT); CREATE TABLE u(x, y);";

BindTable bind_table_of(const char* sql) {
  const sqlite_mt::Result<sqlite_mt::schemadef::TableSchema> schema = sqlite_mt::schemadef::table_schema(sql);
  if (!schema.ok()) std::abort();
  BindTable t;
  t.name = schema.value().name;
  t.rowid_alias = schema.value().rowid_alias;
  for (const sqlite_mt::schemadef::ColumnSchema& c : schema.value().columns) {
    BindColumn column;
    column.name = c.name;
    column.affinity = c.affinity;
    column.collation = c.collation;
    t.columns.push_back(column);
  }
  return t;
}

// The tables of kSchema, and the schema table, as sqlite-mt's lookup gives them.
sqlite_mt::Result<std::optional<BindTable>> lookup(const std::string& name) {
  static const BindTable t = bind_table_of("CREATE TABLE t(a INTEGER PRIMARY KEY, b, c TEXT)");
  static const BindTable u = bind_table_of("CREATE TABLE u(x, y)");
  static const BindTable schema = [] {
    BindTable s = bind_table_of("CREATE TABLE sqlite_master(type text, name text, tbl_name text, rootpage int, sql text)");
    s.schema_table = true;
    return s;
  }();
  const auto is = [&name](const char* other) { return sqlite_mt::schemadef::same_name(name, other); };
  if (is("t")) return std::optional<BindTable>(t);
  if (is("u")) return std::optional<BindTable>(u);
  if (is("sqlite_master") || is("sqlite_schema")) return std::optional<BindTable>(schema);
  if (is("sqlite_temp_master") || is("sqlite_temp_schema")) {
    return sqlite_mt::Status(sqlite_mt::StatusCode::kUnsupported, "the temp schema is not supported");
  }
  return std::optional<BindTable>();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static sqlite3* db = [] {
    sqlite3* d = nullptr;
    if (sqlite3_open(":memory:", &d) != SQLITE_OK ||
        sqlite3_exec(d, kSchema, nullptr, nullptr, nullptr) != SQLITE_OK) {
      std::abort();
    }
    return d;
  }();
  if (size == 0) return 0;
  if (data[0] % 3 == 2) {
    std::string check;
    for (std::size_t i = 1; i < size; ++i) {
      if (!check.empty()) check += ' ';
      check += kTokens[data[i] % kTokenCount];
    }
    // One statement only: sqlite3_exec would run what follows a ';' too.
    if (check.find(';') != std::string::npos) return 0;
    const std::string create = "CREATE TABLE x(a, b, c CHECK(" + check + "))";
    if (sqlite3_exec(db, create.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) return 0;
    sqlite3_stmt* stmt = nullptr;
    std::string stored;
    if (sqlite3_prepare_v2(db, "SELECT sql FROM sqlite_schema WHERE name = 'x'", -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
      stored = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    }
    sqlite3_finalize(stmt);
    if (sqlite3_exec(db, "DROP TABLE x", nullptr, nullptr, nullptr) != SQLITE_OK) std::abort();
    if (!sqlite_mt::schemadef::table_schema(stored).ok()) fail("SQLite stored a table sqlite-mt cannot read", stored);
    return 0;
  }
  std::string text;
  if (data[0] % 3 == 0) {
    text.assign(reinterpret_cast<const char*>(data + 1), size - 1);
  } else {
    for (std::size_t i = 1; i < size; ++i) {
      if (!text.empty()) text += ' ';
      text += kTokens[data[i] % kTokenCount];
    }
  }
  const std::string sql(text.c_str());  // both read up to the first NUL

  sqlite3_stmt* stmt = nullptr;
  const char* tail = nullptr;
  const int rc = sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, &tail);
  const bool prepared = stmt != nullptr;
  sqlite3_finalize(stmt);
  const std::string message = rc == SQLITE_OK ? std::string() : sqlite3_errmsg(db);
  const ParseResult ours = parse_statement(sql);

  const bool sqlite_rejects = rc != SQLITE_OK && sqlite_mt::test_support::is_sqlite_parse_error(message);
  // Any other error of SQLite's says nothing about the syntax (sqlite_verdict.h),
  // but a statement we parse must then not bind.
  if (rc != SQLITE_OK && !sqlite_rejects) {
    // DDL and transaction statements are the executor's to refuse (a table
    // that exists, M4-5), not the binder's.
    const bool binds = ours.status.ok() && ours.has_statement &&
                       (ours.statement.kind == StatementKind::kSelect || ours.statement.kind == StatementKind::kInsert ||
                        ours.statement.kind == StatementKind::kUpdate || ours.statement.kind == StatementKind::kDelete);
    if (binds && bind_statement(ours.statement, sql, lookup).ok()) {
      fail("SQLite refuses, sqlite-mt binds", sql + " (" + message + ")");
    }
    return 0;
  }
  if (sqlite_rejects) {
    if (ours.status.ok()) fail("SQLite rejects, sqlite-mt accepts", sql);
    return 0;
  }
  const sqlite_mt::StatusCode code = ours.status.code();
  // Our nesting limit is a documented difference.
  const bool fine = ours.status.ok() || code == sqlite_mt::StatusCode::kUnsupported ||
                    (code == sqlite_mt::StatusCode::kLimitExceeded &&
                     std::strcmp(ours.status.message(), "SQL nested too deeply") == 0);
  if (!fine) fail("SQLite accepts, sqlite-mt rejects", sql);
  if (ours.status.ok() && rc == SQLITE_OK) {
    if (ours.has_statement != prepared) fail("statement or none differs", sql);
    if (prepared && ours.tail != static_cast<std::size_t>(tail - sql.c_str())) fail("prepare tail differs", sql);
    if (prepared) {
      const sqlite_mt::Result<BoundStatement> bound = bind_statement(ours.statement, sql, lookup);
      if (!bound.ok() && bound.status().code() != sqlite_mt::StatusCode::kUnsupported) {
        fail("SQLite prepares, sqlite-mt does not bind", sql);
      }
    }
  }
  return 0;
}
