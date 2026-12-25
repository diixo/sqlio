#include "api/session.h"

#include "schema/table_schema.h"
#include "core/check.h"
#include "core/metrics.h"
#include "transaction/bind_table.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace sqlio {
namespace api {
namespace {

constexpr Status kNested(StatusCode::kError, "cannot start a transaction within a transaction");
constexpr Status kNoCommit(StatusCode::kError, "cannot commit - no transaction is active");
constexpr Status kNoRollback(StatusCode::kError, "cannot rollback - no transaction is active");
constexpr Status kRolledBack(StatusCode::kAbort, "the transaction was rolled back");
constexpr Status kRunning(StatusCode::kMisuse, "the statement is running: reset it first");
constexpr Status kBindRange(StatusCode::kLimitExceeded, StatusDetail::kRange, "bind index out of range");
constexpr Status kTimedOut(StatusCode::kBusyTimeout, "timed out waiting to run the statement again");
constexpr Status kInterrupted(StatusCode::kInterrupted, "interrupted");
constexpr Status kTempSchema(StatusCode::kUnsupported, "the temp schema is not supported");
constexpr Status kUnknownDatabase(StatusCode::kError, "unknown database");
constexpr Status kReadOnlyConnection(StatusCode::kUnsupported, StatusDetail::kReadOnly,
                                     "attempt to write a readonly database");

bool writes(sql::StatementKind kind) {
  return kind == sql::StatementKind::kInsert || kind == sql::StatementKind::kUpdate ||
         kind == sql::StatementKind::kDelete;
}

bool binds(sql::StatementKind kind) { return kind == sql::StatementKind::kSelect || writes(kind); }

constexpr Status kTooManyAssignments(StatusCode::kError, "too many columns in set list");

// A CREATE TABLE that SQLite cannot code under SQLITE_LIMIT_LENGTH or COLUMN:
// sqlite3EndTable writes the sqlite_schema row with the nested
//   UPDATE 'main'.sqlite_master SET type='table', name=%Q, tbl_name=%Q,
//   rootpage=#2, sql=%Q WHERE rowid=#1
// (registers 1 and 2 from sqlite3StartTable), whose sqlite3_mprintf is
// bounded by the limit: beyond its 70-byte stack buffer, a text of n bytes
// needs n+1 <= limit, else the prepare fails with TOOBIG. The text is
// longer than the row itself, so this covers the row's record too. Not for
// IF NOT EXISTS on a table that exists: SQLite codes nothing.
Status check_create_limits(Database& db, Transaction& txn, const sql::CreateTable& create, const std::string& text,
                           const SessionOptions& options) {
  const auto quoted = [](const std::string& s) {
    return s.size() + 2 + static_cast<std::size_t>(std::count(s.begin(), s.end(), '\''));
  };
  std::string stored = "CREATE TABLE ";
  stored.append(text, create.text_begin, create.text_end - create.text_begin);
  const std::string& name = create.table.name;
  const std::size_t n = std::string("UPDATE ").size() + quoted("main") +
                        std::string(".sqlite_master SET type='table', name=").size() + quoted(name) +
                        std::string(", tbl_name=").size() + quoted(name) + std::string(", rootpage=#2, sql=").size() +
                        quoted(stored) + std::string(" WHERE rowid=#1").size();
  // The nested sqlite_schema UPDATE itself has five assignments.
  const int columns = options.limits.max_columns;
  const bool too_wide = static_cast<std::int64_t>(create.columns.size()) > columns;
  if (!too_wide && columns >= 5 && (n < 70 || n + 1 <= options.max_value_size)) return Status::Ok();
  if (create.if_not_exists) {
    const Result<std::optional<ResolvedTable>> existing = db.resolve_table(txn, name);
    if (!existing.ok()) return existing.status();
    if (existing.value()) return Status::Ok();
  }
  if (too_wide) return Status(StatusCode::kError, "too many columns");
  if (columns < 5) return kTooManyAssignments;
  return exec::kValueTooBig;
}

Status prepare_drop(Database& db, Transaction& txn, const sql::DropTable& drop, const SessionOptions& options) {
  const std::string& schema = drop.table.schema;
  if (!schema.empty() && !schemadef::same_name(schema, "main")) {
    return schemadef::same_name(schema, "temp") ? kTempSchema : kUnknownDatabase;
  }
  // DROP's nested rootpage UPDATE needs one assignment at prepare time.
  // Lowering the limit later does not invalidate an already prepared DROP.
  if (options.limits.max_columns == 0) {
    const auto existing = db.resolve_table(txn, drop.table.name);
    if (!existing.ok()) return existing.status();
    if (existing.value()) return kTooManyAssignments;
  }
  return db.check_drop_table(txn, drop.table.name, drop.if_exists);
}

std::chrono::steady_clock::time_point deadline_after(std::chrono::milliseconds timeout) {
  const auto now = std::chrono::steady_clock::now();
  if (timeout <= std::chrono::milliseconds::zero()) return now;
  if (timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - now)) {
    return std::chrono::steady_clock::time_point::max();
  }
  return now + timeout;
}

}  // namespace

// --- Session ------------------------------------------------------------------------------

Session::Session(Database& db, SessionOptions options) : db_(db), options_(std::move(options)) {}

Session::~Session() {
  SQLIO_CHECK(statements_.empty(), "a session's statements must go before it");
  if (txn_) db_.manager().rollback(*txn_);
}

Result<std::unique_ptr<Statement>> Session::prepare(std::string_view sql, std::size_t* tail) {
  sql::ParseResult parsed = sql::parse_statement(sql, options_.limits, sql::ParseMode::kStatement, &functions_);
  if (tail != nullptr) *tail = parsed.tail;
  if (!parsed.status.ok()) return parsed.status;
  if (!parsed.has_statement) return std::unique_ptr<Statement>();
  std::string text(sql.substr(0, parsed.tail));  // the parser's offsets count from its start
  std::unique_ptr<Statement> statement(new Statement(*this, std::move(text), std::move(parsed)));
  const sql::Statement& st = statement->parsed_.statement;
  const bool ddl = st.kind == sql::StatementKind::kCreateTable || st.kind == sql::StatementKind::kDropTable;
  if (binds(st.kind) || ddl) {
    // Names resolved now, as SQLite prepares: in the open transaction, or a
    // read transaction of its own (committed: it wrote nothing).
    std::unique_ptr<Transaction> temporary;
    Transaction* txn = txn_.get();
    if (txn == nullptr) {
      temporary = db_.manager().begin();
      txn = temporary.get();
    }
    Status checked = Status::Ok();
    if (st.kind == sql::StatementKind::kCreateTable) {
      checked = db_.check_create_table(*txn, st.create_table, statement->text_);
      if (checked.ok()) checked = check_create_limits(db_, *txn, st.create_table, statement->text_, options_);
    } else if (st.kind == sql::StatementKind::kDropTable) {
      checked = prepare_drop(db_, *txn, st.drop_table, options_);
    } else {
      checked = statement->bind_in(*txn);
    }
    statement->prepared_ = true;
    if (temporary) (void)db_.manager().commit(*temporary);
    // A database that cannot be written fails DDL when it runs, as SQLite
    // does (and as a read-only session does), not here.
    if (!checked.ok() && checked.detail() != StatusDetail::kReadOnly) return checked;
  }
  return statement;
}

bool Session::has_active_statement() const noexcept {
  for (const Statement* s : statements_) {
    if (s->state_ == Statement::State::kRows) return true;
  }
  return false;
}

TxnState Session::txn_state() const {
  if (!txn_) {
    // A table SELECT may own its snapshot or continue reading after
    // COMMIT or ROLLBACK. A SELECT without FROM reads no database.
    for (const Statement* s : statements_) {
      if (s->state_ == Statement::State::kRows && s->parsed_.statement.select.has_from) return TxnState::kRead;
    }
    return TxnState::kNone;
  }
  if (txn_->exclusive()) return TxnState::kWrite;  // BEGIN IMMEDIATE: a write transaction from the start
  return txn_->written_tables().empty() ? TxnState::kRead : TxnState::kWrite;
}

// A SELECT reading in the transaction reads on through its cursor, which
// outlives the transaction once it commits (ADR-0001); a failed commit
// rolled the transaction back, so such a SELECT fails with ABORT.
Status Session::commit() {
  const Status committed = db_.manager().commit(*txn_);
  // Timed out waiting for the exclusive writer: nothing changed, the
  // transaction stays and COMMIT may run again (ADR-0008, SQLITE_BUSY).
  if (txn_->active()) {
    if (committed.code() == StatusCode::kBusyTimeout) db_.manager().metrics().add(Counter::kBusyTimeouts);
    return committed;
  }
  for (Statement* s : statements_) {
    if (s->reading_ != txn_.get()) continue;
    if (committed.ok()) {
      s->reading_ = nullptr;  // no longer the session's transaction
    } else {
      s->abort();
    }
  }
  record(*txn_);
  txn_.reset();
  schema_changed_ = false;
  if (committed.ok()) db_.after_commit();
  return committed;
}

// As sqlite3RollbackAll: a SELECT still reading in the transaction reads on
// from its snapshot, without the transaction's writes, unless the
// transaction changed the schema; then it fails with ABORT_ROLLBACK.
void Session::rollback() {
  const bool keep_reads = !schema_changed_;
  for (Statement* s : statements_) {
    if (s->reading_ != txn_.get()) continue;
    if (keep_reads) {
      s->reading_ = nullptr;  // no longer the session's transaction
    } else {
      s->abort();
    }
  }
  db_.manager().rollback(*txn_, keep_reads);
  record(*txn_);
  txn_.reset();
  schema_changed_ = false;
}

void Session::record(const Transaction& txn) noexcept {
  last_transaction_.snapshot = txn.snapshot();
  last_transaction_.commit = txn.commit_timestamp();
  last_transaction_.serialized = txn.serialization_timestamp();
  last_transaction_.committed = txn.committed();  // a snapshot (and so serialized) can be 0
  ++last_transaction_.ended;
}

// sqlite3VdbeHalt: a statement's changes, 0 when it failed; the rowid of
// the last row it inserted, even when it then failed.
void Session::count(const exec::WriteResult& result) {
  changes_ = result.changes;
  total_changes_ += result.changes;
  if (result.inserted) last_insert_rowid_ = result.last_rowid;
}

// --- Statement ----------------------------------------------------------------------------

const Value& Statement::column(std::int32_t index) const {
  static const Value null = Value::null();  // sqlite3_column_*: NULL without a row
  if (index < 0 || static_cast<std::size_t>(index) >= row_.size()) return null;
  return row_[static_cast<std::size_t>(index)];
}

const std::string& Statement::column_name(std::int32_t index) const {
  static const std::string none;
  if (index < 0 || static_cast<std::size_t>(index) >= names_.size()) return none;
  return names_[static_cast<std::size_t>(index)];
}

const std::string* Statement::column_decltype(std::int32_t index) const {
  if (index < 0 || static_cast<std::size_t>(index) >= decltypes_.size()) return nullptr;
  const std::optional<std::string>& t = decltypes_[static_cast<std::size_t>(index)];
  return t ? &*t : nullptr;
}

Statement::Statement(Session& session, std::string text, sql::ParseResult parsed)
    : session_(session), text_(std::move(text)), parsed_(std::move(parsed)) {
  parameters_.assign(static_cast<std::size_t>(parsed_.statement.parameter_count), Value::null());
  session_.statements_.insert(this);
}

Statement::~Statement() {
  reset();
  session_.statements_.erase(this);
}

bool Statement::readonly() const noexcept {
  switch (parsed_.statement.kind) {
    case sql::StatementKind::kBegin:  // IMMEDIATE and EXCLUSIVE take the write lock (OP_Transaction p2)
      return parsed_.statement.mode == sql::TransactionMode::kDeferred;
    case sql::StatementKind::kSelect:
    case sql::StatementKind::kCommit:
    case sql::StatementKind::kRollback: return true;
    default: return false;
  }
}

Status Statement::bind(std::int32_t index, Value value) {
  if (state_ != State::kReady) return kRunning;  // vdbeUnbind: running or halted, until reset
  if (index < 1 || index > parameter_count()) return kBindRange;
  // sqlite3_bind_*: vdbeUnbind first, so a value too long leaves NULL.
  parameters_[static_cast<std::size_t>(index - 1)] = Value::null();
  if (exec::too_big(value, session_.options_.max_value_size)) return exec::kValueTooBig;
  parameters_[static_cast<std::size_t>(index - 1)] = std::move(value);
  return Status::Ok();
}

void Statement::clear_bindings() {
  for (Value& v : parameters_) v = Value::null();
}

bool Statement::Lookup::matches(const ResolvedTable& r) const {
  return r.entry.object_id == object_id && r.entry.root_page == root_page && r.entry.name == stored_name &&
         r.schema == schema && r.table_status.code() == status &&
         message == (r.table_status.message() != nullptr ? r.table_status.message() : "");
}

// Binds the statement in `txn`. Each table is looked up in the transaction
// (a validated read, D22) once per execution, and what was resolved is
// handed to the executor. A binding is the same while its lookups give the
// same tables and the session's column limit is unchanged (the binder reads
// nothing else that can change), so the last one is reused then (M4.5-13);
// not after a lookup found no table, whose absence the next execution must
// read again through the binder.
Status Statement::bind_in(Transaction& txn) {
  Database& db = session_.db_;
  resolved_.clear();
  if (bound_ && !lookups_.empty() && bound_max_columns_ == session_.options_.limits.max_columns &&
      bound_functions_version_ == session_.functions_.version()) {
    bool same = true;
    for (const Lookup& l : lookups_) {
      Result<std::optional<ResolvedTable>> r = db.resolve_table(txn, l.name);
      if (!r.ok() || !r.value() || !l.matches(*r.value())) {
        same = false;  // bound again below, which reports any error as before
        break;
      }
      resolved_.push_back(std::move(*r.value()));
    }
    if (same) return Status::Ok();
    resolved_.clear();
  }
  lookups_.clear();
  std::vector<Lookup> lookups;
  bool missing = false;
  const sql::TableLookup lookup = [&](const std::string& name) -> Result<std::optional<sql::BindTable>> {
    Result<std::optional<ResolvedTable>> r = db.resolve_table(txn, name);
    if (!r.ok()) return r.status();
    if (!r.value()) {
      missing = true;
      return std::optional<sql::BindTable>();
    }
    const ResolvedTable& t = *r.value();
    lookups.push_back(Lookup{name, t.entry.object_id, t.entry.root_page, t.entry.name, t.schema, t.table_status.code(),
                             t.table_status.message() != nullptr ? t.table_status.message() : ""});
    sql::BindTable view = bind_table_of(t);
    resolved_.push_back(std::move(*r.value()));
    return std::optional<sql::BindTable>(std::move(view));
  };
  sql::BindLimits limits;
  limits.max_columns = session_.options_.limits.max_columns;
  ++bindings_;
  Result<sql::BoundStatement> bound = sql::bind_statement(parsed_.statement, text_, lookup, limits, &session_.functions_);
  if (!bound.ok()) {
    resolved_.clear();
    return bound.status();
  }
  // The names are replaced only when they changed, so the C ABI's
  // column_name pointers live as long as the names do.
  std::vector<std::string> names;
  std::vector<std::optional<std::string>> decltypes;
  if (parsed_.statement.kind == sql::StatementKind::kSelect) {
    // columnTypeImpl: a type only for a result that is a column (TK_COLUMN),
    // the rowid and its alias as "INTEGER". The SQL subset reads one table.
    const schemadef::TableSchema* table =
        resolved_.size() == 1 && resolved_.front().schema != nullptr ? resolved_.front().schema.get() : nullptr;
    for (const sql::ResultItem& r : bound.value().select.results) {
      names.push_back(r.name);
      std::optional<std::string> type;
      std::int32_t column = r.column;  // a column `*` gave
      bool rowid = false;
      if (r.expr != sql::kNoExpr) {
        const sql::BoundExpr& b = bound.value().exprs[static_cast<std::size_t>(r.expr)];
        column = b.ref == sql::Ref::kColumn ? b.column : -1;
        rowid = b.ref == sql::Ref::kRowid;
      } else if (table != nullptr && column == table->rowid_alias) {
        rowid = true;
      }
      if (rowid) {
        type = "INTEGER";
      } else if (table != nullptr && column >= 0 && static_cast<std::size_t>(column) < table->columns.size()) {
        // A column without a type has BLOB affinity and no declared type;
        // one whose type dequotes to nothing (`c ""`) has "" (NUMERIC).
        const schemadef::ColumnSchema& c = table->columns[static_cast<std::size_t>(column)];
        if (!c.declared_type.empty() || c.affinity != sql::Affinity::kBlob) type = c.declared_type;
      }
      decltypes.push_back(std::move(type));
    }
  }
  // A column name is a string too: one over SQLITE_LIMIT_LENGTH fails the
  // prepare (sqlite3VdbeSetColName, sqlite3ErrorToParser), not a later run.
  if (!prepared_) {
    for (const std::string& name : names) {
      if (name.size() > session_.options_.max_value_size) return exec::kValueTooBig;
    }
  }
  // Keep lookups_ empty until the result metadata is ready. A failed
  // rebind must retry the whole operation on the next step.
  bound_ = std::move(bound).value();
  bound_max_columns_ = limits.max_columns;
  bound_functions_version_ = session_.functions_.version();
  if (names != names_) names_ = std::move(names);
  if (decltypes != decltypes_) decltypes_ = std::move(decltypes);  // so decltype pointers stay valid
  if (!missing) lookups_ = std::move(lookups);
  return Status::Ok();
}

// Done, aborted or failed, the statement is halted: bind() refuses it
// until reset, and the next step runs it again (as sqlite3_step resets).
Result<bool> Statement::step() {
  if (state_ == State::kAborted) {
    state_ = State::kDone;
    row_.clear();
    return kRolledBack;
  }
  if (state_ == State::kDone) reset();
  if (state_ == State::kRows) return next_row();
  Result<bool> started = start();
  if (!started.ok()) state_ = State::kDone;
  return started;
}

void Statement::reset() {
  if (state_ == State::kRows) end_rows();
  state_ = State::kReady;
  row_.clear();
}

// The current row stays readable until the statement's next step or reset
// (sqlite3RollbackAll leaves result rows alone).
void Statement::abort() noexcept {
  query_.reset();
  reading_ = nullptr;
  state_ = State::kAborted;
}

Result<bool> Statement::start() {
  // The interrupt flag is cleared when a statement starts and none other
  // runs (sqlite3_step: db->nVdbeActive == 0).
  bool others = false;
  for (const Statement* s : session_.statements_) {
    if (s != this && s->state_ == State::kRows) others = true;
  }
  if (!others) session_.interrupted_.store(false, std::memory_order_release);
  Database& db = session_.db_;
  const sql::Statement& st = parsed_.statement;
  // busy_timeout bounds the waits in an explicit transaction too.
  if (session_.txn_) session_.txn_->set_wait_deadline(deadline_after(session_.options_.timeout));
  switch (st.kind) {
    case sql::StatementKind::kBegin: {
      if (session_.txn_) return kNested;
      session_.schema_changed_ = false;  // DDL of earlier autocommit statements does not count
      if (st.mode == sql::TransactionMode::kDeferred) {
        session_.txn_ = db.manager().begin();
      } else {
        // IMMEDIATE and EXCLUSIVE: the exclusive-writer token (ADR-0008),
        // refused at once where nothing may be written, as SQLite's write
        // lock is (SQLITE_READONLY).
        if (session_.options_.read_only) return kReadOnlyConnection;
        const Status writable = db.writable();
        if (!writable.ok()) return writable;
        Result<std::unique_ptr<Transaction>> txn =
            db.manager().begin_exclusive(deadline_after(session_.options_.timeout));
        if (!txn.ok()) {
          if (txn.status().code() == StatusCode::kBusyTimeout) db.manager().metrics().add(Counter::kBusyTimeouts);
          return txn.status();
        }
        session_.txn_ = std::move(txn).value();
      }
      state_ = State::kDone;
      return false;
    }
    case sql::StatementKind::kCommit: {
      if (!session_.txn_) return kNoCommit;
      const Status committed = session_.commit();
      state_ = State::kDone;
      if (!committed.ok()) return committed;
      return false;
    }
    case sql::StatementKind::kRollback:
      if (!session_.txn_) return kNoRollback;
      session_.rollback();
      state_ = State::kDone;
      return false;
    case sql::StatementKind::kSelect: {
      Transaction* txn = session_.txn_.get();
      if (txn == nullptr) {
        own_ = db.manager().begin();
        txn = own_.get();
      }
      const Status bound = bind_in(*txn);
      if (!bound.ok()) {
        end_rows();
        return bound;
      }
      exec::Context c;
      c.db = &db;
      c.txn = txn;
      c.statement = &st;
      c.bound = &*bound_;
      c.resolved = &resolved_;
      c.parameters = &parameters_;
      c.interrupted = &session_.interrupted_;
      c.max_value_size = session_.options_.max_value_size;
      c.max_result_buffer = session_.options_.max_result_buffer;
      Result<std::unique_ptr<exec::Query>> query = exec::run_select(c);
      if (!query.ok()) {
        end_rows();
        return query.status();
      }
      query_ = std::move(query).value();
      reading_ = txn;
      state_ = State::kRows;
      return next_row();
    }
    default:
      break;
  }
  // INSERT, UPDATE, DELETE, CREATE TABLE, DROP TABLE.
  if (session_.options_.read_only) return kReadOnlyConnection;  // it never changed anything to count
  if (session_.txn_) {
    exec::WriteResult result;
    const Status status = run_in(*session_.txn_, &result);
    if (writes(st.kind)) session_.count(result);  // a failed write counts 0 changes
    if (!status.ok()) {
      // An interrupted write rolls the transaction back (sqlite3VdbeHalt).
      if (status.code() == StatusCode::kInterrupted) db.manager().metrics().add(Counter::kInterrupts);
      if (status.code() == StatusCode::kInterrupted && writes(st.kind)) session_.rollback();
      if (status.code() == StatusCode::kBusyTimeout) db.manager().metrics().add(Counter::kBusyTimeouts);
      return status;
    }
    state_ = State::kDone;
    return false;
  }
  const Status status = run_autocommit();
  if (!status.ok()) return status;
  state_ = State::kDone;
  return false;
}

Status Statement::run_in(Transaction& txn, exec::WriteResult* result) {
  const sql::Statement& st = parsed_.statement;
  Database& db = session_.db_;
  // The schema changed when the DDL wrote to the catalog, as SQLite's
  // DBFLAG_SchemaChange (OP_SetCookie): not for IF [NOT] EXISTS that finds
  // nothing to do, nor for DDL that fails.
  const auto note_schema_change = [&](const Status& done) {
    if (!done.ok()) return done;
    const Result<catalog::Catalog*> catalog = db.catalog();
    if (catalog.ok() && txn.wrote(catalog.value()->table())) session_.schema_changed_ = true;
    return done;
  };
  if (st.kind == sql::StatementKind::kCreateTable) {
    const Status fits = check_create_limits(db, txn, st.create_table, text_, session_.options_);
    if (!fits.ok()) return fits;
    return note_schema_change(db.create_table(txn, st.create_table, text_));
  }
  if (st.kind == sql::StatementKind::kDropTable) {
    return note_schema_change(db.drop_table(txn, st.drop_table.table.name, st.drop_table.if_exists));
  }
  const Status bound = bind_in(txn);
  if (!bound.ok()) return bound;
  exec::Context c;
  c.db = &db;
  c.txn = &txn;
  c.statement = &st;
  c.bound = &*bound_;
  c.resolved = &resolved_;
  c.parameters = &parameters_;
  c.interrupted = &session_.interrupted_;
  c.max_value_size = session_.options_.max_value_size;
  c.max_result_buffer = session_.options_.max_result_buffer;
  c.nondeterministic = result != nullptr ? &result->nondeterministic : nullptr;
  return exec::run_write(c, result);
}

// ADR-0001's autocommit: run and commit; after a CONFLICT, wait until the
// commit it conflicted with is visible, pause, and run again (a new
// transaction and snapshot), within the timeout.
Status Statement::run_autocommit() {
  TransactionManager& manager = session_.db_.manager();
  const SessionOptions& options = session_.options_;
  const bool dml = writes(parsed_.statement.kind);
  const auto deadline = deadline_after(options.timeout);
  std::chrono::microseconds pause = options.backoff;
  bool exclusive_tried = false;
  // A statement that fails changes nothing; only an attempt of its own (not
  // one discarded for a retry) sets last_insert_rowid (sqlite3VdbeHalt).
  const auto failed = [&](const Status& status, const exec::WriteResult* attempt) {
    if (dml) {
      exec::WriteResult counted = attempt != nullptr ? *attempt : exec::WriteResult();
      counted.changes = 0;
      session_.count(counted);
    }
    if (status.code() == StatusCode::kInterrupted) manager.metrics().add(Counter::kInterrupts);
    if (status.code() == StatusCode::kBusyTimeout) manager.metrics().add(Counter::kBusyTimeouts);
    return status;
  };
  for (int attempt = 1;; ++attempt) {
    std::unique_ptr<Transaction> txn = manager.begin();
    txn->set_wait_deadline(deadline);
    exec::WriteResult result;
    Status status = run_in(*txn, &result);
    if (!status.ok()) {
      manager.rollback(*txn);
      session_.record(*txn);
      return failed(status, &result);
    }
    status = manager.commit(*txn);
    if (txn->active()) manager.rollback(*txn);  // timed out waiting for the exclusive writer
    session_.record(*txn);
    if (status.ok()) {
      session_.db_.after_commit();
      if (dml) session_.count(result);  // the attempt that committed
      return status;
    }
    if (status.code() != StatusCode::kConflict) return failed(status, &result);
    // A function that may give another result on a retry ran (no
    // SQLITE_DETERMINISTIC): the conflict goes to the caller (ADR-0008).
    if (result.nondeterministic) return failed(status, &result);
    if (attempt > options.max_autocommit_retries) {
      // DDL that keeps conflicting runs once more as an exclusive
      // transaction, which cannot conflict (ADR-0008 "DDL starvation").
      if (!dml && !exclusive_tried) {
        exclusive_tried = true;
        Result<std::unique_ptr<Transaction>> exclusive = manager.begin_exclusive(deadline);
        if (!exclusive.ok()) return failed(exclusive.status(), nullptr);
        exclusive.value()->set_wait_deadline(deadline);
        status = run_in(*exclusive.value(), &result);
        if (!status.ok()) {
          manager.rollback(*exclusive.value());
          session_.record(*exclusive.value());
          return failed(status, &result);
        }
        status = manager.commit(*exclusive.value());
        session_.record(*exclusive.value());
        if (status.ok()) session_.db_.after_commit();
        if (status.ok()) manager.metrics().add(Counter::kAutocommitRetries);
        return status.ok() ? status : failed(status, &result);
      }
      return failed(status, nullptr);
    }
    const Result<bool> visible = manager.wait_published(txn->conflict_timestamp(), deadline);
    if (!visible.ok()) return failed(visible.status(), nullptr);
    if ((!visible.value() && !manager.snapshots().wait_visible(txn->conflict_timestamp(), deadline)) ||
        deadline - std::chrono::steady_clock::now() <= pause) {
      return failed(kTimedOut, nullptr);
    }
    std::this_thread::sleep_for(pause);
    pause = std::min(pause * 2, options.max_backoff);
    if (session_.is_interrupted()) return failed(kInterrupted, nullptr);
    manager.metrics().add(Counter::kAutocommitRetries);
  }
}

Result<bool> Statement::next_row() {
  Result<bool> found = query_->next(&row_);
  if (!found.ok()) {
    const Status status = found.status();
    end_rows();
    state_ = State::kDone;  // halted
    if (status.code() == StatusCode::kInterrupted) session_.db_.manager().metrics().add(Counter::kInterrupts);
    return status;
  }
  if (found.value()) return true;
  end_rows();
  state_ = State::kDone;
  return false;
}

// A SELECT's end: its query goes, and an autocommit SELECT's transaction ends.
void Statement::end_rows() {
  query_.reset();
  row_.clear();
  reading_ = nullptr;
  if (!own_) return;
  (void)session_.db_.manager().commit(*own_);  // it read only: nothing to validate, nothing to take back
  session_.record(*own_);
  own_.reset();
}

}  // namespace api
}  // namespace sqlio
