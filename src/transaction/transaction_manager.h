#ifndef SQLITE_MT_TRANSACTION_TRANSACTION_MANAGER_H
#define SQLITE_MT_TRANSACTION_TRANSACTION_MANAGER_H

#include "core/result.h"
#include "core/status.h"
#include "storage/staged_writes.h"
#include "storage/timestamp.h"
#include "storage/versioned_table.h"
#include "transaction/snapshot_registry.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sqlite_mt {

class TransactionManager;

// One transaction (ADR-0001 "Execution"). It reads from its snapshot,
// records what it read, and stages writes privately; nothing shared changes
// until TransactionManager::commit. Used by one thread at a time; reading or
// writing after commit or rollback aborts (a programming error).
//
// Lifetimes: a transaction must not outlive its TransactionManager, and
// every table it touched must outlive the transaction (it keeps pointers to
// them). It must be committed or rolled back by the manager that began it.
class Transaction {
 public:
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  Timestamp snapshot() const noexcept { return snapshot_.timestamp(); }
  bool active() const noexcept { return state_ == State::kActive; }
  // The snapshot was expired by a long-reader limit (ADR-0001): reads fail
  // with kSnapshotTooOld, and so does commit if the transaction wrote.
  bool expired() const noexcept { return snapshot_.expired(); }
  // The commit timestamp of a committed read-write transaction (its place
  // in the serial order); kNoTimestamp before commit, after an abort, and
  // for a read-only transaction.
  Timestamp commit_timestamp() const noexcept { return commit_ts_; }

  // Where a committed transaction sits in the serial order: right after
  // the commit with this timestamp (its CTS for a read-write transaction,
  // which it follows as itself). A read-only transaction is serialized at
  // its snapshot, unless it observed a key committed after its snapshot (a
  // failed insert): then commit validates its reads and it is serialized at
  // the commit point. kNoTimestamp unless committed.
  Timestamp serialization_timestamp() const noexcept { return serialized_at_; }

  // Reads `key` at the snapshot, or from this transaction's own writes
  // (FR-TX-07). Reads of shared state are recorded for commit validation.
  // kSnapshotTooOld once the snapshot has expired (the transaction stays
  // active; it can only roll back usefully).
  Result<Lookup> get(VersionedTable& table, std::string_view key);

  // put() writes whether or not the key exists (an upsert).
  void put(VersionedTable& table, std::string key, std::string value);
  void erase(VersionedTable& table, std::string key);

  // Inserts a new key (ADR-0001 "Insert uniqueness at the statement"). If
  // the key is live in this transaction's view or in the newest accepted
  // state, the statement fails at once with kConstraint and the transaction
  // stays active; the existence it observed is recorded as a read, so a
  // later change to it fails commit. Otherwise the absence is recorded for
  // commit validation; if another transaction commits the key first, commit
  // can report kConstraint (see TransactionManager for when). Re-inserting
  // a committed row this transaction deleted is a replacement; re-inserting
  // a key that was absent at the snapshot is an insert again.
  // kSnapshotTooOld once the snapshot has expired.
  Status insert(VersionedTable& table, std::string key, std::string value);

  // Inserts with the next implicit row id from the table's counter (keys are
  // encode_rowid(id)); ids already live are skipped. Returns the id.
  Result<std::int64_t> insert_with_new_rowid(VersionedTable& table, std::string value);

  // Inserts with an explicit row id; the counter moves past it.
  Status insert_with_rowid(VersionedTable& table, std::int64_t rowid, std::string value);

  // One batch of a range scan at the snapshot, with this transaction's own
  // writes in the batch's covered part laid over it (FR-TX-07): own inserts
  // and updates appear (with CTS kNoTimestamp), own deletes are hidden. A
  // batch can hold more than `max_rows` rows when own inserts add some.
  // Continue with range.resume_after(batch.resume_key) while batch.more.
  //
  // Each batch records its covered range and the committed (key, CTS) pairs
  // visible in it (tombstones and invisible versions are not recorded: a key
  // that becomes live later shows up as added). The covered range ends at the last key examined (inclusive)
  // if rows remain, or at the range's end, so a scan stopped early (LIMIT)
  // covers only what it looked at. kSnapshotTooOld once the snapshot has
  // expired (checked for every batch).
  Result<VersionedTable::ScanBatch> scan(VersionedTable& table, const KeyRange& range,
                                         std::size_t max_rows);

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

  // A scan batch for commit step 2: the covered range and the committed
  // (key, CTS) pairs that were visible in it.
  struct ScanEntry {
    VersionedTable* table;
    KeyRange covered;
    std::vector<std::pair<std::string, Timestamp>> visited;
  };

  explicit Transaction(Snapshot snapshot) : snapshot_(std::move(snapshot)) {}
  const StagedWrites* own_writes(const VersionedTable* table) const;
  bool has_writes() const;
  void check_active() const;

  Snapshot snapshot_;
  State state_ = State::kActive;
  Timestamp commit_ts_ = kNoTimestamp;
  Timestamp serialized_at_ = kNoTimestamp;
  // Set when the transaction learned something newer than its snapshot
  // (a failed insert on a key committed after it); then even a read-only
  // commit must validate its reads.
  bool observed_beyond_snapshot_ = false;
  std::vector<ReadEntry> reads_;
  std::vector<ScanEntry> scans_;
  std::map<VersionedTable*, StagedWrites> writes_;
  // Keys written by insert() (and not deleted since), per table.
  std::map<VersionedTable*, std::set<std::string, std::less<>>> inserts_;
  bool inserted(const VersionedTable* table, std::string_view key) const;
  Status insert_key(VersionedTable& table, std::string key, std::string value,
                    bool record_existing);
};

// Begins and commits transactions (roadmap M2-3, ADR-0001). Thread-safe.
//
// commit() validates and installs inside one commit critical section:
//   1. every recorded read is still current: a live version seen must still
//      be the newest accepted version (same CTS); a key seen as absent must
//      still have no live version ("still absent", a tombstone is fine);
//   2. every scan batch's covered range, re-scanned at the newest accepted
//      state, gives exactly the recorded (key, CTS) pairs, after removing the
//      keys this transaction wrote from both sides: this catches phantom
//      inserts and deletes and value-only changes of scanned rows;
//   3. no written key has a version newer than the snapshot (first
//      committer wins);
//   5. the commit gets CTS = ++commit counter, its writes are installed in
//      every table with that CTS, and visible_ts advances to it.
// Every check is evaluated (ADR-0001 step 4). If any fails, the transaction
// is rolled back and commit returns kConstraint when every failing check
// concerns a key this transaction inserted and each such key is live now
// (another transaction committed it first, as in Django's get_or_create);
// otherwise kConflict (retry). If memory runs out
// during validation or while preparing the install, the transaction is
// rolled back and kNoMemory returned; once a commit timestamp is assigned
// nothing can fail. Step 2 re-scans every covered range under the commit
// mutex, so its cost grows with the scan sets (ADR-0001 names this as the
// first thing to optimise).
//
// A read-write transaction whose snapshot has expired gets kSnapshotTooOld
// (step 3 needs the versions GC may have reclaimed); read-only ones still
// commit, since their reads either succeeded before expiry or failed.
//
// commit() returns success only once the commit is visible to new
// snapshots, so the caller's next transaction sees it. Read-only
// transactions take no CTS. They commit without validation and are
// serialized at their snapshot, unless they observed a key committed after
// their snapshot (a failed insert): then steps 1 and 2 run in the critical
// section, a stale read gives kConflict, and otherwise they are serialized
// right after the newest accepted commit.
//
// collect_garbage() applies the long-reader limits and reclaims old versions
// (ADR-0001 "Garbage collection", FR-TX-08). Each batch holds the commit
// mutex and one table's exclusive latch for at most `keys_per_batch` keys;
// the mutex is released (and the thread yields) between batches, so a
// commit is not held up for a whole run.
//
// Lock order: commit mutex, then each table's latch (taken inside the table's
// own calls, one table at a time). Nothing in the critical section waits for
// I/O (M2 is in memory).
//
// Long-reader limits; the defaults are "no limit" until M2 measurements set
// them (ADR-0001, D15).
struct GcLimits {
  // A snapshot more than this many commits behind visible_ts is expired.
  Timestamp max_snapshot_lag = kNewestTimestamp;
  // While versions that are not the newest of their key hold more bytes
  // than this, summed over the tables passed in, the oldest snapshot older
  // than visible_ts at the start of the run is expired and its versions
  // reclaimed, one at a time.
  std::size_t max_old_version_bytes = std::numeric_limits<std::size_t>::max();
};

struct GcStats {
  Timestamp horizon = kNoTimestamp;      // of the last pass
  std::size_t registrations_expired = 0;
  std::size_t versions_freed = 0;
  std::size_t bytes_freed = 0;
  std::size_t batches = 0;
  std::size_t old_version_bytes = 0;     // left, summed over the tables
};

class TransactionManager {
 public:
  TransactionManager() = default;
  TransactionManager(const TransactionManager&) = delete;
  TransactionManager& operator=(const TransactionManager&) = delete;

  std::unique_ptr<Transaction> begin();
  Status commit(Transaction& txn);

  // Rolls back an active transaction. Rolling back one that a failed
  // commit already rolled back does nothing, so `if (!commit(t).ok())
  // rollback(t);` is safe; rolling back a committed one aborts.
  void rollback(Transaction& txn);

  Timestamp visible_ts() const { return snapshots_.visible_ts(); }
  SnapshotRegistry& snapshots() { return snapshots_; }

  // One garbage collection run over `tables`: expire snapshots over the
  // lag limit, reclaim at the horizon min(active snapshots, visible_ts),
  // then, while the memory limit is exceeded, expire the oldest snapshot
  // and reclaim again. Safe to call from any thread, also concurrently with
  // commits, readers and itself. May throw std::bad_alloc (nothing is lost:
  // a later run continues).
  GcStats collect_garbage(const std::vector<VersionedTable*>& tables,
                          const GcLimits& limits = GcLimits(),
                          std::size_t keys_per_batch = 256);

 private:
  void finish(Transaction& txn, Transaction::State state);
  Status validate_and_install(Transaction& txn, Timestamp snapshot);
  static bool scan_still_current(const Transaction& txn, const Transaction::ScanEntry& scan);
  void install_and_publish(Transaction& txn) noexcept;
  void collect_pass(const std::vector<VersionedTable*>& tables, std::size_t keys_per_batch,
                    GcStats& stats);

  SnapshotRegistry snapshots_;
  std::mutex commit_mutex_;
  Timestamp commit_counter_ = kNoTimestamp;  // guarded by commit_mutex_
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_TRANSACTION_MANAGER_H
