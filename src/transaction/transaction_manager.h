#ifndef SQLITE_MT_TRANSACTION_TRANSACTION_MANAGER_H
#define SQLITE_MT_TRANSACTION_TRANSACTION_MANAGER_H

#include "core/status.h"
#include "storage/staged_writes.h"
#include "storage/timestamp.h"
#include "storage/versioned_table.h"
#include "transaction/snapshot_registry.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sqlite_mt {

class TransactionManager;

// One transaction (ADR-0001 "Execution"). It reads from its snapshot,
// records what it read, and stages writes privately; nothing shared changes
// until TransactionManager::commit. Used by one thread at a time; using it
// after commit or rollback aborts (a programming error).
class Transaction {
 public:
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  Timestamp snapshot() const noexcept { return snapshot_.timestamp(); }
  bool active() const noexcept { return state_ == State::kActive; }

  // Reads `key` at the snapshot, or from this transaction's own writes
  // (FR-TX-07). Reads of shared state are recorded for commit validation.
  Lookup get(VersionedTable& table, std::string_view key);

  void put(VersionedTable& table, std::string key, std::string value);
  void erase(VersionedTable& table, std::string key);

 private:
  friend class TransactionManager;
  enum class State { kActive, kCommitted, kAborted };

  // (table, key, observed result) for commit step 1.
  struct ReadEntry {
    VersionedTable* table;
    std::string key;
    bool found;     // live version seen
    Timestamp cts;  // its CTS; for "not found" only informative
  };

  explicit Transaction(Snapshot snapshot) : snapshot_(std::move(snapshot)) {}
  bool has_writes() const;
  void check_active() const;

  Snapshot snapshot_;
  State state_ = State::kActive;
  std::vector<ReadEntry> reads_;
  std::map<VersionedTable*, StagedWrites> writes_;
};

// Begins and commits transactions (roadmap M2-3, ADR-0001). Thread-safe.
//
// commit() validates and installs inside one commit critical section:
//   1. every recorded read is still current: a live version seen must still
//      be the newest accepted version (same CTS); a key seen as absent must
//      still have no live version ("still absent", a tombstone is fine);
//   3. no written key has a version newer than the snapshot (first
//      committer wins);
//   5. the commit gets CTS = ++commit counter, its writes are installed in
//      every table with that CTS, and visible_ts advances to it.
// A failed check rolls the transaction back and returns kConflict. Range
// scans (step 2) arrive with M2-4, constraints with M2-5.
//
// commit() returns success only once the commit is visible to new
// snapshots, so the caller's next transaction sees it. Read-only
// transactions commit without validation and take no CTS: they are
// serialized at their snapshot.
//
// Lock order: commit mutex, then each table's latch (taken inside the table's
// own calls, one table at a time). Nothing in the critical section waits for
// I/O (M2 is in memory).
class TransactionManager {
 public:
  TransactionManager() = default;
  TransactionManager(const TransactionManager&) = delete;
  TransactionManager& operator=(const TransactionManager&) = delete;

  std::unique_ptr<Transaction> begin();
  Status commit(Transaction& txn);
  void rollback(Transaction& txn);

  Timestamp visible_ts() const { return snapshots_.visible_ts(); }
  SnapshotRegistry& snapshots() { return snapshots_; }

 private:
  void finish(Transaction& txn, Transaction::State state);

  SnapshotRegistry snapshots_;
  std::mutex commit_mutex_;
  Timestamp commit_counter_ = kNoTimestamp;  // guarded by commit_mutex_
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_TRANSACTION_MANAGER_H
