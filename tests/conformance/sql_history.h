#ifndef SQLITE_MT_TESTS_CONFORMANCE_SQL_HISTORY_H
#define SQLITE_MT_TESTS_CONFORMANCE_SQL_HISTORY_H

// SQL histories (ADR-0009 layer 4, roadmap M4-12; FR-TX-01, FR-TX-03 to
// FR-TX-05): N connections run generated transactions on one sqlite-mt
// database at once, and the history they made is checked against the
// pinned SQLite run serially in sqlite-mt's commit order. This is the
// history checker of M2-7 (tests/support/history.h) lifted from table
// operations to SQL.
//
// The workload (the same text for a seed on every platform): the tables
// of SqlGenerator::schema(), then per connection a list of transactions,
// each either one autocommit statement or BEGIN (DEFERRED, IMMEDIATE or
// EXCLUSIVE now and then), one to five statements and COMMIT (or, now and
// then, ROLLBACK), from SqlGenerator::dml(), with now and then the DDL of
// SqlGenerator::ddl() (DROP and CREATE of a workload table, or CREATE IF
// NOT EXISTS) in an explicit transaction. The generator's small key range
// makes the transactions conflict.
//
// The check, after all connections have finished (each session tells
// where its transactions sit in the serial order: api::TransactionRecord):
// - committed read-write transactions run on SQLite in commit-timestamp
//   order, each on the state after the commits before it, and every
//   statement's outcome must equal sqlite-mt's (rows, result code,
//   changes, column names; SqlDifferential's comparison);
// - committed read-only transactions run on the state after the commit
//   they are serialized at, with the same comparison;
// - transactions that rolled back or failed to commit, and autocommit
//   statements that failed, run on the state at their snapshot (FR-TX-03)
//   and are compared, up to a statement that failed with CONSTRAINT or
//   BUSY where SQLite did not: a failed insert is judged on the newest
//   state, not the snapshot (ADR-0001), and a conflict has no snapshot
//   explanation; an autocommit statement that failed so is not compared;
// - the commit timestamps of the workload's read-write commits are exactly
//   base+1 .. base+m, and the final schema and every table's final rows
//   equal SQLite's.
//
// Not compared, by design (spec §9): total_changes() (it counts one
// connection), and rowids the engines allocate (the generator gives them).

#include <cstdint>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace conformance {

struct HistoryOptions {
  std::uint64_t seed = 1;
  int connections = 4;
  int transactions = 15;  // per connection
  bool trace = false;     // print every transaction, in the serial order, when a difference is found
};

struct HistoryReport {
  int committed_writes = 0;   // read-write transactions committed
  int committed_reads = 0;    // read-only transactions committed
  int failed_commits = 0;     // an explicit COMMIT failed: CONFLICT, CONSTRAINT, BUSY
  int failed_statements = 0;  // an autocommit statement failed (an error, or its retries ran out)
  int rolled_back = 0;        // ROLLBACK, or ended by a failed statement
  int statements = 0;         // statements compared with SQLite
  int ddl = 0;                // DDL statements in committed transactions
  int exclusive = 0;          // committed BEGIN IMMEDIATE or EXCLUSIVE transactions
  int begin_timeouts = 0;     // BEGIN IMMEDIATE/EXCLUSIVE timed out on the writer token (the plan ran nothing)
  std::vector<std::string> differences;  // empty: the history is serializable as SQLite sees it

  bool ok() const { return differences.empty(); }
};

// Runs one history and checks it.
HistoryReport run_history(const HistoryOptions& options);

}  // namespace conformance
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_CONFORMANCE_SQL_HISTORY_H
