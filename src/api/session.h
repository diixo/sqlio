#ifndef SQLIO_API_SESSION_H
#define SQLIO_API_SESSION_H

// SQL connections and prepared statements in C++ (roadmap M4-8; ADR-0008;
// docs/sql/spec.md §1, §2.6, §2.7): what the C ABI and the C++ facade
// (M4-10) wrap.
//
// - Session::prepare parses the first statement of a text and gives the
//   rest (the prepare tail). A SELECT, INSERT, UPDATE or DELETE is bound
//   at once, in the open transaction or a short read transaction, so that
//   an unknown table or column fails here as in SQLite and the result
//   columns are known; each execution binds again in its own transaction
//   (the schema may have changed since, as SQLite re-prepares).
// - Without BEGIN each statement runs in a transaction of its own
//   (autocommit). A write or DDL runs to its end and commits; after a
//   CONFLICT it is run again, as ADR-0001 allows, after the commit it
//   conflicted with is visible and a pause, within the session's timeout
//   (then BUSY_TIMEOUT). A SELECT delivers its rows one step at a time
//   and is never run again; its read transaction ends with its last row,
//   at reset or when the statement goes.
// - BEGIN (DEFERRED) opens a transaction whose snapshot is taken then;
//   COMMIT and ROLLBACK end it. A failed COMMIT rolls it back (CONFLICT is
//   SQLite's SQLITE_BUSY_SNAPSHOT), except one that timed out waiting for
//   an exclusive transaction (BUSY_TIMEOUT): it may run again. BEGIN
//   IMMEDIATE and EXCLUSIVE take the exclusive-writer token (ADR-0008,
//   M4-9): such a transaction never conflicts. Autocommit DDL that keeps
//   conflicting runs once more as an exclusive transaction. A SELECT still reading when its transaction
//   commits reads on (a cursor, ADR-0001); one whose transaction is rolled
//   back (ROLLBACK, an interrupted write) reads on from its snapshot unless
//   the transaction changed the schema, else, and after a failed commit, it
//   fails with ABORT (SQLITE_ABORT_ROLLBACK).
// - A failed statement takes back only its own writes (spec §2.6); an
//   interrupted INSERT, UPDATE or DELETE also rolls back the explicit
//   transaction it ran in, as SQLite does.
// - changes(), total_changes() and last_insert_rowid() count what an
//   INSERT, UPDATE or DELETE did in the attempt that committed (never in
//   an autocommit attempt that was run again); DDL leaves them unchanged.
//
// A read-only session (SessionOptions::read_only, SQLITE_OPEN_READONLY)
// refuses INSERT, UPDATE, DELETE, DDL and BEGIN IMMEDIATE/EXCLUSIVE when
// they run, with UNSUPPORTED (SQLITE_READONLY); so does BEGIN IMMEDIATE on
// a database that cannot be written.
//
// A session and its statements are used by one thread at a time;
// interrupt() may be called from any thread. Statements must go before
// their session.

#include "core/limits.h"
#include "core/result.h"
#include "core/status.h"
#include "exec/executor.h"
#include "format/sqlite_codec.h"
#include "sql/binder.h"
#include "sql/parser.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace sqlio {
namespace api {

using sqlite_format::Value;

struct SessionOptions {
  // Bounds an autocommit statement's waits, its retries and their pauses
  // included (busy_timeout); then BUSY_TIMEOUT.
  std::chrono::milliseconds timeout{5000};
  int max_autocommit_retries = 10;
  std::chrono::microseconds backoff{100};      // before the first retry, doubled up to max_backoff
  std::chrono::microseconds max_backoff{10000};
  sql::ParseLimits limits;
  // A read-only connection (SQLITE_OPEN_READONLY): INSERT, UPDATE, DELETE,
  // DDL and BEGIN IMMEDIATE/EXCLUSIVE fail with UNSUPPORTED (SQLITE_READONLY).
  bool read_only = false;
  // SQLITE_LIMIT_LENGTH: a bound value, any TEXT or BLOB a statement makes
  // or reads, and any row it writes at most this long, else LIMIT_EXCEEDED
  // (SQLITE_TOOBIG). Limits::max_result_buffer: what one statement buffers
  // (exec::Context). Defaults: core/limits.h.
  std::uint64_t max_value_size = Limits{}.max_value_size;
  std::uint64_t max_result_buffer = Limits{}.max_result_buffer;
};

// sqlite3_txn_state: no transaction, one that has only read, one that wrote.
enum class TxnState : std::uint8_t { kNone, kRead, kWrite };

class Statement;

// Where the last transaction a session ended sits in the engine's serial
// order (ADR-0001), for checking SQL histories against SQLite (ADR-0009
// layer 4, M4-12): its snapshot; for a committed one its commit timestamp
// (read-write) and the commit it is serialized after (Transaction's
// serialization_timestamp). An autocommit statement's transaction counts:
// the attempt that ended it.
struct TransactionRecord {
  Timestamp snapshot = kNoTimestamp;
  Timestamp commit = kNoTimestamp;      // kNoTimestamp: read-only or not committed
  Timestamp serialized = kNoTimestamp;  // meaningful only if committed (0 is an empty database's snapshot)
  bool committed = false;
  std::uint64_t ended = 0;  // how many transactions the session has ended (a statement that failed to prepare ends none)
};

class Session {
 public:
  explicit Session(Database& db, SessionOptions options = SessionOptions());
  ~Session();  // rolls back an open transaction
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // The first statement of `sql`; nullptr for a text of spaces, comments
  // and ';'. `*tail` (if given) is where the next statement starts.
  Result<std::unique_ptr<Statement>> prepare(std::string_view sql, std::size_t* tail = nullptr);

  bool autocommit() const noexcept { return txn_ == nullptr; }
  TxnState txn_state() const;
  const TransactionRecord& last_transaction() const noexcept { return last_transaction_; }
  std::int64_t changes() const noexcept { return changes_; }
  std::int64_t total_changes() const noexcept { return total_changes_; }
  std::int64_t last_insert_rowid() const noexcept { return last_insert_rowid_; }

  // Makes the running statement fail with INTERRUPTED at its next check
  // (between rows). Cleared when a statement starts. Any thread.
  void interrupt() noexcept { interrupted_.store(true, std::memory_order_release); }
  bool is_interrupted() const noexcept { return interrupted_.load(std::memory_order_acquire); }

  Database& database() noexcept { return db_; }
  const SessionOptions& options() const noexcept { return options_; }
  // busy_timeout and limit: for statements that start from now on (the
  // limits for texts prepared from now on).
  void set_timeout(std::chrono::milliseconds timeout) noexcept { options_.timeout = timeout; }
  void set_limits(const sql::ParseLimits& limits) noexcept { options_.limits = limits; }
  void set_max_value_size(std::uint64_t bytes) noexcept { options_.max_value_size = bytes; }

  // The connection's own functions (sqlite3_create_function_v2, M6-2):
  // statements prepared or run from now on see changes (a statement binds
  // again when they changed since its binding).
  sql::FunctionRegistry& functions() noexcept { return functions_; }
  const sql::FunctionRegistry& functions() const noexcept { return functions_; }
  // Whether a statement of the session is running (SQLite's nVdbeActive):
  // one that returned a row and was neither reset nor finished.
  bool has_active_statement() const noexcept;

 private:
  friend class Statement;

  // Ends the explicit transaction: committed (statements reading in it read
  // on through their cursors) or rolled back (they read on from their
  // snapshots, or fail with ABORT if the transaction changed the schema).
  Status commit();
  void rollback();
  void count(const exec::WriteResult& result);
  void record(const Transaction& txn) noexcept;

  Database& db_;
  SessionOptions options_;
  std::unique_ptr<Transaction> txn_;
  // A CREATE or DROP ran in txn_: its rollback ends the statements reading
  // in it (SQLite trips every cursor when the schema changed).
  bool schema_changed_ = false;
  std::set<Statement*> statements_;  // alive
  std::atomic<bool> interrupted_{false};
  std::int64_t changes_ = 0;
  std::int64_t total_changes_ = 0;
  std::int64_t last_insert_rowid_ = 0;
  TransactionRecord last_transaction_;
  sql::FunctionRegistry functions_;
};

class Statement {
 public:
  ~Statement();
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  // ?NNN numbers go up to this.
  std::int32_t parameter_count() const noexcept { return parsed_.statement.parameter_count; }
  // The name of parameter `index` (from 1) as SQLite gives it (":a", "@a",
  // "$a", "#a" or "?NNN"), or null for one numbered only by "?" or out of
  // range (sqlite3_bind_parameter_name).
  const char* parameter_name(std::int32_t index) const noexcept {
    const std::vector<std::string>& names = parsed_.statement.parameter_names;
    if (index < 1 || static_cast<std::size_t>(index) > names.size()) return nullptr;
    const std::string& name = names[static_cast<std::size_t>(index) - 1];
    return name.empty() ? nullptr : name.c_str();
  }
  // The number of the parameter named `name`, prefix included; 0 if none
  // (sqlite3_bind_parameter_index).
  std::int32_t parameter_index(std::string_view name) const noexcept {
    const std::vector<std::string>& names = parsed_.statement.parameter_names;
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (!names[i].empty() && names[i] == name) return static_cast<std::int32_t>(i) + 1;
    }
    return 0;
  }
  // `index` from 1: LIMIT_EXCEEDED (SQLITE_RANGE) outside 1..parameter_count().
  // MISUSE while the statement runs.
  Status bind(std::int32_t index, Value value);
  void clear_bindings();

  // true with a row (column()), false once done. A step after the end
  // runs the statement again (as SQLite resets it).
  Result<bool> step();
  // Back to the start: a SELECT's transaction ends; bindings stay. The
  // row and the column names stay valid until the next step or reset,
  // and the names until they change (a re-bind after a schema change).
  void reset();

  std::int32_t column_count() const noexcept { return static_cast<std::int32_t>(names_.size()); }
  // How many times the statement was bound in full (diagnostics and tests):
  // a run whose tables are as at the last binding reuses it (M4.5-13).
  std::uint64_t bindings() const noexcept { return bindings_; }
  // The name of a result column; empty outside 0..column_count()-1.
  const std::string& column_name(std::int32_t index) const;
  // sqlite3_column_decltype (M6-2b): the declared type of a result column
  // that is a table's column as SQLite keeps it (a standard type name in
  // upper case, others as written, dequoted), "INTEGER" for the rowid and
  // its INTEGER PRIMARY KEY (columnTypeImpl); null for an expression or a
  // column declared without a type.
  const std::string* column_decltype(std::int32_t index) const;
  // The current row's value; NULL without a row or outside it.
  const Value& column(std::int32_t index) const;

  // sqlite3_stmt_readonly: SELECT and transaction control.
  bool readonly() const noexcept;
  const std::string& sql() const noexcept { return text_; }

 private:
  friend class Session;
  enum class State : std::uint8_t { kReady, kRows, kDone, kAborted };

  Statement(Session& session, std::string text, sql::ParseResult parsed);
  Status bind_in(Transaction& txn);
  Result<bool> start();
  Result<bool> next_row();
  Status run_autocommit();
  Status run_in(Transaction& txn, exec::WriteResult* result);
  void end_rows();
  void abort() noexcept;  // the session rolled back the transaction it read in

  Session& session_;
  std::string text_;
  sql::ParseResult parsed_;
  std::vector<Value> parameters_;
  std::vector<std::string> names_;
  std::vector<std::optional<std::string>> decltypes_;  // parallel to names_
  std::optional<sql::BoundStatement> bound_;
  // M4.5-13: each table the last successful binding looked up, as it was
  // then; while every lookup in a new transaction gives the same table
  // again, that binding is reused. The schema is held, so its address
  // cannot come back for another one.
  struct Lookup {
    std::string name;  // as the statement wrote it
    std::uint64_t object_id = 0;
    std::int64_t root_page = 0;
    std::string stored_name;
    std::shared_ptr<const schemadef::TableSchema> schema;
    StatusCode status = StatusCode::kOk;
    std::string message;
    bool matches(const ResolvedTable& r) const;
  };
  std::vector<Lookup> lookups_;
  std::int32_t bound_max_columns_ = 0;  // the binder's limit the kept binding was made with
  std::uint64_t bound_functions_version_ = 0;  // the registry's version it was made with
  std::vector<ResolvedTable> resolved_;  // what this execution's binding resolved (exec::Context::resolved)
  std::uint64_t bindings_ = 0;
  std::unique_ptr<Transaction> own_;  // an autocommit SELECT's
  bool prepared_ = false;             // Session::prepare is done with it
  Transaction* reading_ = nullptr;   // the session's transaction a SELECT reads in
  std::unique_ptr<exec::Query> query_;
  std::vector<Value> row_;
  State state_ = State::kReady;
};

}  // namespace api
}  // namespace sqlio

#endif  // SQLIO_API_SESSION_H
