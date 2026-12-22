#include "conformance/sql_differential.h"

#include "capi/result_codes.h"
#include "sql/lexer.h"
#include "sql/parser.h"
#include "vfs/os_vfs.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace sqlite_mt {
namespace conformance {
namespace {

using sqlite_format::Value;

bool same_value(const Value& a, const Value& b) {
  if (a.type != b.type) return false;
  switch (a.type) {
    case Value::Type::kNull: return true;
    case Value::Type::kInteger: return a.integer == b.integer;
    case Value::Type::kReal: return std::memcmp(&a.real, &b.real, sizeof a.real) == 0;
    default: return a.bytes == b.bytes;
  }
}

bool same_row(const std::vector<Value>& a, const std::vector<Value>& b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!same_value(a[i], b[i])) return false;
  }
  return true;
}

std::string row_key(const std::vector<Value>& row) { return show_rows({row}); }

Value sqlite_column(sqlite3_stmt* stmt, int c) {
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

bool writes(sql::StatementKind kind) {
  return kind == sql::StatementKind::kInsert || kind == sql::StatementKind::kUpdate ||
         kind == sql::StatementKind::kDelete;
}

}  // namespace

std::vector<std::string> split_statements(std::string_view script) {
  std::vector<std::string> out;
  while (!script.empty()) {
    const sql::ParseResult parsed = sql::parse_statement(script);
    std::size_t end = parsed.tail;
    if (!parsed.status.ok()) {
      // To the next ';' token (or the end), as a reader of the script would.
      std::string text(script);  // NUL-terminated for the lexer
      std::size_t at = 0;
      const auto* z = reinterpret_cast<const unsigned char*>(text.c_str());
      while (at < text.size()) {
        sql::Tk type = sql::Tk::kIllegal;
        std::size_t n = sql::get_token(z + at, &type);
        if (n == 0) n = 1;  // an embedded NUL
        at += n;
        if (type == sql::Tk::kSemi) break;
      }
      end = std::min(at, script.size());
    } else if (!parsed.has_statement) {
      break;
    }
    if (end == 0) end = script.size();
    out.emplace_back(script.substr(0, end));
    script.remove_prefix(end);
  }
  return out;
}

SqlDifferential::SqlDifferential() {
  if (sqlite3_open(":memory:", &sqlite_) != SQLITE_OK) throw std::runtime_error("sqlite3_open failed");
  vfs_ = std::make_unique<MemoryVfs>();
  StorageOptions create;
  create.create = true;
  sqlite_mt::Result<std::unique_ptr<Database>> opened = Database::open(*vfs_, "differential.db", create);
  if (!opened.ok()) throw std::runtime_error("Database::open failed: " + opened.status().to_string());
  db_ = std::move(opened).value();
  session_ = std::make_unique<api::Session>(*db_);
}

SqlDifferential::SqlDifferential(const std::string& directory) {
  const std::string theirs = directory + "/sqlite.db";
  if (sqlite3_open(theirs.c_str(), &sqlite_) != SQLITE_OK) throw std::runtime_error("sqlite3_open failed");
  vfs_ = std::make_unique<OsVfs>();
  StorageOptions create;
  create.create = true;
  sqlite_mt::Result<std::unique_ptr<Database>> opened = Database::open(*vfs_, directory + "/sqlite_mt.db", create);
  if (!opened.ok()) throw std::runtime_error("Database::open failed: " + opened.status().to_string());
  db_ = std::move(opened).value();
  session_ = std::make_unique<api::Session>(*db_);
}

void SqlDifferential::close_sqlite_mt() {
  session_.reset();
  db_.reset();
}

SqlDifferential::~SqlDifferential() {
  session_.reset();
  db_.reset();
  sqlite3_close(sqlite_);
}

SqlOutcome SqlDifferential::run_sqlite(const std::string& statement) { return run_on(sqlite_, statement); }

SqlOutcome SqlDifferential::run_sqlite_mt(const std::string& statement) { return run_on(*session_, statement); }

SqlOutcome run_on(sqlite3* db, const std::string& statement) {
  sqlite3* const sqlite_ = db;
  SqlOutcome o;
  sqlite3_stmt* stmt = nullptr;
  int rc = sqlite3_prepare_v2(sqlite_, statement.c_str(), static_cast<int>(statement.size()), &stmt, nullptr);
  if (rc == SQLITE_OK && stmt != nullptr) {
    for (int c = 0; c < sqlite3_column_count(stmt); ++c) o.columns.emplace_back(sqlite3_column_name(stmt, c));
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      std::vector<Value> row;
      for (int c = 0; c < sqlite3_column_count(stmt); ++c) row.push_back(sqlite_column(stmt, c));
      o.rows.push_back(std::move(row));
    }
    if (rc == SQLITE_DONE) rc = SQLITE_OK;
  }
  if (rc != SQLITE_OK) {  // the rows before the error stay: an application saw them
    o.code = sqlite3_errcode(sqlite_) & 0xff;
    o.extended = sqlite3_extended_errcode(sqlite_);
    o.message = sqlite3_errmsg(sqlite_);
  }
  sqlite3_finalize(stmt);
  o.changes = sqlite3_changes64(sqlite_);
  o.total_changes = sqlite3_total_changes64(sqlite_);
  o.autocommit = sqlite3_get_autocommit(sqlite_) != 0;
  return o;
}

SqlOutcome run_on(api::Session& session, const std::string& statement) {
  api::Session* const session_ = &session;
  SqlOutcome o;
  const auto fail = [&o](const Status& s) {
    o.code = capi::extended_code(s) & 0xff;
    o.extended = capi::extended_code(s);
    o.unsupported = s.code() == StatusCode::kUnsupported && s.detail() != StatusDetail::kReadOnly;
    o.message = s.to_string();
  };
  sqlite_mt::Result<std::unique_ptr<api::Statement>> prepared = session_->prepare(statement);
  if (!prepared.ok()) {
    fail(prepared.status());
  } else if (prepared.value() != nullptr) {
    api::Statement& st = *prepared.value();
    for (int c = 0; c < st.column_count(); ++c) o.prepared_columns.push_back(st.column_name(c));
    for (;;) {
      const sqlite_mt::Result<bool> row = st.step();
      if (!row.ok()) {
        fail(row.status());
        break;
      }
      if (!row.value()) break;
      std::vector<Value> values;
      for (int c = 0; c < st.column_count(); ++c) values.push_back(st.column(c));
      o.rows.push_back(std::move(values));
    }
    // The names after it ran: each run binds again, and another connection's
    // DDL between prepare and step changes them, as SQLite's re-prepare does.
    for (int c = 0; c < st.column_count(); ++c) o.columns.push_back(st.column_name(c));
  }
  o.changes = session_->changes();
  o.total_changes = session_->total_changes();
  o.autocommit = session_->autocommit();
  return o;
}

SqlDifferential::Result SqlDifferential::run(const std::string& statement) {
  SqlOutcome sqlite = run_sqlite(statement);
  SqlOutcome sqlite_mt = run_sqlite_mt(statement);
  // One connection, no DDL between prepare and step: the names an
  // application reads after prepare are those it reads after the run.
  const bool names_changed = sqlite_mt.code == 0 && sqlite_mt.prepared_columns != sqlite_mt.columns;
  Result r = compare_outcomes(statement, std::move(sqlite), std::move(sqlite_mt), true);
  if (names_changed && r.verdict == Verdict::kSame) {
    r.verdict = Verdict::kDifferent;
    r.detail = "column names after prepare differ from those after the run";
  }
  return r;
}

SqlDifferential::Result compare_outcomes(const std::string& statement, SqlOutcome sqlite, SqlOutcome sqlite_mt,
                                         bool total_changes) {
  using Verdict = SqlDifferential::Verdict;
  SqlDifferential::Result r;
  r.sqlite = std::move(sqlite);
  r.sqlite_mt = std::move(sqlite_mt);
  const SqlOutcome& t = r.sqlite;
  const SqlOutcome& o = r.sqlite_mt;
  const auto differ = [&r](std::string what) {
    r.verdict = Verdict::kDifferent;
    r.detail = std::move(what);
    return r;
  };
  if (o.unsupported) {
    r.verdict = t.code != 0 ? Verdict::kUnsupported : Verdict::kGap;
    if (t.code == 0) r.detail = "SQLite runs it; sqlite-mt: " + o.message;
    return r;
  }
  if (o.code != t.code) {
    return differ("result code " + std::to_string(o.code) + " (" + o.message + ") where SQLite gives " +
                  std::to_string(t.code) + " (" + t.message + ")");
  }
  if (o.extended != t.extended) {
    return differ("extended result code " + std::to_string(o.extended) + " (" + o.message + ") where SQLite gives " +
                  std::to_string(t.extended) + " (" + t.message + ")");
  }
  if (o.autocommit != t.autocommit) return differ("autocommit differs");
  if (total_changes && o.total_changes != t.total_changes) {
    return differ("total_changes " + std::to_string(o.total_changes) + " where SQLite gives " +
                  std::to_string(t.total_changes));
  }
  const sql::ParseResult parsed = sql::parse_statement(statement);
  const bool ordered = parsed.status.ok() && parsed.statement.kind == sql::StatementKind::kSelect &&
                       !parsed.statement.select.order_by.empty();
  if (o.code != 0) {
    // Both failed alike; the rows each gave before the error must agree
    // too (in their order: both read in rowid order, or sort).
    bool equal = o.rows.size() == t.rows.size();
    for (std::size_t i = 0; equal && i < o.rows.size(); ++i) equal = same_row(o.rows[i], t.rows[i]);
    if (!equal) return differ("rows before the error " + show_rows(o.rows) + "where SQLite gives " + show_rows(t.rows));
    r.verdict = Verdict::kBothFailed;
    return r;
  }
  if (parsed.status.ok() && writes(parsed.statement.kind) && o.changes != t.changes) {
    return differ("changes " + std::to_string(o.changes) + " where SQLite gives " + std::to_string(t.changes));
  }
  if (o.columns != t.columns) {
    std::string names;
    for (const std::string& n : o.columns) names += "[" + n + "]";
    names += " where SQLite names ";
    for (const std::string& n : t.columns) names += "[" + n + "]";
    return differ("column names " + names);
  }
  std::vector<std::vector<Value>> ours = o.rows;
  std::vector<std::vector<Value>> theirs = t.rows;
  if (!ordered) {
    const auto by_key = [](const std::vector<Value>& a, const std::vector<Value>& b) { return row_key(a) < row_key(b); };
    std::sort(ours.begin(), ours.end(), by_key);
    std::sort(theirs.begin(), theirs.end(), by_key);
  }
  bool equal = ours.size() == theirs.size();
  for (std::size_t i = 0; equal && i < ours.size(); ++i) equal = same_row(ours[i], theirs[i]);
  if (!equal) return differ("rows " + show_rows(o.rows) + "where SQLite gives " + show_rows(t.rows));
  r.verdict = Verdict::kSame;
  return r;
}

const char* verdict_name(SqlDifferential::Verdict verdict) {
  switch (verdict) {
    case SqlDifferential::Verdict::kSame: return "same";
    case SqlDifferential::Verdict::kBothFailed: return "both-failed";
    case SqlDifferential::Verdict::kUnsupported: return "unsupported";
    case SqlDifferential::Verdict::kGap: return "gap";
    case SqlDifferential::Verdict::kDifferent: return "different";
  }
  return "?";
}

const char* sqlite_version() { return sqlite3_libversion(); }

std::string show_value(const Value& v) {
  switch (v.type) {
    case Value::Type::kNull: return "NULL";
    case Value::Type::kInteger: return std::to_string(v.integer);
    case Value::Type::kReal: {
      char buffer[40];
      std::snprintf(buffer, sizeof buffer, "%.17gr", v.real);
      return buffer;
    }
    case Value::Type::kText: return "'" + v.bytes + "'";
    case Value::Type::kBlob: {
      static const char kHex[] = "0123456789abcdef";
      std::string s = "x'";
      for (const char c : v.bytes) {
        const auto u = static_cast<unsigned char>(c);
        s += kHex[u >> 4];
        s += kHex[u & 15];
      }
      return s + "'";
    }
  }
  return "?";
}

std::string show_rows(const std::vector<std::vector<Value>>& rows) {
  std::string out;
  for (const auto& row : rows) {
    out += "(";
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i > 0) out += ", ";
      out += show_value(row[i]);
    }
    out += ") ";
  }
  return out;
}

}  // namespace conformance
}  // namespace sqlite_mt
