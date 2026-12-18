#include "transaction/transaction_manager.h"

#include "core/check.h"
#include "core/test_points.h"

namespace sqlite_mt {
namespace {

constexpr Status kConflict(StatusCode::kConflict,
                           "serialization conflict; transaction rolled back");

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
  txn.writes_.clear();
  txn.snapshot_.release();
}

void TransactionManager::rollback(Transaction& txn) {
  txn.check_active();
  finish(txn, Transaction::State::kAborted);
}

Status TransactionManager::commit(Transaction& txn) {
  txn.check_active();
  if (!txn.has_writes()) {
    finish(txn, Transaction::State::kCommitted);  // serialized at its snapshot
    return Status::Ok();
  }

  const Timestamp snapshot = txn.snapshot();
  {
    std::lock_guard<std::mutex> guard(commit_mutex_);

    // Step 1: every read of shared state is still current.
    for (const Transaction::ReadEntry& read : txn.reads_) {
      const VersionInfo newest = read.table->newest_accepted(read.key);
      const bool still_current = read.found
                                     ? newest.state == VersionState::kLive && newest.cts == read.cts
                                     : newest.state != VersionState::kLive;
      if (!still_current) {
        finish(txn, Transaction::State::kAborted);
        return kConflict;
      }
    }

    // Step 3: no written key changed after the snapshot.
    for (const auto& table_writes : txn.writes_) {
      for (const auto& write : table_writes.second) {
        if (table_writes.first->newest_accepted(write.first).cts > snapshot) {
          finish(txn, Transaction::State::kAborted);
          return kConflict;
        }
      }
    }

    // Inside the commit mutex: a handler must not begin a commit itself.
    SQLITE_MT_TEST_POINT("transaction.transaction_manager.commit.validated");

    // Step 5: assign the CTS, install everywhere, then publish.
    const Timestamp cts = ++commit_counter_;
    for (const auto& table_writes : txn.writes_) {
      if (!table_writes.second.empty()) table_writes.first->install(table_writes.second, cts);
    }
    snapshots_.publish(cts);  // visible before commit() returns
  }
  finish(txn, Transaction::State::kCommitted);
  return Status::Ok();
}

}  // namespace sqlite_mt
