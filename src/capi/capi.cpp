// The C ABI (FR-API-01; ADR-0010, ADR-0008; roadmap M4-10) over api::Session:
// handles, SQLite's result codes, the per-connection error state, limits,
// the one-thread-at-a-time guard, and no exception crossing the ABI
// (every allocation failure is SQLITE_MT_NOMEM).

#include "sqlite_mt/sqlite_mt.h"

#include "api/database_registry.h"
#include "api/session.h"
#include "capi/open_target.h"
#include "capi/result_codes.h"
#include "capi/testing.h"
#include "schema/table_schema.h"
#include "core/limits.h"
#include "sql/value.h"
#include "sqlite_mt/version.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef SQLITE_MT_SOURCE_ID
#define SQLITE_MT_SOURCE_ID "unknown"
#endif

using sqlite_mt::Database;
using sqlite_mt::Status;
using sqlite_mt::StatusCode;
using sqlite_mt::sqlite_format::Value;

namespace {

constexpr int kLimitCount = 16;

// SQLite's hard limits (SQLITE_MAX_*), which sqlite_mt_limit clamps to.
constexpr int kHardLimits[kLimitCount] = {
    1000000000,  // LENGTH
    1000000000,  // SQL_LENGTH
    2000,        // COLUMN
    1000,        // EXPR_DEPTH
    500,         // COMPOUND_SELECT
    250000000,   // VDBE_OP
    1000,        // FUNCTION_ARG
    10,          // ATTACHED
    50000,       // LIKE_PATTERN_LENGTH
    32766,       // VARIABLE_NUMBER
    1000,        // TRIGGER_DEPTH
    8,           // WORKER_THREADS
    2500,        // PARSER_DEPTH
    10000000,    // SCHEMA
    65000,       // TRIGGER_STEPS
    50000,       // CTES
};
constexpr int kMinLength = 30;  // SQLITE_MIN_LENGTH

const char* const kUnfinalized = "unable to close due to unfinalized statements or unfinished backups";

}  // namespace

struct sqlite_mt_db {
  // The engine: a private in-memory one, or the file's shared one. The
  // session is declared after them, so it goes first.
  std::unique_ptr<sqlite_mt::MemoryVfs> memory_vfs;
  std::unique_ptr<Database> memory_db;
  std::shared_ptr<Database> shared;
  std::unique_ptr<sqlite_mt::api::Session> session;  // null after a failed open

  std::atomic<bool> entered{false};
  // Extended code of the last call and its fixed text (null: errstr). Atomic
  // so that errcode and errmsg, which take no guard, never race a call.
  std::atomic<int> error{SQLITE_MT_OK};
  std::atomic<const char*> message{nullptr};
  std::atomic<bool> extended_codes{false};  // read by errcode, which takes no guard
  bool read_only = false;
  bool zombie = false;  // closed by close_v2, waiting for its statements
  std::size_t statements = 0;
  int limits[kLimitCount] = {};
};

struct sqlite_mt_stmt {
  sqlite_mt_db* db = nullptr;
  std::unique_ptr<sqlite_mt::api::Statement> statement;
  bool has_row = false;
  std::vector<std::string> text;  // numbers rendered as text, by column
  std::vector<bool> has_text;
  int last_error = SQLITE_MT_OK;  // of the last step, for reset and finalize
  const char* last_message = nullptr;
  bool ran = false;  // stepped since the last reset (sqlite3VdbeReset's pc >= 0)
};

namespace {

// Marks the connection in use by one call; a second thread entering at
// the same time is refused (ADR-0010 "Threads").
class Entered {
 public:
  explicit Entered(sqlite_mt_db* db) noexcept
      : db_(db), ok_(!db->entered.exchange(true, std::memory_order_acquire)) {}
  ~Entered() {
    if (ok_) db_->entered.store(false, std::memory_order_release);
  }
  Entered(const Entered&) = delete;
  Entered& operator=(const Entered&) = delete;
  bool ok() const noexcept { return ok_; }

 private:
  sqlite_mt_db* db_;
  bool ok_;
};

int masked(const sqlite_mt_db* db, int code) noexcept {
  return db->extended_codes.load(std::memory_order_relaxed) ? code : (code & 0xff);
}

int set_error(sqlite_mt_db* db, int code, const char* message) noexcept {
  db->error.store(code, std::memory_order_relaxed);
  db->message.store(message, std::memory_order_relaxed);
  return masked(db, code);
}

int fail(sqlite_mt_db* db, const Status& status) noexcept {
  const char* message = status.message();
  return set_error(db, sqlite_mt::capi::extended_code(status), message[0] != '\0' ? message : nullptr);
}

int no_memory(sqlite_mt_db* db) noexcept { return set_error(db, SQLITE_MT_NOMEM, nullptr); }

sqlite_mt::sql::ParseLimits parse_limits(const int* limits) {
  sqlite_mt::sql::ParseLimits p;
  p.max_sql_length = static_cast<std::uint64_t>(limits[SQLITE_MT_LIMIT_SQL_LENGTH]);
  p.max_expression_depth = limits[SQLITE_MT_LIMIT_EXPR_DEPTH];
  p.max_parameter_number = limits[SQLITE_MT_LIMIT_VARIABLE_NUMBER];
  p.max_function_arguments = limits[SQLITE_MT_LIMIT_FUNCTION_ARG];
  p.max_columns = limits[SQLITE_MT_LIMIT_COLUMN];
  return p;
}

void default_limits(int* limits) {
  for (int i = 0; i < kLimitCount; ++i) limits[i] = kHardLimits[i];
  // sqlite-mt's defaults where they are lower (core/limits.h, NFR-SEC-02).
  const sqlite_mt::Limits engine;
  const sqlite_mt::sql::ParseLimits parse;
  limits[SQLITE_MT_LIMIT_LENGTH] = static_cast<int>(engine.max_value_size);
  limits[SQLITE_MT_LIMIT_SQL_LENGTH] = static_cast<int>(parse.max_sql_length);
  limits[SQLITE_MT_LIMIT_WORKER_THREADS] = 0;
}

bool is_main(const char* schema) {
  return schema == nullptr || sqlite_mt::schemadef::same_name(schema, "main");
}

void destroy(sqlite_mt_db* db) noexcept { delete db; }

// Calls the caller's destructor of a bound value, as SQLite does whether
// the bind succeeded or not.
void release_value(const void* value, sqlite_mt_destructor_type destructor) noexcept {
  if (value != nullptr && destructor != SQLITE_MT_STATIC && destructor != SQLITE_MT_TRANSIENT) {
    destructor(const_cast<void*>(value));
  }
}

int bind_value(sqlite_mt_stmt* stmt, int index, Value value) {
  sqlite_mt_db* db = stmt->db;
  const Status bound = stmt->statement->bind(index, std::move(value));
  if (!bound.ok()) return fail(db, bound);
  return set_error(db, SQLITE_MT_OK, nullptr);
}

// The value of a column, or null with SQLITE_RANGE set when there is no
// row or no such column (columnMem).
const Value* column_value(sqlite_mt_stmt* stmt, int column) {
  if (!stmt->has_row || column < 0 || column >= stmt->statement->column_count()) {
    set_error(stmt->db, SQLITE_MT_RANGE, nullptr);
    return nullptr;
  }
  return &stmt->statement->column(column);
}

// The text form of a number, kept until the row changes. The vectors are
// sized at each new row (new_row), never here, so the texts handed out for
// this row stay where they are.
const std::string& rendered(sqlite_mt_stmt* stmt, int column, const Value& value) {
  const auto i = static_cast<std::size_t>(column);
  if (!stmt->has_text[i]) {
    stmt->text[i] = sqlite_mt::sql::to_text(value);
    stmt->has_text[i] = true;
  }
  return stmt->text[i];
}

void start_session(sqlite_mt_db* db, Database& engine, bool read_only) {
  db->read_only = read_only;
  sqlite_mt::api::SessionOptions options;
  options.read_only = read_only;
  options.limits = parse_limits(db->limits);
  options.max_value_size = static_cast<std::uint64_t>(db->limits[SQLITE_MT_LIMIT_LENGTH]);
  db->session = std::make_unique<sqlite_mt::api::Session>(engine, options);
}

// The old row's texts go (before a step, and at reset).
void forget_row(sqlite_mt_stmt* stmt) noexcept {
  stmt->has_row = false;
  for (std::size_t i = 0; i < stmt->has_text.size(); ++i) stmt->has_text[i] = false;
}

// After a step: the vectors fit the statement's columns (which the step's
// re-bind may have changed), before any text of the row is handed out.
void new_row(sqlite_mt_stmt* stmt, bool has_row) {
  const auto columns = static_cast<std::size_t>(stmt->statement->column_count());
  stmt->text.resize(columns);
  stmt->has_text.assign(columns, false);
  stmt->has_row = has_row;
}

}  // namespace

extern "C" {

int sqlite_mt_open_v2(const char* filename, sqlite_mt_db** out, int flags, const char* vfs) {
  if (out == nullptr) return SQLITE_MT_MISUSE;
  *out = nullptr;
  sqlite_mt_db* db = new (std::nothrow) sqlite_mt_db();
  if (db == nullptr) return SQLITE_MT_NOMEM;
  try {
    const sqlite_mt::capi::OpenDecision decision = sqlite_mt::capi::decide_open(filename, flags);
    db->extended_codes = (flags & SQLITE_MT_OPEN_EXRESCODE) != 0;
    default_limits(db->limits);
    *out = db;
    // Flags and the URI first, then the VFS name, as openDatabase.
    if (decision.code != SQLITE_MT_OK) return set_error(db, decision.code, decision.message);
    if (vfs != nullptr) return set_error(db, SQLITE_MT_ERROR, "no such vfs");
    const sqlite_mt::capi::OpenTarget& target = decision.target;
    Database* engine = nullptr;
    if (target.memory) {
      db->memory_vfs = std::make_unique<sqlite_mt::MemoryVfs>();
      sqlite_mt::StorageOptions storage;
      storage.create = true;
      sqlite_mt::Result<std::unique_ptr<Database>> opened = Database::open(*db->memory_vfs, "memory.db", storage);
      if (!opened.ok()) return fail(db, opened.status());
      db->memory_db = std::move(opened).value();
      engine = db->memory_db.get();
    } else {
      sqlite_mt::api::SharedOpenOptions options;
      options.read_only = target.read_only;
      options.create = target.create;
      sqlite_mt::Result<std::shared_ptr<Database>> opened =
          sqlite_mt::api::process_registry().open(target.path, options);
      if (!opened.ok()) return fail(db, opened.status());
      db->shared = std::move(opened).value();
      engine = db->shared.get();
    }
    start_session(db, *engine, target.read_only);
    return set_error(db, SQLITE_MT_OK, nullptr);
  } catch (...) {
    // As SQLite: out of memory at open gives no connection.
    *out = nullptr;
    destroy(db);
    return SQLITE_MT_NOMEM;
  }
}

int sqlite_mt_close(sqlite_mt_db* db) {
  if (db == nullptr) return SQLITE_MT_OK;
  {
    Entered entered(db);
    if (!entered.ok()) return SQLITE_MT_MISUSE;
    if (db->statements > 0) return set_error(db, SQLITE_MT_BUSY, kUnfinalized);
  }
  destroy(db);
  return SQLITE_MT_OK;
}

int sqlite_mt_close_v2(sqlite_mt_db* db) {
  if (db == nullptr) return SQLITE_MT_OK;
  {
    Entered entered(db);
    if (!entered.ok()) return SQLITE_MT_MISUSE;
    if (db->statements > 0) {
      db->zombie = true;  // closed when its last statement is finalized
      return SQLITE_MT_OK;
    }
  }
  destroy(db);
  return SQLITE_MT_OK;
}

int sqlite_mt_prepare_v2(sqlite_mt_db* db, const char* sql, int nbyte, sqlite_mt_stmt** out, const char** tail) {
  if (out != nullptr) *out = nullptr;
  if (db == nullptr || out == nullptr || sql == nullptr) return SQLITE_MT_MISUSE;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr || db->zombie) return SQLITE_MT_MISUSE;
  try {
    std::size_t length = 0;
    if (nbyte < 0) {
      length = std::strlen(sql);
    } else {
      while (length < static_cast<std::size_t>(nbyte) && sql[length] != '\0') ++length;
    }
    std::size_t end = 0;
    sqlite_mt::Result<std::unique_ptr<sqlite_mt::api::Statement>> prepared =
        db->session->prepare(std::string_view(sql, length), &end);
    if (tail != nullptr) *tail = sql + end;
    if (!prepared.ok()) return fail(db, prepared.status());
    if (prepared.value() == nullptr) return set_error(db, SQLITE_MT_OK, nullptr);
    std::unique_ptr<sqlite_mt_stmt> stmt = std::make_unique<sqlite_mt_stmt>();
    stmt->db = db;
    stmt->statement = std::move(prepared).value();
    ++db->statements;
    *out = stmt.release();
    return set_error(db, SQLITE_MT_OK, nullptr);
  } catch (...) {
    return no_memory(db);
  }
}

int sqlite_mt_step(sqlite_mt_stmt* stmt) {
  if (stmt == nullptr) return SQLITE_MT_MISUSE;
  sqlite_mt_db* db = stmt->db;
  Entered entered(db);
  if (!entered.ok()) return SQLITE_MT_MISUSE;
  try {
    forget_row(stmt);
    stmt->ran = true;
    const sqlite_mt::Result<bool> row = stmt->statement->step();
    if (!row.ok()) {
      const int rc = fail(db, row.status());
      stmt->last_error = db->error.load(std::memory_order_relaxed);
      stmt->last_message = db->message.load(std::memory_order_relaxed);
      return rc;
    }
    stmt->last_error = SQLITE_MT_OK;
    stmt->last_message = nullptr;
    new_row(stmt, row.value());
    // As sqlite3_step: the connection's code is ROW or DONE.
    return set_error(db, row.value() ? SQLITE_MT_ROW : SQLITE_MT_DONE, nullptr);
  } catch (...) {
    stmt->last_error = SQLITE_MT_NOMEM;
    stmt->last_message = nullptr;
    return no_memory(db);
  }
}

int sqlite_mt_reset(sqlite_mt_stmt* stmt) {
  if (stmt == nullptr) return SQLITE_MT_OK;
  sqlite_mt_db* db = stmt->db;
  Entered entered(db);
  if (!entered.ok()) return SQLITE_MT_MISUSE;
  forget_row(stmt);
  stmt->statement->reset();
  // The error of the last step, once (sqlite3_reset); the connection's
  // error changes only if the statement ran since its last reset.
  const int rc = masked(db, stmt->last_error);
  if (stmt->ran) set_error(db, stmt->last_error, stmt->last_message);
  stmt->ran = false;
  stmt->last_error = SQLITE_MT_OK;
  stmt->last_message = nullptr;
  return rc;
}

int sqlite_mt_finalize(sqlite_mt_stmt* stmt) {
  if (stmt == nullptr) return SQLITE_MT_OK;
  sqlite_mt_db* db = stmt->db;
  int rc = SQLITE_MT_OK;
  bool close = false;
  {
    Entered entered(db);
    if (!entered.ok()) return SQLITE_MT_MISUSE;
    rc = masked(db, stmt->last_error);
    if (stmt->ran) set_error(db, stmt->last_error, stmt->last_message);
    delete stmt;
    --db->statements;
    close = db->zombie && db->statements == 0;
  }
  if (close) destroy(db);
  return rc;
}

int sqlite_mt_stmt_readonly(sqlite_mt_stmt* stmt) {
  if (stmt == nullptr) return 1;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  return stmt->statement->readonly() ? 1 : 0;
}

int sqlite_mt_bind_null(sqlite_mt_stmt* stmt, int index) {
  if (stmt == nullptr) return SQLITE_MT_MISUSE;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLITE_MT_MISUSE;
  try {
    return bind_value(stmt, index, Value::null());
  } catch (...) {
    return no_memory(stmt->db);
  }
}

int sqlite_mt_bind_int64(sqlite_mt_stmt* stmt, int index, sqlite_mt_int64 value) {
  if (stmt == nullptr) return SQLITE_MT_MISUSE;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLITE_MT_MISUSE;
  try {
    return bind_value(stmt, index, Value::of_integer(value));
  } catch (...) {
    return no_memory(stmt->db);
  }
}

int sqlite_mt_bind_double(sqlite_mt_stmt* stmt, int index, double value) {
  if (stmt == nullptr) return SQLITE_MT_MISUSE;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLITE_MT_MISUSE;
  try {
    // A NaN binds as NULL, as sqlite3_bind_double stores it.
    return bind_value(stmt, index, std::isnan(value) ? Value::null() : Value::of_real(value));
  } catch (...) {
    return no_memory(stmt->db);
  }
}

namespace {

// As bindText: the statement's state and the index are checked first (and
// the parameter becomes NULL), then the length.
int bind_bytes(sqlite_mt_stmt* stmt, int index, const void* value, std::size_t n, bool text) {
  sqlite_mt_db* db = stmt->db;
  const int unbound = bind_value(stmt, index, Value::null());
  if (unbound != SQLITE_MT_OK || value == nullptr) return unbound;
  if (n > static_cast<std::size_t>(db->limits[SQLITE_MT_LIMIT_LENGTH])) {
    return set_error(db, SQLITE_MT_TOOBIG, nullptr);
  }
  std::string bytes(static_cast<const char*>(value), n);
  return bind_value(stmt, index, text ? Value::of_text(std::move(bytes)) : Value::of_blob(std::move(bytes)));
}

}  // namespace

int sqlite_mt_bind_text(sqlite_mt_stmt* stmt, int index, const char* value, int n,
                        sqlite_mt_destructor_type destructor) {
  int rc = SQLITE_MT_MISUSE;
  if (stmt != nullptr) {
    Entered entered(stmt->db);
    if (entered.ok()) {
      try {
        const std::size_t length =
            value == nullptr ? 0 : (n < 0 ? std::strlen(value) : static_cast<std::size_t>(n));
        rc = bind_bytes(stmt, index, value, length, true);
      } catch (...) {
        rc = no_memory(stmt->db);
      }
    }
  }
  release_value(value, destructor);
  return rc;
}

int sqlite_mt_bind_blob(sqlite_mt_stmt* stmt, int index, const void* value, int n,
                        sqlite_mt_destructor_type destructor) {
  int rc = SQLITE_MT_MISUSE;
  if (stmt != nullptr && n >= 0) {
    Entered entered(stmt->db);
    if (entered.ok()) {
      try {
        rc = bind_bytes(stmt, index, value, static_cast<std::size_t>(n), false);
      } catch (...) {
        rc = no_memory(stmt->db);
      }
    }
  }
  release_value(value, destructor);
  return rc;
}

int sqlite_mt_bind_parameter_count(sqlite_mt_stmt* stmt) {
  if (stmt == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  return stmt->statement->parameter_count();
}

int sqlite_mt_clear_bindings(sqlite_mt_stmt* stmt) {
  if (stmt == nullptr) return SQLITE_MT_OK;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLITE_MT_MISUSE;
  stmt->statement->clear_bindings();
  return SQLITE_MT_OK;
}

int sqlite_mt_column_count(sqlite_mt_stmt* stmt) {
  if (stmt == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  return stmt->statement->column_count();
}

const char* sqlite_mt_column_name(sqlite_mt_stmt* stmt, int column) {
  if (stmt == nullptr) return nullptr;
  Entered entered(stmt->db);
  if (!entered.ok() || column < 0 || column >= stmt->statement->column_count()) return nullptr;
  return stmt->statement->column_name(column).c_str();
}

int sqlite_mt_column_type(sqlite_mt_stmt* stmt, int column) {
  if (stmt == nullptr) return SQLITE_MT_NULL;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLITE_MT_NULL;
  const Value* value = column_value(stmt, column);
  if (value == nullptr) return SQLITE_MT_NULL;
  switch (value->type) {
    case Value::Type::kInteger: return SQLITE_MT_INTEGER;
    case Value::Type::kReal: return SQLITE_MT_FLOAT;
    case Value::Type::kText: return SQLITE_MT_TEXT;
    case Value::Type::kBlob: return SQLITE_MT_BLOB;
    case Value::Type::kNull: break;
  }
  return SQLITE_MT_NULL;
}

sqlite_mt_int64 sqlite_mt_column_int64(sqlite_mt_stmt* stmt, int column) {
  if (stmt == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  const Value* value = column_value(stmt, column);
  return value == nullptr ? 0 : sqlite_mt::sql::to_int64(*value);
}

double sqlite_mt_column_double(sqlite_mt_stmt* stmt, int column) {
  if (stmt == nullptr) return 0.0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0.0;
  try {
    const Value* value = column_value(stmt, column);
    return value == nullptr ? 0.0 : sqlite_mt::sql::to_double(*value);
  } catch (...) {
    no_memory(stmt->db);
    return 0.0;
  }
}

const unsigned char* sqlite_mt_column_text(sqlite_mt_stmt* stmt, int column) {
  if (stmt == nullptr) return nullptr;
  Entered entered(stmt->db);
  if (!entered.ok()) return nullptr;
  try {
    const Value* value = column_value(stmt, column);
    if (value == nullptr || value->type == Value::Type::kNull) return nullptr;
    const std::string& text =
        value->type == Value::Type::kText || value->type == Value::Type::kBlob ? value->bytes
                                                                               : rendered(stmt, column, *value);
    return reinterpret_cast<const unsigned char*>(text.c_str());
  } catch (...) {
    no_memory(stmt->db);
    return nullptr;
  }
}

const void* sqlite_mt_column_blob(sqlite_mt_stmt* stmt, int column) {
  if (stmt == nullptr) return nullptr;
  Entered entered(stmt->db);
  if (!entered.ok()) return nullptr;
  try {
    const Value* value = column_value(stmt, column);
    if (value == nullptr || value->type == Value::Type::kNull) return nullptr;
    const std::string& bytes =
        value->type == Value::Type::kText || value->type == Value::Type::kBlob ? value->bytes
                                                                               : rendered(stmt, column, *value);
    return bytes.empty() ? nullptr : bytes.data();  // a zero-length BLOB is NULL
  } catch (...) {
    no_memory(stmt->db);
    return nullptr;
  }
}

int sqlite_mt_column_bytes(sqlite_mt_stmt* stmt, int column) {
  if (stmt == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  try {
    const Value* value = column_value(stmt, column);
    if (value == nullptr || value->type == Value::Type::kNull) return 0;
    const std::string& bytes =
        value->type == Value::Type::kText || value->type == Value::Type::kBlob ? value->bytes
                                                                               : rendered(stmt, column, *value);
    return static_cast<int>(bytes.size());  // values are below LIMIT_LENGTH's ceiling
  } catch (...) {
    no_memory(stmt->db);
    return 0;
  }
}

sqlite_mt_int64 sqlite_mt_changes64(sqlite_mt_db* db) {
  if (db == nullptr) return 0;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 0;
  return db->session->changes();
}

sqlite_mt_int64 sqlite_mt_total_changes64(sqlite_mt_db* db) {
  if (db == nullptr) return 0;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 0;
  return db->session->total_changes();
}

sqlite_mt_int64 sqlite_mt_last_insert_rowid(sqlite_mt_db* db) {
  if (db == nullptr) return 0;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 0;
  return db->session->last_insert_rowid();
}

int sqlite_mt_get_autocommit(sqlite_mt_db* db) {
  if (db == nullptr) return 1;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 1;
  return db->session->autocommit() ? 1 : 0;
}

int sqlite_mt_txn_state(sqlite_mt_db* db, const char* schema) {
  if (db == nullptr) return -1;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr || !is_main(schema)) return -1;
  switch (db->session->txn_state()) {
    case sqlite_mt::api::TxnState::kNone: return SQLITE_MT_TXN_NONE;
    case sqlite_mt::api::TxnState::kRead: return SQLITE_MT_TXN_READ;
    case sqlite_mt::api::TxnState::kWrite: return SQLITE_MT_TXN_WRITE;
  }
  return -1;
}

int sqlite_mt_db_readonly(sqlite_mt_db* db, const char* name) {
  if (db == nullptr) return -1;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr || !is_main(name)) return -1;
  return db->read_only || !db->session->database().writable().ok() ? 1 : 0;
}

int sqlite_mt_busy_timeout(sqlite_mt_db* db, int milliseconds) {
  if (db == nullptr) return SQLITE_MT_MISUSE;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return SQLITE_MT_MISUSE;
  db->session->set_timeout(std::chrono::milliseconds(milliseconds > 0 ? milliseconds : 0));
  return SQLITE_MT_OK;
}

int sqlite_mt_limit(sqlite_mt_db* db, int id, int new_value) {
  if (db == nullptr || id < 0 || id >= kLimitCount) return -1;
  Entered entered(db);
  if (!entered.ok()) return -1;
  const int old = db->limits[id];
  if (new_value >= 0) {
    if (new_value > kHardLimits[id]) {
      new_value = kHardLimits[id];
    } else if (id == SQLITE_MT_LIMIT_LENGTH && new_value < kMinLength) {
      new_value = kMinLength;
    }
    db->limits[id] = new_value;
    if (db->session != nullptr) {
      db->session->set_limits(parse_limits(db->limits));
      db->session->set_max_value_size(static_cast<std::uint64_t>(db->limits[SQLITE_MT_LIMIT_LENGTH]));
    }
  }
  return old;
}

int sqlite_mt_extended_result_codes(sqlite_mt_db* db, int on) {
  if (db == nullptr) return SQLITE_MT_MISUSE;
  Entered entered(db);
  if (!entered.ok()) return SQLITE_MT_MISUSE;
  db->extended_codes = on != 0;
  return SQLITE_MT_OK;
}

void sqlite_mt_interrupt(sqlite_mt_db* db) {
  // Any thread: only the session's atomic flag is touched.
  if (db != nullptr && db->session != nullptr) db->session->interrupt();
}

int sqlite_mt_is_interrupted(sqlite_mt_db* db) {
  return db != nullptr && db->session != nullptr && db->session->is_interrupted() ? 1 : 0;
}

int sqlite_mt_errcode(sqlite_mt_db* db) {
  if (db == nullptr) return SQLITE_MT_NOMEM;
  return masked(db, db->error.load(std::memory_order_relaxed));
}

int sqlite_mt_extended_errcode(sqlite_mt_db* db) {
  if (db == nullptr) return SQLITE_MT_NOMEM;
  return db->error.load(std::memory_order_relaxed);
}

const char* sqlite_mt_errmsg(sqlite_mt_db* db) {
  if (db == nullptr) return sqlite_mt::capi::error_string(SQLITE_MT_NOMEM);
  const int error = db->error.load(std::memory_order_relaxed);
  const char* message = db->message.load(std::memory_order_relaxed);
  if (message != nullptr && error != SQLITE_MT_OK) return message;
  return sqlite_mt::capi::error_string(error);
}

const char* sqlite_mt_errstr(int code) { return sqlite_mt::capi::error_string(code); }

const char* sqlite_mt_libversion(void) { return sqlite_mt::version_string(); }

int sqlite_mt_libversion_number(void) {
  const sqlite_mt::Version v = sqlite_mt::version();
  return v.major * 1000000 + v.minor * 1000 + v.patch;
}

const char* sqlite_mt_sourceid(void) { return SQLITE_MT_SOURCE_ID; }

void sqlite_mt_free(void* memory) { std::free(memory); }

}  // extern "C"

namespace sqlite_mt {
namespace capi {

int open_over(Database& engine, int flags, sqlite_mt_db** out) {
  *out = nullptr;
  std::unique_ptr<sqlite_mt_db> db(new (std::nothrow) sqlite_mt_db());
  if (db == nullptr) return SQLITE_MT_NOMEM;
  try {
    db->extended_codes = (flags & SQLITE_MT_OPEN_EXRESCODE) != 0;
    default_limits(db->limits);
    start_session(db.get(), engine, (flags & SQLITE_MT_OPEN_READONLY) != 0);
  } catch (...) {
    return SQLITE_MT_NOMEM;
  }
  *out = db.release();
  return SQLITE_MT_OK;
}

}  // namespace capi
}  // namespace sqlite_mt
