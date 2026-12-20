#ifndef SQLITE_MT_TRANSACTION_CONNECTION_H
#define SQLITE_MT_TRANSACTION_CONNECTION_H

#include "core/result.h"
#include "core/status.h"
#include "storage/key_range.h"
#include "storage/versioned_table.h"
#include "transaction/transaction_manager.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace sqlite_mt {

// Per-connection settings (architecture §"Connections", D23).
struct ConnectionOptions {
  // Bounds every wait a statement does, including all internal autocommit
  // retries with their backoff and the wait for visible_ts; when it runs
  // out the statement fails with kBusyTimeout. milliseconds::max() means
  // no limit; zero or negative means no waiting at all.
  std::chrono::milliseconds timeout{5000};
  // How often an autocommit statement is retried after a conflict.
  int max_autocommit_retries = 10;
  // Pause before the first retry, doubled before each further one up to
  // max_backoff.
  std::chrono::microseconds backoff{100};
  std::chrono::microseconds max_backoff{10000};
};

// What a statement body works with (roadmap M2-9). Every operation checks
// the connection's interrupt flag first, and a scan checks it for every
// batch, so interrupt() stops a long scan between batches.
class StatementContext {
 public:
  StatementContext(const StatementContext&) = delete;
  StatementContext& operator=(const StatementContext&) = delete;

  Result<Lookup> get(VersionedTable& table, std::string_view key);
  Status put(VersionedTable& table, std::string key, std::string value);
  Status erase(VersionedTable& table, std::string key);
  Status insert(VersionedTable& table, std::string key, std::string value);
  Result<VersionedTable::ScanBatch> scan(VersionedTable& table, const KeyRange& range,
                                         std::size_t max_rows);

  // kInterrupted if interrupt() was called during this statement.
  Status check_interrupt() const;

  // Marks that something reached the caller (a result row, a RETURNING
  // value, a callback ran): an autocommit statement is then never retried,
  // since a retry could repeat that effect (ADR-0001).
  void delivered() noexcept { delivered_ = true; }

  // 1 for the first execution of the statement, 2 for its first retry, ...
  int attempt() const noexcept { return attempt_; }

  // The transaction the statement runs in, for operations not wrapped here
  // (cursors, row ids). The body must not commit or roll it back (the
  // connection does), and operations through it are not checked for
  // interrupts: a loop over a cursor should call check_interrupt() itself.
  Transaction& transaction() noexcept { return txn_; }

 private:
  friend class Connection;
  StatementContext(Transaction& txn, const std::atomic<bool>& interrupted, int attempt) noexcept
      : txn_(txn), interrupted_(interrupted), attempt_(attempt) {}

  Transaction& txn_;
  const std::atomic<bool>& interrupted_;
  int attempt_;
  bool delivered_ = false;
};

// A connection (roadmap M2-9; architecture "Connections", ADR-0001
// "Conflicts in autocommit statements"; FR-TX-01, FR-TX-06).
//
// - It owns at most one transaction. begin() opens an explicit one and
//   commit() or rollback() ends it; without one, execute() runs the
//   statement as autocommit in its own transaction.
// - One thread at a time: a call that enters while another call of the same
//   connection is running returns kMisuse, as do begin() with a transaction
//   open and commit() or rollback() without one. interrupt() is the
//   exception: any thread may call it at any time.
// - interrupt() makes the running statement fail with kInterrupted at its
//   next check; the transaction it ran in is rolled back (an explicit one
//   too). The flag is cleared when a statement starts, so it affects only
//   statements running when it is called.
// - An autocommit statement that fails to commit with kConflict is retried
//   (a new transaction and snapshot) up to max_autocommit_retries times, but
//   only if nothing reached the caller (StatementContext::delivered).
//   Before each retry it waits until visible_ts covers the commit it
//   conflicted with (Transaction::conflict_timestamp), then backs off. The
//   waits count against `timeout`; when it runs out the statement fails
//   with kBusyTimeout (so with a zero timeout a retryable conflict gives
//   kBusyTimeout, per D23). Explicit transactions are never retried. Other
//   failures (kConstraint, kSnapshotTooOld, ...) are returned at once. A
//   body that swallows kInterrupted and returns success commits normally.
//
// The connection must not outlive its TransactionManager or the tables its
// statements use.
class Connection {
 public:
  using Body = std::function<Status(StatementContext&)>;

  explicit Connection(TransactionManager& manager,
                      ConnectionOptions options = ConnectionOptions());
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  ~Connection();  // rolls back an open transaction

  Status begin();
  Status commit();
  Status rollback();
  // Only meaningful on the thread using the connection.
  bool in_transaction() const noexcept { return txn_ != nullptr; }

  // Runs one statement: `body` in the open transaction, or as autocommit.
  // Returns the body's error, or for autocommit the commit's outcome. An
  // exception thrown by `body` propagates; an autocommit transaction is
  // then rolled back, an explicit one stays open.
  Status execute(const Body& body);

  // Thread-safe; see the class comment.
  void interrupt() noexcept { interrupted_.store(true, std::memory_order_release); }

 private:
  class Entry;
  Status execute_autocommit(const Body& body);
  // Ends a statement that failed: kInterrupted also rolls back `txn`.
  void after_failure(const Status& status);
  void count_timeout(const Status& status);

  TransactionManager& manager_;
  const ConnectionOptions options_;
  std::atomic<bool> in_use_{false};
  std::atomic<bool> interrupted_{false};
  std::unique_ptr<Transaction> txn_;  // the explicit transaction, if any
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_CONNECTION_H
