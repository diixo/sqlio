#include "transaction/transaction_manager.h"

#include "core/check.h"
#include "core/test_points.h"

#include <atomic>
#include <new>
#include <optional>
#include <thread>
#include <utility>

namespace sqlite_mt {
namespace {

constexpr Status kConflict(StatusCode::kConflict,
                           "serialization conflict; transaction rolled back");
constexpr Status kNoMemory(StatusCode::kNoMemory,
                           "out of memory while committing; transaction rolled back");
constexpr Status kKeyExists(StatusCode::kConstraint, "unique constraint violated: key already exists");
constexpr Status kSnapshotTooOld(StatusCode::kSnapshotTooOld,
                                 "snapshot expired by the long-reader limit");
constexpr Status kExpiredCommit(StatusCode::kSnapshotTooOld,
                                "snapshot expired by the long-reader limit; "
                                "transaction rolled back");
constexpr Status kLostInsertRace(StatusCode::kConstraint,
                                 "unique constraint violated: key inserted concurrently; "
                                 "transaction rolled back");

}  // namespace

// --- Transaction ------------------------------------------------------------

void Transaction::check_active() const {
  SQLITE_MT_CHECK(state_ == State::kActive, "transaction is not active");
}

bool Transaction::has_writes() const {
  for (const auto& entry : writes_) {
    if (!entry.second.empty()) return true;
  }
  return false;
}

Result<Lookup> Transaction::get(VersionedTable& table, std::string_view key) {
  check_active();
  const std::atomic<bool>* expired = snapshot_.expiry_flag();
  const auto staged = writes_.find(&table);
  Lookup lookup = staged == writes_.end() ? table.get(key, snapshot(), expired)
                                          : table.get(key, snapshot(), staged->second, expired);
  if (lookup.expired) return kSnapshotTooOld;
  if (!lookup.from_own_writes) {
    reads_.push_back(ReadEntry{&table, std::string(key), lookup.found, lookup.cts});
  }
  return lookup;
}

const StagedWrites* Transaction::own_writes(const VersionedTable* table) const {
  const auto it = writes_.find(const_cast<VersionedTable*>(table));
  return it == writes_.end() ? nullptr : &it->second;
}

Result<VersionedTable::ScanBatch> Transaction::scan(VersionedTable& table, const KeyRange& range,
                                                    std::size_t max_rows) {
  check_active();
  VersionedTable::ScanBatch committed =
      table.scan(range, snapshot(), max_rows, snapshot_.expiry_flag());
  if (committed.expired) return kSnapshotTooOld;

  // The part of the range this batch covered: up to the last key examined
  // (inclusive, encoded as the exclusive bound key + '\0') if rows remain.
  KeyRange covered = range;
  if (committed.more) covered.end = committed.resume_key + std::string(1, '\0');

  ScanEntry entry{&table, covered, {}};
  entry.visited.reserve(committed.rows.size());
  for (const auto& row : committed.rows) entry.visited.emplace_back(row.key, row.cts);

  // Lay own writes in the covered part over the committed rows (both sorted).
  std::vector<VersionedTable::Row> merged;
  const StagedWrites* own = own_writes(&table);
  auto c = committed.rows.begin();
  StagedWrites::Map::const_iterator o, o_end;
  if (own != nullptr) {
    const StagedWrites::Map& writes = own->entries();
    o = !covered.start.has_value() ? writes.begin()
        : covered.start_inclusive  ? writes.lower_bound(*covered.start)
                                   : writes.upper_bound(*covered.start);
    o_end = covered.end.has_value() ? writes.lower_bound(*covered.end) : writes.end();
  }
  const bool has_own = own != nullptr;
  while (c != committed.rows.end() || (has_own && o != o_end)) {
    const bool take_committed =
        !has_own || o == o_end || (c != committed.rows.end() && c->key < o->first);
    if (take_committed) {
      merged.push_back(*c++);
      continue;
    }
    if (c != committed.rows.end() && c->key == o->first) ++c;  // overridden by own write
    if (o->second.has_value()) merged.push_back(VersionedTable::Row{o->first, *o->second, kNoTimestamp});
    ++o;
  }

  scans_.push_back(std::move(entry));
  committed.rows = std::move(merged);
  return committed;
}

void Transaction::put(VersionedTable& table, std::string key, std::string value) {
  check_active();
  writes_[&table].put(std::move(key), std::move(value));
  // No lock is held here: concurrent writers may all stand at this point.
  SQLITE_MT_TEST_POINT("transaction.transaction.put.staged");
}

void Transaction::erase(VersionedTable& table, std::string key) {
  check_active();
  // Find the insert flag first, clear it only once the (allocating) erase
  // is staged, so a failed statement changes nothing.
  std::set<std::string, std::less<>>* inserted_keys = nullptr;
  std::set<std::string, std::less<>>::iterator flag;
  const auto inserts = inserts_.find(&table);
  if (inserts != inserts_.end()) {
    flag = inserts->second.find(key);
    if (flag != inserts->second.end()) inserted_keys = &inserts->second;
  }
  writes_[&table].erase(std::move(key));
  if (inserted_keys != nullptr) inserted_keys->erase(flag);
}

bool Transaction::inserted(const VersionedTable* table, std::string_view key) const {
  const auto it = inserts_.find(const_cast<VersionedTable*>(table));
  return it != inserts_.end() && it->second.find(key) != it->second.end();
}

Status Transaction::insert(VersionedTable& table, std::string key, std::string value) {
  check_active();
  return insert_key(table, std::move(key), std::move(value), /*record_existing=*/true);
}

Status Transaction::insert_key(VersionedTable& table, std::string key, std::string value,
                               bool record_existing) {
  const StagedWrites* own = own_writes(&table);
  const std::optional<std::string>* staged = own == nullptr ? nullptr : own->find(key);
  if (staged != nullptr && staged->has_value()) return kKeyExists;  // our own live row

  const Lookup at_snapshot = table.get(key, snapshot(), snapshot_.expiry_flag());
  if (at_snapshot.expired) return kSnapshotTooOld;
  if (at_snapshot.found) {
    if (staged != nullptr) {  // we deleted a committed row: a replacement
      put(table, std::move(key), std::move(value));
      return Status::Ok();
    }
    // The caller learns that the key exists: that is a read, validated at
    // commit like any other (otherwise write skew through a failed insert).
    if (record_existing) reads_.push_back(ReadEntry{&table, std::move(key), true, at_snapshot.cts});
    return kKeyExists;
  }
  // Absent at the snapshot (also behind our own staged delete): this is an
  // insert. Committed after our snapshot: fail now rather than at commit.
  const VersionInfo newest = table.newest_accepted(key);
  if (newest.state == VersionState::kLive) {
    if (record_existing) {
      reads_.push_back(ReadEntry{&table, std::move(key), true, newest.cts});
      observed_beyond_snapshot_ = true;
    }
    return kKeyExists;
  }

  // Bookkeeping with the strong guarantee: undo on std::bad_alloc.
  reads_.push_back(ReadEntry{&table, key, false, at_snapshot.cts});  // absent-key read
  try {
    std::set<std::string, std::less<>>& inserted_keys = inserts_[&table];
    const bool added = inserted_keys.insert(key).second;
    try {
      writes_[&table].put(key, std::move(value));
    } catch (...) {
      if (added) inserted_keys.erase(key);
      throw;
    }
  } catch (...) {
    reads_.pop_back();
    throw;
  }
  return Status::Ok();
}

Result<std::int64_t> Transaction::insert_with_new_rowid(VersionedTable& table, std::string value) {
  check_active();
  for (;;) {
    const Result<std::int64_t> rowid = table.rowids().allocate();
    if (!rowid.ok()) return rowid.status();
    // A skipped id was never shown to the caller: no read to record.
    const Status status = insert_key(table, encode_rowid(rowid.value()), value,
                                     /*record_existing=*/false);
    if (status.ok()) return rowid.value();
    if (status.code() != StatusCode::kConstraint) return status;
    // The id is already live (written with an explicit id or a raw key):
    // skip it and take the next one.
  }
}

Status Transaction::insert_with_rowid(VersionedTable& table, std::int64_t rowid,
                                      std::string value) {
  check_active();
  table.rowids().advance_past(rowid);  // before the check, so implicit ids move on
  return insert(table, encode_rowid(rowid), std::move(value));
}

// --- TransactionManager -------------------------------------------------------

std::unique_ptr<Transaction> TransactionManager::begin() {
  // The snapshot is visible_ts, taken and registered atomically.
  return std::unique_ptr<Transaction>(new Transaction(snapshots_.take()));
}

void TransactionManager::finish(Transaction& txn, Transaction::State state) {
  txn.state_ = state;
  txn.reads_.clear();
  txn.scans_.clear();
  txn.writes_.clear();
  txn.inserts_.clear();
  txn.snapshot_.release();
}

void TransactionManager::rollback(Transaction& txn) {
  if (txn.state_ == Transaction::State::kAborted) return;  // e.g. after a failed commit
  SQLITE_MT_CHECK(txn.state_ == Transaction::State::kActive, "rollback after commit");
  finish(txn, Transaction::State::kAborted);
}

Status TransactionManager::commit(Transaction& txn) {
  txn.check_active();
  if (!txn.has_writes() && !txn.observed_beyond_snapshot_) {
    txn.serialized_at_ = txn.snapshot();
    finish(txn, Transaction::State::kCommitted);  // serialized at its snapshot
    SQLITE_MT_TEST_POINT("transaction.transaction_manager.commit.finished");
    return Status::Ok();
  }

  const Timestamp snapshot = txn.snapshot();
  Status outcome = Status::Ok();
  {
    std::lock_guard<std::mutex> guard(commit_mutex_);
    // Validation and preparation allocate; running out of memory there is
    // harmless (nothing is installed yet). install_and_publish cannot throw.
    try {
      outcome = validate_and_install(txn, snapshot);
    } catch (const std::bad_alloc&) {
      outcome = kNoMemory;
    }
  }
  // Freeing the read and write sets happens outside the critical section.
  finish(txn, outcome.ok() ? Transaction::State::kCommitted : Transaction::State::kAborted);
  SQLITE_MT_TEST_POINT("transaction.transaction_manager.commit.finished");  // published if ok
  return outcome;
}

// Called with commit_mutex_ held.
Status TransactionManager::validate_and_install(Transaction& txn, Timestamp snapshot) {
  // GC reclaims only under the commit mutex, so if the snapshot has not
  // expired by now, everything step 3 compares with is still there.
  if (txn.has_writes() && txn.snapshot_.expired()) return kExpiredCommit;

  // Every check is evaluated (ADR-0001 step 4) so that the outcome can be
  // classified: failures about keys this transaction inserted are collected
  // separately from all other failures.
  bool other_failure = false;
  std::vector<std::pair<const VersionedTable*, const std::string*>> insert_failures;
  auto record_failure = [&](const VersionedTable* table, const std::string& key) {
    if (txn.inserted(table, key)) {
      insert_failures.emplace_back(table, &key);
    } else {
      other_failure = true;
    }
  };

  // Step 1: every read of shared state is still current.
  for (const Transaction::ReadEntry& read : txn.reads_) {
    const VersionInfo newest = read.table->newest_accepted(read.key);
    const bool still_current = read.found
                                   ? newest.state == VersionState::kLive && newest.cts == read.cts
                                   : newest.state != VersionState::kLive;
    if (!still_current) record_failure(read.table, read.key);
  }

  // Step 2: every scanned range still holds exactly what the scan saw.
  for (const Transaction::ScanEntry& scan : txn.scans_) {
    if (!scan_still_current(txn, scan)) other_failure = true;
  }

  // Step 3: no written key changed after the snapshot (for inserted keys,
  // this also catches another transaction inserting the same key).
  for (const auto& table_writes : txn.writes_) {
    for (const auto& write : table_writes.second) {
      if (table_writes.first->newest_accepted(write.first).cts > snapshot) {
        record_failure(table_writes.first, write.first);
      }
    }
  }

  // Step 4: classify. CONSTRAINT only if every failure is about a key this
  // transaction inserted and each such key is live now.
  if (other_failure) return kConflict;
  if (!insert_failures.empty()) {
    for (const auto& failure : insert_failures) {
      if (failure.first->newest_accepted(*failure.second).state != VersionState::kLive) {
        return kConflict;  // e.g. inserted and deleted again concurrently
      }
    }
    return kLostInsertRace;
  }

  // A read-only transaction that observed newer state: its reads are
  // current now, so it is serialized here, without a commit timestamp.
  if (!txn.has_writes()) {
    txn.serialized_at_ = commit_counter_;
    return Status::Ok();
  }

  // Allocate everything the install needs while failing is still harmless
  // (std::bad_alloc is turned into kNoMemory by commit()).
  for (const auto& table_writes : txn.writes_) {
    if (!table_writes.second.empty()) table_writes.first->prepare_install(table_writes.second);
  }

  // Inside the commit mutex: a handler must not begin a commit itself.
  SQLITE_MT_TEST_POINT("transaction.transaction_manager.commit.validated");

  install_and_publish(txn);
  return Status::Ok();
}

// Re-scans `scan.covered` at the newest accepted state and compares the live
// (key, CTS) pairs with the recorded ones. Keys the transaction wrote are
// removed from both sides (at commit time, since writes may follow the scan);
// concurrent changes to them are caught by step 3.
bool TransactionManager::scan_still_current(const Transaction& txn,
                                            const Transaction::ScanEntry& scan) {
  SQLITE_MT_TEST_POINT("transaction.transaction_manager.scan_still_current");
  const StagedWrites* own = txn.own_writes(scan.table);
  auto not_own = [own](const std::string& key) { return own == nullptr || own->find(key) == nullptr; };

  std::vector<std::pair<std::string, Timestamp>> recorded;
  for (const auto& pair : scan.visited) {
    if (not_own(pair.first)) recorded.push_back(pair);
  }

  std::vector<std::pair<std::string, Timestamp>> current;
  KeyRange range = scan.covered;
  for (;;) {
    const VersionedTable::ScanBatch batch = scan.table->scan(range, kNewestTimestamp, 256);
    for (const auto& row : batch.rows) {
      if (not_own(row.key)) current.emplace_back(row.key, row.cts);
    }
    if (current.size() > recorded.size()) return false;  // stop early: already different
    if (!batch.more) break;
    range = range.resume_after(batch.resume_key);
  }
  return current == recorded;
}

// Step 5. Cannot fail: a half-installed commit must never exist, because a
// later commit's publish would make it visible.
void TransactionManager::install_and_publish(Transaction& txn) noexcept {
  const Timestamp cts = ++commit_counter_;
  txn.commit_ts_ = cts;
  txn.serialized_at_ = cts;
  for (auto& table_writes : txn.writes_) {
    if (!table_writes.second.empty()) {
      table_writes.first->install_prepared(std::move(table_writes.second), cts);
    }
  }
  snapshots_.publish(cts);  // visible before commit() returns
}

// --- Garbage collection --------------------------------------------------------

GcStats TransactionManager::collect_garbage(const std::vector<VersionedTable*>& tables,
                                            const GcLimits& limits, std::size_t keys_per_batch) {
  GcStats stats;
  // Only snapshots older than visible_ts at the start of this run are
  // expired by the memory limit: the run stays bounded while writers keep
  // committing, and readers that begin meanwhile are never expired by it.
  const Timestamp started_at = snapshots_.visible_ts();
  // Snapshot lag. A snapshot released meanwhile makes expire() return 0;
  // the next oldest is looked at then. New snapshots are at visible_ts.
  for (;;) {
    const std::optional<Timestamp> oldest = snapshots_.oldest();
    if (!oldest.has_value() || snapshots_.visible_ts() - *oldest <= limits.max_snapshot_lag) break;
    stats.registrations_expired += snapshots_.expire(*oldest);
  }

  collect_pass(tables, keys_per_batch, stats);

  // Memory held by old versions: expire the oldest snapshot until the
  // versions left fit, or no snapshot older than `started_at` is left.
  while (stats.old_version_bytes > limits.max_old_version_bytes) {
    const std::optional<Timestamp> oldest = snapshots_.oldest();
    if (!oldest.has_value() || *oldest >= started_at) break;
    stats.registrations_expired += snapshots_.expire(*oldest);
    collect_pass(tables, keys_per_batch, stats);
  }
  return stats;
}

void TransactionManager::collect_pass(const std::vector<VersionedTable*>& tables,
                                      std::size_t keys_per_batch, GcStats& stats) {
  // Computed under the registry mutex: no snapshot being taken is missed,
  // and every snapshot taken later is at visible_ts >= horizon (INV-05).
  const Timestamp horizon = snapshots_.horizon();
  stats.horizon = horizon;
  SQLITE_MT_TEST_POINT("transaction.transaction_manager.collect_garbage.horizon");
  stats.old_version_bytes = 0;
  for (VersionedTable* table : tables) {
    std::optional<std::string> resume;
    for (;;) {
      VersionedTable::CollectBatch batch;
      {
        // No commit may be between prepare_install and install_prepared.
        std::lock_guard<std::mutex> guard(commit_mutex_);
        batch = table->collect(horizon, resume, keys_per_batch);
      }
      ++stats.batches;
      stats.versions_freed += batch.versions_freed;
      stats.bytes_freed += batch.bytes_freed;
      if (!batch.more) break;
      resume = std::move(batch.resume_key);
      std::this_thread::yield();  // let waiting commits take the mutex
      SQLITE_MT_TEST_POINT("transaction.transaction_manager.collect_garbage.between_batches");
    }
    stats.old_version_bytes += table->old_version_bytes();
  }
}

}  // namespace sqlite_mt
