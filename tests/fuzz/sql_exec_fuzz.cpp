// libFuzzer target that executes SQL (roadmap M4-14b; docs/testing/strategy.md
// "Fuzzing"; threat model T3): every input runs, statement after statement,
// through api::Session on a fresh in-memory database with two tables and a
// few rows: prepare (and its tail), bind, step with every column read,
// BEGIN/COMMIT/ROLLBACK, DDL. Whatever the statements, nothing may crash,
// read out of bounds, leak or hit undefined behaviour (ASan, UBSan); the
// session must stay usable (a final SELECT on the schema table runs).
//
// The first byte picks how the rest becomes SQL: raw text (0 modulo 3), SQL
// tokens picked by its bytes (1), or a workload of the M4-11a generator
// seeded by its next eight bytes (2), which reaches every statement form
// whatever the corpus. tests/fuzz/seeds/sql_exec_fuzz holds raw-text seeds
// and tests/fuzz/sql_exec_fuzz.dict a dictionary (CI passes both). Limits are small
// so that no input exhausts memory or time.

#include "api/session.h"
#include "conformance/sql_generator.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

namespace {

using sqlite_mt::Result;
using sqlite_mt::Status;
using sqlite_mt::api::Session;
using sqlite_mt::api::Statement;
using sqlite_mt::sqlite_format::Value;

const char* const kTokens[] = {
    "SELECT", "FROM", "WHERE", "ORDER", "BY", "LIMIT", "OFFSET", "AS", "INSERT", "INTO", "VALUES", "DEFAULT",
    "UPDATE", "SET", "DELETE", "CREATE", "TABLE", "DROP", "IF", "NOT", "EXISTS", "PRIMARY", "KEY",
    "AUTOINCREMENT", "ASC", "DESC", "NULLS", "FIRST", "LAST", "BEGIN", "IMMEDIATE", "EXCLUSIVE", "DEFERRED",
    "COMMIT", "END", "ROLLBACK", "AND", "OR", "IS", "NULL", "IN", "BETWEEN", "LIKE", "ESCAPE", "COLLATE",
    "NOCASE", "RTRIM", "CAST", "CASE", "WHEN", "THEN", "ELSE", "ISNULL", "NOTNULL", "DISTINCT", "TRUE",
    "FALSE", "abs", "coalesce", "ifnull", "nullif", "length", "lower", "upper", "round", "substr", "typeof",
    "t", "u", "v", "id", "a", "b", "x", "y", "rowid", "sqlite_schema", "\"a\"", "[b]", "'s'", "''", "1", "0",
    "-1", "2.5", "1e308", "9223372036854775807", "-9223372036854775808", "0x10", "x'00ff'", "?", "?1", "?2",
    "?3", "(", ")", ",", ";", ".", "*", "+", "-", "~", "=", "==", "<>", "!=", "<", "<=", ">", ">=", "||",
    "&", "|", "<<", ">>", "%", "/", "INTEGER", "TEXT", "REAL", "BLOB", "NUMERIC", "-- c\n", "/*c*/",
    "SELECT * FROM t", "INSERT INTO t VALUES (", "UPDATE t SET", "DELETE FROM t", "ORDER BY 1",
    "IS NOT DISTINCT FROM", "INTO t(id, a, b) VALUES"};
constexpr std::size_t kTokenCount = sizeof kTokens / sizeof kTokens[0];

constexpr int kMaxStatements = 48;
constexpr int kMaxRows = 2000;

const char* const kSetup[] = {
    "CREATE TABLE t(id INTEGER PRIMARY KEY, a, b TEXT)",
    "CREATE TABLE u(x, y)",
    "INSERT INTO t VALUES (1, 10, 'one'), (2, 2.5, 'two'), (3, NULL, x'00ff'), (4, 'abc', NULL)",
    "INSERT INTO u(rowid, x, y) VALUES (1, 1, 'a'), (2, 2, 'b')",
};

// Runs `sql`'s first statement to its end (or kMaxRows rows), reading every
// column; returns where the next statement starts.
std::size_t run_one(Session& session, const std::string& sql) {
  std::size_t tail = 0;
  Result<std::unique_ptr<Statement>> prepared = session.prepare(sql, &tail);
  if (!prepared.ok() || prepared.value() == nullptr) return tail;
  Statement& st = *prepared.value();
  (void)st.bind(1, Value::of_integer(7));
  (void)st.bind(2, Value::of_text("text"));
  (void)st.bind(3, Value::of_blob(std::string("\x00\x01", 2)));
  for (int row = 0; row < kMaxRows; ++row) {
    const Result<bool> stepped = st.step();
    if (!stepped.ok() || !stepped.value()) break;
    for (int c = 0; c < st.column_count(); ++c) {
      (void)st.column_name(c);
      (void)st.column(c);
    }
  }
  return tail;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size == 0) return 0;
  std::string text;
  if (data[0] % 3 == 0) {
    text.assign(reinterpret_cast<const char*>(data + 1), size - 1);
  } else if (data[0] % 3 == 1) {
    for (std::size_t i = 1; i < size; ++i) {
      if (!text.empty()) text += ' ';
      text += kTokens[data[i] % kTokenCount];
    }
  } else {
    std::uint64_t seed = 0;
    for (std::size_t i = 1; i < size && i <= 8; ++i) seed = seed << 8 | data[i];
    sqlite_mt::conformance::SqlGenerator gen(seed);
    for (const std::string& sql : gen.schema()) text += sql + ";\n";
    for (int i = 0; i < kMaxStatements - 4; ++i) text += gen.statement() + ";\n";
  }
  text = std::string(text.c_str());  // up to the first NUL, as a C caller passes it

  sqlite_mt::MemoryVfs vfs;
  sqlite_mt::StorageOptions create;
  create.create = true;
  Result<std::unique_ptr<sqlite_mt::Database>> opened = sqlite_mt::Database::open(vfs, "fuzz.db", create);
  if (!opened.ok()) std::abort();
  sqlite_mt::Database& db = *opened.value();
  {
    sqlite_mt::api::SessionOptions options;
    options.max_value_size = 1 << 20;
    options.max_result_buffer = 4 << 20;
    options.timeout = std::chrono::milliseconds(100);
    options.limits.max_sql_length = 1 << 16;
    Session session(db, options);
    for (const char* sql : kSetup) {
      if (run_one(session, sql) == 0) std::abort();  // the setup always parses
    }
    std::string rest = text;
    for (int n = 0; n < kMaxStatements && !rest.empty(); ++n) {
      const std::size_t tail = run_one(session, rest);
      if (tail == 0 || tail > rest.size()) break;
      rest.erase(0, tail);
    }
    // The session is still usable, whatever ran (an open transaction too).
    Result<std::unique_ptr<Statement>> check = session.prepare("SELECT name FROM sqlite_schema");
    if (!check.ok()) std::abort();
    for (;;) {
      const Result<bool> stepped = check.value()->step();
      if (!stepped.ok()) std::abort();
      if (!stepped.value()) break;
    }
  }
  (void)db.close();
  return 0;
}
