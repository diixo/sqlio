// Differential libFuzzer target for the SQL parser (roadmap M4-3;
// docs/sql/spec.md §1, §2, §8): a text SQLite rejects at parse time must be
// rejected; a text SQLite accepts must parse or be UNSUPPORTED (or exceed
// sqlite-mt's nesting limit, a documented difference), and when both take a
// statement the prepare tails match. The input is either raw text or, to
// reach deeper into the grammar, a sequence of SQL tokens picked by its
// bytes. A third kind of input puts the tokens in a CREATE TABLE column's
// CHECK: whenever SQLite creates that table, the text it stores must read
// back as a table definition (the catalog's ParseMode::kSchema, M4-4).
// SQLite is the test oracle only (ADR-0007). A difference aborts.

#include "catalog/table_schema.h"
#include "sql/parser.h"

#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

using namespace sqlite_mt::sql;  // NOLINT(google-build-using-namespace)

[[noreturn]] void fail(const char* what, const std::string& text) {
  std::fprintf(stderr, "sql_parse_fuzz: %s: %s\n", what, text.c_str());
  std::abort();
}

bool contains_any(const std::string& m, std::initializer_list<const char*> parts) {
  for (const char* p : parts) {
    if (m.find(p) != std::string::npos) return true;
  }
  return false;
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

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static sqlite3* db = [] {
    sqlite3* d = nullptr;
    if (sqlite3_open(":memory:", &d) != SQLITE_OK ||
        sqlite3_exec(d, "CREATE TABLE t(a INTEGER PRIMARY KEY, b, c TEXT); CREATE TABLE u(x, y);", nullptr, nullptr,
                     nullptr) != SQLITE_OK) {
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
    if (!sqlite_mt::catalog::table_schema(stored).ok()) fail("SQLite stored a table sqlite-mt cannot read", stored);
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

  if (rc != SQLITE_OK && contains_any(message, {"duplicate column name", "too many columns on", "already exists",
                                                "there is already an index named", "reserved for internal use",
                                                "AUTOINCREMENT is only allowed", "has more than one primary key",
                                                "unknown table option", "unknown database",
                                                "expressions prohibited in PRIMARY KEY", "unsupported use of NULLS",
                                                "a JOIN clause is required before",
                                                "generated columns cannot be part of the PRIMARY KEY",
                                                "must have at least one non-generated column",
                                                "clause should come after", "too many terms in compound SELECT", "error in generated column", "no such collation sequence"})) {
    return 0;  // SQLite stopped mid-parse: the rest of the text was never parsed
  }
  const bool sqlite_rejects =
      rc != SQLITE_OK &&
      contains_any(message, {"syntax error", "unrecognized token", "incomplete input", "Expression tree is too large",
                             "Recursion limit", "variable number must be between", "too many SQL variables",
                             "too many arguments on function", "all VALUES must have the same number of terms",
                             "string or blob too big", "statement too long", "too many columns in set list"});
  if (sqlite_rejects) {
    if (ours.status.ok()) fail("SQLite rejects, sqlite-mt accepts", sql);
    return 0;
  }
  const sqlite_mt::StatusCode code = ours.status.code();
  // Our nesting limit is a documented difference; a height error where
  // SQLite reports a missing name first is a refusal by both (parser.h).
  const bool limit = code == sqlite_mt::StatusCode::kLimitExceeded;
  const bool fine = ours.status.ok() || code == sqlite_mt::StatusCode::kUnsupported ||
                    (limit && std::strcmp(ours.status.message(), "SQL nested too deeply") == 0) ||
                    (limit && std::strcmp(ours.status.message(), "expression tree is too large") == 0 && rc != SQLITE_OK);
  if (!fine) fail("SQLite accepts, sqlite-mt rejects", sql);
  if (ours.status.ok() && rc == SQLITE_OK) {
    if (ours.has_statement != prepared) fail("statement or none differs", sql);
    if (prepared && ours.tail != static_cast<std::size_t>(tail - sql.c_str())) fail("prepare tail differs", sql);
  }
  return 0;
}
