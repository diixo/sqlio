#ifndef SQLIO_EXEC_EXECUTOR_H
#define SQLIO_EXEC_EXECUTOR_H

// The executor of the M4 SQL subset (roadmap M4-7; docs/sql/spec.md §2.3 to
// §2.6, §5; ADR-0003): runs a bound statement in a transaction, one row at
// a time, every read through the transaction (validated at commit,
// ADR-0001).
//
// - SELECT: the rows of the planner's access path (exec/planner) that pass
//   WHERE, sorted by ORDER BY (collations, DESC, NULLS FIRST/LAST; ties in
//   rowid order), then OFFSET and LIMIT, which must be integers after
//   NUMERIC affinity (else MISMATCH; a negative LIMIT means none, a
//   negative OFFSET 0). Without ORDER BY or with an order the rowid scan
//   supplies in either direction, rows stream, and a LIMIT stops the
//   reading, so only what was read is validated. sqlite_schema is read
//   from the catalog as the transaction sees it (its rowids are not kept:
//   UNSUPPORTED).
// - INSERT: values converted by their column's affinity; the rowid's value
//   NULL for a new rowid, else an integer (a lossless conversion, else
//   MISMATCH); an existing rowid is CONSTRAINT (kPrimaryKeyConflict or
//   kRowidConflict). INSERT ... SELECT reads all its rows first.
// - UPDATE: the matching rowids first, then each row in ascending order,
//   read again, its SET values computed from the row as it was; a new
//   rowid moves the row (an integer, else MISMATCH; CONSTRAINT if taken by
//   another row).
// - DELETE: the matching rowids first, then each row.
// A statement that fails takes back its own writes and only them
// (Transaction::rollback_statement); the transaction stays active.
// Between rows the interrupt flag is checked (INTERRUPTED).
// Text must be UTF-8: a UTF-16 database is UNSUPPORTED here.

#include "core/result.h"
#include "core/status.h"
#include "exec/evaluator.h"
#include "sql/ast.h"
#include "sql/binder.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace sqlio {
namespace exec {

// The messages of a taken rowid (SQLITE_CONSTRAINT_PRIMARYKEY and
// SQLITE_CONSTRAINT_ROWID, sqlite3RowidConstraint).
inline constexpr Status kPrimaryKeyConflict(StatusCode::kConstraint, StatusDetail::kPrimaryKey, "UNIQUE constraint failed: INTEGER PRIMARY KEY");
inline constexpr Status kRowidConflict(StatusCode::kConstraint, StatusDetail::kRowid, "UNIQUE constraint failed: rowid");

// What a statement works with. The statement, its binding and the
// parameters must outlive the run (and a Query).
struct Context {
  Database* db = nullptr;
  Transaction* txn = nullptr;
  const sql::Statement* statement = nullptr;
  const sql::BoundStatement* bound = nullptr;
  const std::vector<Value>* parameters = nullptr;  // ?1, ?2, ...; nullptr for none
  const std::atomic<bool>* interrupted = nullptr;   // checked between rows
  // SQLITE_LIMIT_LENGTH: every TEXT or BLOB value and every row record
  // written (OP_MakeRecord) at most this long, else kValueTooBig.
  std::uint64_t max_value_size = ~std::uint64_t{0};
  // Limits::max_result_buffer (NFR-SEC-02), never below max_value_size:
  // each buffer a statement keeps for an ORDER BY sort or INSERT ... SELECT
  // from the same table (value bytes plus 16 per value), or for the rowids
  // of an UPDATE or DELETE (8 each). More is kResultBufferFull.
  std::uint64_t max_result_buffer = ~std::uint64_t{0};
  // The tables the statement's binding resolved in this transaction (by
  // their stored names), so that they are not looked up again (M4.5-13);
  // a table not among them is resolved here.
  const std::vector<ResolvedTable>* resolved = nullptr;
  // Set to true when a registered function without SQLITE_DETERMINISTIC
  // runs (Evaluator::set_nondeterministic_flag); null: not tracked.
  bool* nondeterministic = nullptr;
};

// More buffered than Context::max_result_buffer (SQLITE_ERROR).
inline constexpr Status kResultBufferFull(StatusCode::kLimitExceeded, "result buffer limit exceeded");

// A running SELECT. It may outlive its transaction once that commits (a
// session's SELECT reading on after COMMIT, M4-8): all its reads through
// the transaction itself happen in run_select and its first next() (the
// plan's point read; ORDER BY reads every row in run_select), and the
// range scans after that go through a cursor, which detaches from the
// transaction at commit (ADR-0001). Keep it so.
class Query {
 public:
  virtual ~Query() = default;
  // The next row into `row`: true, or false once there are no more.
  virtual Result<bool> next(std::vector<Value>* row) = 0;
};

Result<std::unique_ptr<Query>> run_select(const Context& context);

struct WriteResult {
  std::int64_t changes = 0;   // rows inserted, updated or deleted
  std::int64_t last_rowid = 0;  // the rowid of the last row an INSERT inserted
  bool inserted = false;        // whether last_rowid is set
  // A registered function without SQLITE_DETERMINISTIC ran: an autocommit
  // statement is not retried after a conflict (ADR-0001, ADR-0008).
  bool nondeterministic = false;
};

// INSERT, UPDATE or DELETE, to its end. `*result` counts what it did;
// after a failure its changes are 0 (all taken back) while last_rowid
// still names the last row it inserted, as SQLite's last_insert_rowid does.
Status run_write(const Context& context, WriteResult* result);

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_EXECUTOR_H
