#include "transaction/transaction_manager.h"

#include "core/check.h"
#include "core/test_points.h"

#include <new>

namespace sqlite_mt {
namespace {

constexpr Status kConflict(StatusCode::kConflict,
                           "serialization conflict; transaction rolled back");
constexpr Status kNoMemory(StatusCode::kNoMemory,
                           "out of memory while committing; transaction rolled back");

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

Lookup Transaction::get(VersionedTable& table, std::string_view key) {
  check_active();
  const auto staged = writes_.find(&table);
  const Lookup lookup = staged == writes_.end()
                            ? table.get(key, snapshot())
                            : table.get(key, snapshot(), staged->second);
  if (!lookup.from_own_writes) {
    reads_.push_back(ReadEntry{&table, std::string(key), lookup.found, lookup.cts});
  }
  return lookup;
}

const StagedWrites* Transaction::own_writes(const VersionedTable* table) const {
  const auto it = writes_.find(const_cast<VersionedTable*>(table));
  return it == writes_.end() ? nullptr : &it->second;
}

VersionedTable::ScanBatch Transaction::scan(VersionedTable& table, const KeyRange& range,
                                            std::size_t max_rows) {
  check_active();
  VersionedTable::ScanBatch committed = table.scan(range, snapshot(), max_rows);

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
}

void Transaction::erase(VersionedTable& table, std::string key) {
  check_active();
  writes_[&table].erase(std::move(key));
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
  txn.snapshot_.release();
}

void TransactionManager::rollback(Transaction& txn) {
  if (txn.state_ == Transaction::State::kAborted) return;  // e.g. after a failed commit
  SQLITE_MT_CHECK(txn.state_ == Transaction::State::kActive, "rollback after commit");
  finish(txn, Transaction::State::kAborted);
}

Status TransactionManager::commit(Transaction& txn) {
  txn.check_active();
  if (!txn.has_writes()) {
    finish(txn, Transaction::State::kCommitted);  // serialized at its snapshot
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
  return outcome;
}

// Called with commit_mutex_ held.
Status TransactionManager::validate_and_install(Transaction& txn, Timestamp snapshot) {
  // Step 1: every read of shared state is still current.
  for (const Transaction::ReadEntry& read : txn.reads_) {
    const VersionInfo newest = read.table->newest_accepted(read.key);
    const bool still_current = read.found
                                   ? newest.state == VersionState::kLive && newest.cts == read.cts
                                   : newest.state != VersionState::kLive;
    if (!still_current) return kConflict;
  }

  // Step 2: every scanned range still holds exactly what the scan saw.
  for (const Transaction::ScanEntry& scan : txn.scans_) {
    if (!scan_still_current(txn, scan)) return kConflict;
  }

  // Step 3: no written key changed after the snapshot.
  for (const auto& table_writes : txn.writes_) {
    for (const auto& write : table_writes.second) {
      if (table_writes.first->newest_accepted(write.first).cts > snapshot) return kConflict;
    }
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
  for (auto& table_writes : txn.writes_) {
    if (!table_writes.second.empty()) {
      table_writes.first->install_prepared(std::move(table_writes.second), cts);
    }
  }
  snapshots_.publish(cts);  // visible before commit() returns
}

}  // namespace sqlite_mt
