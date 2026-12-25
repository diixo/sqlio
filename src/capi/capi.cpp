// The C ABI (FR-API-01; ADR-0010, ADR-0008; roadmap M4-10) over api::Session:
// handles, SQLite's result codes, the per-connection error state, limits,
// the one-thread-at-a-time guard, and no exception crossing the ABI
// (every allocation failure is SQLIO_NOMEM).

#include "sqlio/sqlio.h"

#include "api/database_registry.h"
#include "api/memory_registry.h"
#include "api/session.h"
#include "capi/open_target.h"
#include "capi/result_codes.h"
#include "capi/testing.h"
#include "schema/table_schema.h"
#include "core/limits.h"
#include "exec/evaluator.h"
#include "sql/user_functions.h"
#include "sql/value.h"
#include "sqlio/version.h"
#include "transaction/database.h"
#include "sql/complete.h"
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

#ifndef SQLIO_SOURCE_ID
#define SQLIO_SOURCE_ID "unknown"
#endif

using sqlio::Database;
using sqlio::Status;
using sqlio::StatusCode;
using sqlio::sqlite_format::Value;

namespace {

constexpr int kLimitCount = 16;

// SQLite's hard limits (SQLITE_MAX_*), which sqlio_limit clamps to.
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

struct sqlio_db {
  // The engine: a private in-memory one, or the shared one of a file or
  // of a named in-memory database (M6-2c). The session is declared after
  // them, so it goes first.
  std::unique_ptr<sqlio::MemoryVfs> memory_vfs;
  std::unique_ptr<Database> memory_db;
  std::shared_ptr<Database> shared;
  std::unique_ptr<sqlio::api::Session> session;  // null after a failed open
  // The session, for sqlio_interrupt and _is_interrupted, which take no
  // guard: published once made (a deferred open makes it in a later call).
  std::atomic<sqlio::api::Session*> live_session{nullptr};

  // A file that is not a database opens all the same, as SQLite opens
  // lazily: every prepare reads it again (it may have become one) and fails
  // with NOTADB until it opens (M5-6). The path and options for that.
  bool deferred = false;
  std::string deferred_path;
  sqlio::api::SharedOpenOptions deferred_options;
  std::chrono::milliseconds timeout = sqlio::api::SessionOptions{}.timeout;
  sqlio::Status deferred_error;  // the open's NOTADB
  // Functions registered before a deferred open made the session (M6-2);
  // made when first needed, so that opening allocates nothing more (a
  // std::map allocates in its constructor with MSVC).
  std::unique_ptr<sqlio::sql::FunctionRegistry> deferred_functions;

  std::atomic<bool> entered{false};
  // Extended code of the last call and its fixed text (null: errstr). Atomic
  // so that errcode and errmsg, which take no guard, never race a call.
  std::atomic<int> error{SQLIO_OK};
  std::atomic<const char*> message{nullptr};
  std::atomic<bool> extended_codes{false};  // read by errcode, which takes no guard
  bool read_only = false;
  bool zombie = false;  // closed by close_v2, waiting for its statements
  std::size_t statements = 0;
  int limits[kLimitCount] = {};
};

struct sqlio_stmt {
  sqlio_db* db = nullptr;
  std::unique_ptr<sqlio::api::Statement> statement;
  bool has_row = false;
  std::vector<std::string> text;  // numbers rendered as text, by column
  std::vector<bool> has_text;
  int last_error = SQLIO_OK;  // of the last step, for reset and finalize
  const char* last_message = nullptr;
  bool ran = false;  // stepped since the last reset (sqlite3VdbeReset's pc >= 0)
};

namespace {

// Marks the connection in use by one call; a second thread entering at
// the same time is refused (ADR-0010 "Threads").
class Entered {
 public:
  explicit Entered(sqlio_db* db) noexcept
      : db_(db), ok_(!db->entered.exchange(true, std::memory_order_acquire)) {}
  ~Entered() {
    if (ok_) db_->entered.store(false, std::memory_order_release);
  }
  Entered(const Entered&) = delete;
  Entered& operator=(const Entered&) = delete;
  bool ok() const noexcept { return ok_; }

 private:
  sqlio_db* db_;
  bool ok_;
};

int masked(const sqlio_db* db, int code) noexcept {
  return db->extended_codes.load(std::memory_order_relaxed) ? code : (code & 0xff);
}

int set_error(sqlio_db* db, int code, const char* message) noexcept {
  db->error.store(code, std::memory_order_relaxed);
  db->message.store(message, std::memory_order_relaxed);
  return masked(db, code);
}

int fail(sqlio_db* db, const Status& status) noexcept {
  const char* message = status.message();
  return set_error(db, sqlio::capi::extended_code(status), message[0] != '\0' ? message : nullptr);
}

int no_memory(sqlio_db* db) noexcept { return set_error(db, SQLIO_NOMEM, nullptr); }

sqlio::sql::ParseLimits parse_limits(const int* limits) {
  sqlio::sql::ParseLimits p;
  p.max_sql_length = static_cast<std::uint64_t>(limits[SQLIO_LIMIT_SQL_LENGTH]);
  p.max_expression_depth = limits[SQLIO_LIMIT_EXPR_DEPTH];
  p.max_parameter_number = limits[SQLIO_LIMIT_VARIABLE_NUMBER];
  p.max_function_arguments = limits[SQLIO_LIMIT_FUNCTION_ARG];
  p.max_columns = limits[SQLIO_LIMIT_COLUMN];
  return p;
}

void default_limits(int* limits) {
  for (int i = 0; i < kLimitCount; ++i) limits[i] = kHardLimits[i];
  // sqlio's defaults where they are lower (core/limits.h, NFR-SEC-02).
  const sqlio::Limits engine;
  const sqlio::sql::ParseLimits parse;
  limits[SQLIO_LIMIT_LENGTH] = static_cast<int>(engine.max_value_size);
  limits[SQLIO_LIMIT_SQL_LENGTH] = static_cast<int>(parse.max_sql_length);
  limits[SQLIO_LIMIT_WORKER_THREADS] = 0;
}

bool is_main(const char* schema) {
  return schema == nullptr || sqlio::schemadef::same_name(schema, "main");
}

void destroy(sqlio_db* db) noexcept { delete db; }

// Calls the caller's destructor of a bound value, as SQLite does whether
// the bind succeeded or not.
void release_value(const void* value, sqlio_destructor_type destructor) noexcept {
  if (value != nullptr && destructor != SQLIO_STATIC && destructor != SQLIO_TRANSIENT) {
    destructor(const_cast<void*>(value));
  }
}

int bind_value(sqlio_stmt* stmt, int index, Value value) {
  sqlio_db* db = stmt->db;
  const Status bound = stmt->statement->bind(index, std::move(value));
  if (!bound.ok()) return fail(db, bound);
  return set_error(db, SQLIO_OK, nullptr);
}

// The value of a column, or null with SQLITE_RANGE set when there is no
// row or no such column (columnMem).
const Value* column_value(sqlio_stmt* stmt, int column) {
  if (!stmt->has_row || column < 0 || column >= stmt->statement->column_count()) {
    set_error(stmt->db, SQLIO_RANGE, nullptr);
    return nullptr;
  }
  return &stmt->statement->column(column);
}

// The text form of a number, kept until the row changes. The vectors are
// sized at each new row (new_row), never here, so the texts handed out for
// this row stay where they are.
const std::string& rendered(sqlio_stmt* stmt, int column, const Value& value) {
  const auto i = static_cast<std::size_t>(column);
  if (!stmt->has_text[i]) {
    stmt->text[i] = sqlio::sql::to_text(value);
    stmt->has_text[i] = true;
  }
  return stmt->text[i];
}

void start_session(sqlio_db* db, Database& engine, bool read_only) {
  db->read_only = read_only;
  sqlio::api::SessionOptions options;
  options.read_only = read_only;
  options.timeout = db->timeout;  // a deferred open can have an explicit zero
  options.limits = parse_limits(db->limits);
  options.max_value_size = static_cast<std::uint64_t>(db->limits[SQLIO_LIMIT_LENGTH]);
  db->session = std::make_unique<sqlio::api::Session>(engine, options);
  if (db->deferred_functions != nullptr) {
    db->session->functions() = std::move(*db->deferred_functions);
    db->deferred_functions.reset();
  }
  db->live_session.store(db->session.get(), std::memory_order_release);
}

// The old row's texts go (before a step, and at reset).
void forget_row(sqlio_stmt* stmt) noexcept {
  stmt->has_row = false;
  for (std::size_t i = 0; i < stmt->has_text.size(); ++i) stmt->has_text[i] = false;
}

// After a step: the vectors fit the statement's columns (which the step's
// re-bind may have changed), before any text of the row is handed out.
void new_row(sqlio_stmt* stmt, bool has_row) {
  const auto columns = static_cast<std::size_t>(stmt->statement->column_count());
  stmt->text.resize(columns);
  stmt->has_text.assign(columns, false);
  stmt->has_row = has_row;
}

}  // namespace

// --- Application-defined functions (M6-2): the types and helpers --------------

struct sqlio_value {
  const Value* value = nullptr;
  std::string text;  // a number's text, made by sqlio_value_text or _blob
  bool has_text = false;
};

struct sqlio_context {
  void* user_data = nullptr;
  Value result;
  int error = SQLIO_OK;  // SQLIO_ERROR, SQLIO_TOOBIG or SQLIO_NOMEM once set
};

namespace {

// A function's error, whatever it said (sqlio's messages are fixed texts).
constexpr Status kFunctionRaised(StatusCode::kError, "user-defined function raised exception");
constexpr Status kFunctionNoMemory(StatusCode::kNoMemory, "out of memory");
constexpr int kMaxFunctionArguments = 1000;  // SQLITE_MAX_FUNCTION_ARG
constexpr std::size_t kMaxFunctionName = 255;

// A C function: xFunc for a scalar one, null for an aggregate (whose
// xStep and xFinal M6-8b will keep when it evaluates aggregates). Its
// xDestroy runs when the last statement using it lets go.
class CFunction final : public sqlio::sql::FunctionImpl {
 public:
  CFunction(void (*x_func)(sqlio_context*, int, sqlio_value**), void* app, void (*destroy)(void*)) noexcept
      : x_func_(x_func), app_(app), destroy_(destroy) {}
  ~CFunction() override {
    if (destroy_ != nullptr) destroy_(app_);
  }
  CFunction(const CFunction&) = delete;
  CFunction& operator=(const CFunction&) = delete;

  sqlio::Result<Value> call(const std::vector<Value>& args) override {
    if (x_func_ == nullptr) return kFunctionRaised;  // an aggregate: the binder does not let it run yet
    std::vector<sqlio_value> values(args.size());
    std::vector<sqlio_value*> argv(args.size());
    for (std::size_t i = 0; i < args.size(); ++i) {
      values[i].value = &args[i];
      argv[i] = &values[i];
    }
    sqlio_context context;
    context.user_data = app_;
    x_func_(&context, static_cast<int>(args.size()), argv.empty() ? nullptr : argv.data());
    switch (context.error) {
      case SQLIO_OK: return std::move(context.result);
      case SQLIO_TOOBIG: return sqlio::exec::kValueTooBig;
      case SQLIO_NOMEM: return kFunctionNoMemory;
      default: return kFunctionRaised;
    }
  }

 private:
  void (*x_func_)(sqlio_context*, int, sqlio_value**);
  void* app_;
  void (*destroy_)(void*);
};

const std::string& value_text(sqlio_value* v) {
  if (v->value->type == Value::Type::kText || v->value->type == Value::Type::kBlob) return v->value->bytes;
  if (!v->has_text) {
    v->text = sqlio::sql::to_text(*v->value);
    v->has_text = true;
  }
  return v->text;
}

}  // namespace

namespace {

void result_bytes(sqlio_context* context, const char* value, int n, sqlio_destructor_type destructor, bool text) {
  const bool owned = destructor != SQLIO_STATIC && destructor != SQLIO_TRANSIENT;
  if (context == nullptr) {
    if (owned && value != nullptr) destructor(const_cast<char*>(value));
    return;
  }
  try {
    if (value == nullptr) {
      context->result = Value::null();
    } else {
      if (n < 0) {
        if (!text) {
          context->error = SQLIO_TOOBIG;  // a blob needs its length (SQLite's API armor: TOOBIG)
        } else {
          n = static_cast<int>(std::strlen(value));
        }
      }
      if (n >= 0) {
        std::string bytes(value, static_cast<std::size_t>(n));
        context->result = text ? Value::of_text(std::move(bytes)) : Value::of_blob(std::move(bytes));
      }
    }
  } catch (...) {
    context->error = SQLIO_NOMEM;
  }
  if (owned && value != nullptr) destructor(const_cast<char*>(value));
}

}  // namespace

extern "C" {

int sqlio_open_v2(const char* filename, sqlio_db** out, int flags, const char* vfs) {
  if (out == nullptr) return SQLIO_MISUSE;
  *out = nullptr;
  sqlio_db* db = new (std::nothrow) sqlio_db();
  if (db == nullptr) return SQLIO_NOMEM;
  try {
    const sqlio::capi::OpenDecision decision = sqlio::capi::decide_open(filename, flags);
    db->extended_codes = (flags & SQLIO_OPEN_EXRESCODE) != 0;
    default_limits(db->limits);
    *out = db;
    // Flags and the URI first, then the VFS name, as openDatabase.
    if (decision.code != SQLIO_OK) return set_error(db, decision.code, decision.message);
    if (vfs != nullptr) return set_error(db, SQLIO_ERROR, "no such vfs");
    const sqlio::capi::OpenTarget& target = decision.target;
    Database* engine = nullptr;
    if (target.shared) {
      sqlio::Result<std::shared_ptr<Database>> opened = sqlio::api::process_memory_registry().open(target.path);
      if (!opened.ok()) return fail(db, opened.status());
      db->shared = std::move(opened).value();
      engine = db->shared.get();
    } else if (target.memory) {
      // Nothing of a ":memory:" database outlives it: its syncs keep nothing
      // (a tracked MemoryVfs would copy the whole WAL at every commit).
      db->memory_vfs = std::make_unique<sqlio::MemoryVfs>(sqlio::MemoryDurability::kNone);
      sqlio::StorageOptions storage;
      storage.create = true;
      sqlio::Result<std::unique_ptr<Database>> opened = Database::open(*db->memory_vfs, "memory.db", storage);
      if (!opened.ok()) return fail(db, opened.status());
      db->memory_db = std::move(opened).value();
      engine = db->memory_db.get();
    } else {
      sqlio::api::SharedOpenOptions options;
      options.read_only = target.read_only;
      options.create = target.create;
      sqlio::Result<std::shared_ptr<Database>> opened =
          sqlio::api::process_registry().open(target.path, options);
      if (!opened.ok() && opened.status().code() == sqlio::StatusCode::kIncompatibleFormat) {
        db->deferred = true;  // as SQLite: the first statement reports it
        db->deferred_path = target.path;
        db->deferred_options = options;
        db->deferred_options.create = false;  // read again, never made anew (SQLite keeps its handle)
        db->deferred_error = opened.status();
        db->read_only = target.read_only;
        return set_error(db, SQLIO_OK, nullptr);
      }
      if (!opened.ok()) return fail(db, opened.status());
      db->shared = std::move(opened).value();
      engine = db->shared.get();
    }
    start_session(db, *engine, target.read_only);
    return set_error(db, SQLIO_OK, nullptr);
  } catch (...) {
    // As SQLite: out of memory at open gives no connection.
    *out = nullptr;
    destroy(db);
    return SQLIO_NOMEM;
  }
}

int sqlio_close(sqlio_db* db) {
  if (db == nullptr) return SQLIO_OK;
  {
    Entered entered(db);
    if (!entered.ok()) return SQLIO_MISUSE;
    if (db->statements > 0) return set_error(db, SQLIO_BUSY, kUnfinalized);
  }
  destroy(db);
  return SQLIO_OK;
}

int sqlio_close_v2(sqlio_db* db) {
  if (db == nullptr) return SQLIO_OK;
  {
    Entered entered(db);
    if (!entered.ok()) return SQLIO_MISUSE;
    if (db->statements > 0) {
      db->zombie = true;  // closed when its last statement is finalized
      return SQLIO_OK;
    }
  }
  destroy(db);
  return SQLIO_OK;
}

int sqlio_prepare_v2(sqlio_db* db, const char* sql, int nbyte, sqlio_stmt** out, const char** tail) {
  if (out != nullptr) *out = nullptr;
  if (db == nullptr || out == nullptr || sql == nullptr) return SQLIO_MISUSE;
  Entered entered(db);
  if (!entered.ok() || db->zombie) return SQLIO_MISUSE;
  try {
    if (db->session == nullptr && db->deferred) {  // a file read again, as SQLite reads it
      sqlio::Result<std::shared_ptr<Database>> opened =
          sqlio::api::process_registry().open(db->deferred_path, db->deferred_options);
      // Still not a database, or gone: NOTADB, as SQLite's handle answers.
      if (!opened.ok()) return fail(db, opened.status().code() == sqlio::StatusCode::kIncompatibleFormat
                                            ? opened.status()
                                            : db->deferred_error);
      db->shared = std::move(opened).value();
      db->deferred = false;
      start_session(db, *db->shared, db->read_only);
    }
    if (db->session == nullptr) return SQLIO_MISUSE;
    std::size_t length = 0;
    if (nbyte < 0) {
      length = std::strlen(sql);
    } else {
      while (length < static_cast<std::size_t>(nbyte) && sql[length] != '\0') ++length;
    }
    std::size_t end = 0;
    sqlio::Result<std::unique_ptr<sqlio::api::Statement>> prepared =
        db->session->prepare(std::string_view(sql, length), &end);
    if (tail != nullptr) *tail = sql + end;
    if (!prepared.ok()) return fail(db, prepared.status());
    if (prepared.value() == nullptr) return set_error(db, SQLIO_OK, nullptr);
    std::unique_ptr<sqlio_stmt> stmt = std::make_unique<sqlio_stmt>();
    stmt->db = db;
    stmt->statement = std::move(prepared).value();
    ++db->statements;
    *out = stmt.release();
    return set_error(db, SQLIO_OK, nullptr);
  } catch (...) {
    return no_memory(db);
  }
}

int sqlio_step(sqlio_stmt* stmt) {
  if (stmt == nullptr) return SQLIO_MISUSE;
  sqlio_db* db = stmt->db;
  Entered entered(db);
  if (!entered.ok()) return SQLIO_MISUSE;
  try {
    forget_row(stmt);
    stmt->ran = true;
    const sqlio::Result<bool> row = stmt->statement->step();
    if (!row.ok()) {
      const int rc = fail(db, row.status());
      stmt->last_error = db->error.load(std::memory_order_relaxed);
      stmt->last_message = db->message.load(std::memory_order_relaxed);
      return rc;
    }
    stmt->last_error = SQLIO_OK;
    stmt->last_message = nullptr;
    new_row(stmt, row.value());
    // As sqlite3_step: the connection's code is ROW or DONE.
    return set_error(db, row.value() ? SQLIO_ROW : SQLIO_DONE, nullptr);
  } catch (...) {
    stmt->last_error = SQLIO_NOMEM;
    stmt->last_message = nullptr;
    return no_memory(db);
  }
}

int sqlio_reset(sqlio_stmt* stmt) {
  if (stmt == nullptr) return SQLIO_OK;
  sqlio_db* db = stmt->db;
  Entered entered(db);
  if (!entered.ok()) return SQLIO_MISUSE;
  forget_row(stmt);
  stmt->statement->reset();
  // The error of the last step, once (sqlite3_reset); the connection's
  // error changes only if the statement ran since its last reset.
  const int rc = masked(db, stmt->last_error);
  if (stmt->ran) set_error(db, stmt->last_error, stmt->last_message);
  stmt->ran = false;
  stmt->last_error = SQLIO_OK;
  stmt->last_message = nullptr;
  return rc;
}

int sqlio_finalize(sqlio_stmt* stmt) {
  if (stmt == nullptr) return SQLIO_OK;
  sqlio_db* db = stmt->db;
  int rc = SQLIO_OK;
  bool close = false;
  {
    Entered entered(db);
    if (!entered.ok()) return SQLIO_MISUSE;
    rc = masked(db, stmt->last_error);
    if (stmt->ran) set_error(db, stmt->last_error, stmt->last_message);
    delete stmt;
    --db->statements;
    close = db->zombie && db->statements == 0;
  }
  if (close) destroy(db);
  return rc;
}

int sqlio_stmt_readonly(sqlio_stmt* stmt) {
  if (stmt == nullptr) return 1;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  return stmt->statement->readonly() ? 1 : 0;
}

int sqlio_bind_null(sqlio_stmt* stmt, int index) {
  if (stmt == nullptr) return SQLIO_MISUSE;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLIO_MISUSE;
  try {
    return bind_value(stmt, index, Value::null());
  } catch (...) {
    return no_memory(stmt->db);
  }
}

int sqlio_bind_int64(sqlio_stmt* stmt, int index, sqlio_int64 value) {
  if (stmt == nullptr) return SQLIO_MISUSE;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLIO_MISUSE;
  try {
    return bind_value(stmt, index, Value::of_integer(value));
  } catch (...) {
    return no_memory(stmt->db);
  }
}

int sqlio_bind_double(sqlio_stmt* stmt, int index, double value) {
  if (stmt == nullptr) return SQLIO_MISUSE;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLIO_MISUSE;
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
int bind_bytes(sqlio_stmt* stmt, int index, const void* value, std::size_t n, bool text) {
  sqlio_db* db = stmt->db;
  const int unbound = bind_value(stmt, index, Value::null());
  if (unbound != SQLIO_OK || value == nullptr) return unbound;
  if (n > static_cast<std::size_t>(db->limits[SQLIO_LIMIT_LENGTH])) {
    return set_error(db, SQLIO_TOOBIG, nullptr);
  }
  std::string bytes(static_cast<const char*>(value), n);
  return bind_value(stmt, index, text ? Value::of_text(std::move(bytes)) : Value::of_blob(std::move(bytes)));
}

}  // namespace

int sqlio_bind_text(sqlio_stmt* stmt, int index, const char* value, int n,
                        sqlio_destructor_type destructor) {
  int rc = SQLIO_MISUSE;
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

int sqlio_bind_blob(sqlio_stmt* stmt, int index, const void* value, int n,
                        sqlio_destructor_type destructor) {
  int rc = SQLIO_MISUSE;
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

int sqlio_bind_parameter_count(sqlio_stmt* stmt) {
  if (stmt == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  return stmt->statement->parameter_count();
}

const char* sqlio_bind_parameter_name(sqlio_stmt* stmt, int index) {
  if (stmt == nullptr) return nullptr;
  Entered entered(stmt->db);
  if (!entered.ok()) return nullptr;
  return stmt->statement->parameter_name(index);
}

int sqlio_bind_parameter_index(sqlio_stmt* stmt, const char* name) {
  if (stmt == nullptr || name == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  return stmt->statement->parameter_index(name);
}

int sqlio_clear_bindings(sqlio_stmt* stmt) {
  if (stmt == nullptr) return SQLIO_OK;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLIO_MISUSE;
  stmt->statement->clear_bindings();
  return SQLIO_OK;
}

int sqlio_column_count(sqlio_stmt* stmt) {
  if (stmt == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  return stmt->statement->column_count();
}

const char* sqlio_column_name(sqlio_stmt* stmt, int column) {
  if (stmt == nullptr) return nullptr;
  Entered entered(stmt->db);
  if (!entered.ok() || column < 0 || column >= stmt->statement->column_count()) return nullptr;
  return stmt->statement->column_name(column).c_str();
}

const char* sqlio_column_decltype(sqlio_stmt* stmt, int column) {
  if (stmt == nullptr) return nullptr;
  Entered entered(stmt->db);
  if (!entered.ok() || column < 0 || column >= stmt->statement->column_count()) return nullptr;
  const std::string* type = stmt->statement->column_decltype(column);
  return type == nullptr ? nullptr : type->c_str();
}

int sqlio_column_type(sqlio_stmt* stmt, int column) {
  if (stmt == nullptr) return SQLIO_NULL;
  Entered entered(stmt->db);
  if (!entered.ok()) return SQLIO_NULL;
  const Value* value = column_value(stmt, column);
  if (value == nullptr) return SQLIO_NULL;
  switch (value->type) {
    case Value::Type::kInteger: return SQLIO_INTEGER;
    case Value::Type::kReal: return SQLIO_FLOAT;
    case Value::Type::kText: return SQLIO_TEXT;
    case Value::Type::kBlob: return SQLIO_BLOB;
    case Value::Type::kNull: break;
  }
  return SQLIO_NULL;
}

sqlio_int64 sqlio_column_int64(sqlio_stmt* stmt, int column) {
  if (stmt == nullptr) return 0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0;
  const Value* value = column_value(stmt, column);
  return value == nullptr ? 0 : sqlio::sql::to_int64(*value);
}

double sqlio_column_double(sqlio_stmt* stmt, int column) {
  if (stmt == nullptr) return 0.0;
  Entered entered(stmt->db);
  if (!entered.ok()) return 0.0;
  try {
    const Value* value = column_value(stmt, column);
    return value == nullptr ? 0.0 : sqlio::sql::to_double(*value);
  } catch (...) {
    no_memory(stmt->db);
    return 0.0;
  }
}

const unsigned char* sqlio_column_text(sqlio_stmt* stmt, int column) {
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

const void* sqlio_column_blob(sqlio_stmt* stmt, int column) {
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

int sqlio_column_bytes(sqlio_stmt* stmt, int column) {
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

sqlio_int64 sqlio_changes64(sqlio_db* db) {
  if (db == nullptr) return 0;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 0;
  return db->session->changes();
}

sqlio_int64 sqlio_total_changes64(sqlio_db* db) {
  if (db == nullptr) return 0;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 0;
  return db->session->total_changes();
}

sqlio_int64 sqlio_last_insert_rowid(sqlio_db* db) {
  if (db == nullptr) return 0;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 0;
  return db->session->last_insert_rowid();
}

int sqlio_get_autocommit(sqlio_db* db) {
  if (db == nullptr) return 1;
  Entered entered(db);
  if (!entered.ok() || db->session == nullptr) return 1;
  return db->session->autocommit() ? 1 : 0;
}

int sqlio_txn_state(sqlio_db* db, const char* schema) {
  if (db == nullptr) return -1;
  Entered entered(db);
  if (!entered.ok() || !is_main(schema)) return -1;
  if (db->session == nullptr) return db->deferred ? SQLIO_TXN_NONE : -1;  // a file not yet a database
  switch (db->session->txn_state()) {
    case sqlio::api::TxnState::kNone: return SQLIO_TXN_NONE;
    case sqlio::api::TxnState::kRead: return SQLIO_TXN_READ;
    case sqlio::api::TxnState::kWrite: return SQLIO_TXN_WRITE;
  }
  return -1;
}

int sqlio_db_readonly(sqlio_db* db, const char* name) {
  if (db == nullptr) return -1;
  Entered entered(db);
  if (!entered.ok() || !is_main(name)) return -1;
  if (db->session == nullptr) return db->deferred ? (db->read_only ? 1 : 0) : -1;  // from the open flags
  return db->read_only || !db->session->database().writable().ok() ? 1 : 0;
}

// --- Application-defined functions (M6-2) -------------------------------------

int sqlio_create_function_v2(sqlio_db* db, const char* name, int nArg, int eTextRep, void* pApp,
                             void (*xFunc)(sqlio_context*, int, sqlio_value**),
                             void (*xStep)(sqlio_context*, int, sqlio_value**), void (*xFinal)(sqlio_context*),
                             void (*xDestroy)(void*)) {
  if (db == nullptr) return SQLIO_MISUSE;
  // As SQLite's createFunctionApi, xDestroy runs when the call fails.
  const auto refuse = [&](int code) {
    if (xDestroy != nullptr) xDestroy(pApp);
    return code;
  };
  Entered entered(db);
  if (!entered.ok()) return refuse(SQLIO_MISUSE);
  if (name == nullptr || (xFunc != nullptr && xFinal != nullptr) || ((xFinal == nullptr) != (xStep == nullptr)) ||
      nArg < -1 || nArg > kMaxFunctionArguments || std::strlen(name) > kMaxFunctionName) {
    return refuse(set_error(db, SQLIO_MISUSE, nullptr));
  }
  sqlio::sql::FunctionRegistry* registry = nullptr;
  if (db->session != nullptr) {
    registry = &db->session->functions();
  } else if (db->deferred) {
    if (db->deferred_functions == nullptr) {
      try {
        db->deferred_functions = std::make_unique<sqlio::sql::FunctionRegistry>();
      } catch (...) {
        return refuse(no_memory(db));
      }
    }
    registry = db->deferred_functions.get();
  } else {
    return refuse(set_error(db, SQLIO_MISUSE, nullptr));
  }
  const bool removing = xFunc == nullptr && xStep == nullptr;
  // What sqlite3CreateFunc checks with sqlite3FindFunction(..., 0): the
  // function a call with nArg arguments would use now, if it has exactly
  // nArg and an implementation (a removed entry wins the lookup and counts
  // as none; with no entry of the connection, a built-in one).
  const std::shared_ptr<const sqlio::sql::FunctionDef> current = registry->find(name, nArg);
  const bool builtin = current == nullptr && sqlio::sql::is_builtin_function(name, nArg);
  const bool existing = builtin || (current != nullptr && current->impl != nullptr && current->arguments == nArg);
  if (existing) {
    if (db->session != nullptr && db->session->has_active_statement()) {
      return refuse(set_error(db, SQLIO_BUSY, "unable to delete/modify user-function due to active statements"));
    }
  } else if (removing) {
    return refuse(set_error(db, SQLIO_OK, nullptr));  // nothing to remove: a no-op, as in SQLite
  }
  try {
    if (removing) {
      // An entry without an implementation stays and hides any built-in
      // (SQLite's removed FuncDef); the old definition's xDestroy runs
      // once no statement uses it.
      if (builtin) {
        registry->hide(name, nArg);
      } else {
        registry->remove(name, nArg);
      }
      return refuse(set_error(db, SQLIO_OK, nullptr));
    }
    sqlio::sql::FunctionDef def;
    def.name = name;
    def.arguments = nArg;
    def.deterministic = (eTextRep & SQLIO_DETERMINISTIC) != 0;
    def.keeps_retry = (eTextRep & (SQLIO_DETERMINISTIC | SQLIO_INNOCUOUS)) != 0;  // ADR-0008
    def.aggregate = xStep != nullptr;
    def.impl = std::make_shared<CFunction>(xFunc, pApp, xDestroy);
    registry->put(std::move(def));
  } catch (...) {
    return refuse(no_memory(db));
  }
  return set_error(db, SQLIO_OK, nullptr);
}

void* sqlio_user_data(sqlio_context* context) { return context == nullptr ? nullptr : context->user_data; }

int sqlio_value_type(sqlio_value* value) {
  if (value == nullptr) return SQLIO_NULL;
  switch (value->value->type) {
    case Value::Type::kInteger: return SQLIO_INTEGER;
    case Value::Type::kReal: return SQLIO_FLOAT;
    case Value::Type::kText: return SQLIO_TEXT;
    case Value::Type::kBlob: return SQLIO_BLOB;
    case Value::Type::kNull: break;
  }
  return SQLIO_NULL;
}

sqlio_int64 sqlio_value_int64(sqlio_value* value) {
  return value == nullptr ? 0 : sqlio::sql::to_int64(*value->value);
}

double sqlio_value_double(sqlio_value* value) {
  if (value == nullptr) return 0.0;
  try {
    return sqlio::sql::to_double(*value->value);
  } catch (...) {
    return 0.0;
  }
}

const unsigned char* sqlio_value_text(sqlio_value* value) {
  if (value == nullptr || value->value->type == Value::Type::kNull) return nullptr;
  try {
    return reinterpret_cast<const unsigned char*>(value_text(value).c_str());
  } catch (...) {
    return nullptr;
  }
}

const void* sqlio_value_blob(sqlio_value* value) {
  if (value == nullptr || value->value->type == Value::Type::kNull) return nullptr;
  try {
    const std::string& bytes = value_text(value);
    return bytes.empty() ? nullptr : bytes.data();  // a zero-length BLOB is NULL
  } catch (...) {
    return nullptr;
  }
}

int sqlio_value_bytes(sqlio_value* value) {
  if (value == nullptr || value->value->type == Value::Type::kNull) return 0;
  try {
    return static_cast<int>(value_text(value).size());
  } catch (...) {
    return 0;
  }
}

void sqlio_result_null(sqlio_context* context) {
  if (context != nullptr) context->result = Value::null();
}

void sqlio_result_int64(sqlio_context* context, sqlio_int64 value) {
  if (context != nullptr) context->result = Value::of_integer(value);
}

void sqlio_result_double(sqlio_context* context, double value) {
  if (context == nullptr) return;
  // A NaN is stored as NULL (sqlite3VdbeMemSetDouble).
  context->result = std::isnan(value) ? Value::null() : Value::of_real(value);
}


void sqlio_result_text(sqlio_context* context, const char* value, int n, sqlio_destructor_type destructor) {
  result_bytes(context, value, n, destructor, true);
}

void sqlio_result_blob(sqlio_context* context, const void* value, int n, sqlio_destructor_type destructor) {
  result_bytes(context, static_cast<const char*>(value), n, destructor, false);
}

void sqlio_result_error(sqlio_context* context, const char* /*message*/, int /*n*/) {
  if (context != nullptr) context->error = SQLIO_ERROR;
}

void sqlio_result_error_toobig(sqlio_context* context) {
  if (context != nullptr) context->error = SQLIO_TOOBIG;
}

void sqlio_result_error_nomem(sqlio_context* context) {
  if (context != nullptr) context->error = SQLIO_NOMEM;
}

int sqlio_busy_timeout(sqlio_db* db, int milliseconds) {
  if (db == nullptr) return SQLIO_MISUSE;
  Entered entered(db);
  if (!entered.ok()) return SQLIO_MISUSE;
  db->timeout = std::chrono::milliseconds(milliseconds > 0 ? milliseconds : 0);
  if (db->session == nullptr) return db->deferred ? SQLIO_OK : SQLIO_MISUSE;
  db->session->set_timeout(db->timeout);
  return SQLIO_OK;
}

int sqlio_limit(sqlio_db* db, int id, int new_value) {
  if (db == nullptr || id < 0 || id >= kLimitCount) return -1;
  Entered entered(db);
  if (!entered.ok()) return -1;
  const int old = db->limits[id];
  if (new_value >= 0) {
    if (new_value > kHardLimits[id]) {
      new_value = kHardLimits[id];
    } else if (id == SQLIO_LIMIT_LENGTH && new_value < kMinLength) {
      new_value = kMinLength;
    }
    db->limits[id] = new_value;
    if (db->session != nullptr) {
      db->session->set_limits(parse_limits(db->limits));
      db->session->set_max_value_size(static_cast<std::uint64_t>(db->limits[SQLIO_LIMIT_LENGTH]));
    }
  }
  return old;
}

int sqlio_extended_result_codes(sqlio_db* db, int on) {
  if (db == nullptr) return SQLIO_MISUSE;
  Entered entered(db);
  if (!entered.ok()) return SQLIO_MISUSE;
  db->extended_codes = on != 0;
  return SQLIO_OK;
}

void sqlio_interrupt(sqlio_db* db) {
  // Any thread: only the session's atomic flag is touched.
  if (db == nullptr) return;
  if (sqlio::api::Session* session = db->live_session.load(std::memory_order_acquire)) session->interrupt();
}

int sqlio_is_interrupted(sqlio_db* db) {
  if (db == nullptr) return 0;
  sqlio::api::Session* session = db->live_session.load(std::memory_order_acquire);
  return session != nullptr && session->is_interrupted() ? 1 : 0;
}

int sqlio_errcode(sqlio_db* db) {
  if (db == nullptr) return SQLIO_NOMEM;
  return masked(db, db->error.load(std::memory_order_relaxed));
}

int sqlio_extended_errcode(sqlio_db* db) {
  if (db == nullptr) return SQLIO_NOMEM;
  return db->error.load(std::memory_order_relaxed);
}

const char* sqlio_errmsg(sqlio_db* db) {
  if (db == nullptr) return sqlio::capi::error_string(SQLIO_NOMEM);
  const int error = db->error.load(std::memory_order_relaxed);
  const char* message = db->message.load(std::memory_order_relaxed);
  if (message != nullptr && error != SQLIO_OK) return message;
  return sqlio::capi::error_string(error);
}

const char* sqlio_errstr(int code) { return sqlio::capi::error_string(code); }

const char* sqlio_libversion(void) { return sqlio::version_string(); }

int sqlio_libversion_number(void) {
  const sqlio::Version v = sqlio::version();
  return v.major * 1000000 + v.minor * 1000 + v.patch;
}

const char* sqlio_sourceid(void) { return SQLIO_SOURCE_ID; }

int sqlio_complete(const char* sql) { return sql != nullptr && sqlio::sql::complete(sql) ? 1 : 0; }

void sqlio_free(void* memory) { std::free(memory); }

}  // extern "C"

namespace sqlio {
namespace capi {

int open_over(Database& engine, int flags, sqlio_db** out) {
  *out = nullptr;
  std::unique_ptr<sqlio_db> db(new (std::nothrow) sqlio_db());
  if (db == nullptr) return SQLIO_NOMEM;
  try {
    db->extended_codes = (flags & SQLIO_OPEN_EXRESCODE) != 0;
    default_limits(db->limits);
    start_session(db.get(), engine, (flags & SQLIO_OPEN_READONLY) != 0);
  } catch (...) {
    return SQLIO_NOMEM;
  }
  *out = db.release();
  return SQLIO_OK;
}

const sqlio::MemoryVfs* memory_vfs_of(const sqlio_db* db) { return db->memory_vfs.get(); }

int busy_timeout_ms(const sqlio_db* db) {
  return db->session == nullptr ? -1 : static_cast<int>(db->session->options().timeout.count());
}

}  // namespace capi
}  // namespace sqlio
