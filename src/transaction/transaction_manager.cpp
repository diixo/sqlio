#include "transaction/transaction_manager.h"

#include "core/check.h"
#include "core/test_points.h"

#include <algorithm>
#include <limits>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <new>
#include <optional>
#include <random>
#include <thread>
#include <utility>

namespace sqlio {
namespace {

constexpr Status kConflict(StatusCode::kConflict,
                           "serialization conflict; transaction rolled back");
constexpr Status kNoMemory(StatusCode::kNoMemory,
                           "out of memory while committing; transaction rolled back");
constexpr Status kKeyExists(StatusCode::kConstraint, "unique constraint violated: key already exists");
constexpr Status kSnapshotTooOld(StatusCode::kSnapshotTooOld,
                                 "snapshot expired by the long-reader limit");
constexpr Status kLogFailed(StatusCode::kIoError,
                            "an earlier commit's outcome is unknown: reopen the database to recover");
constexpr Status kOutcomeUnknown(StatusCode::kCommitOutcomeUnknown,
                                 "writing the commit to the log failed: it may or may not be durable");
constexpr Status kExpiredCommit(StatusCode::kSnapshotTooOld,
                                "snapshot expired by the long-reader limit; "
                                "transaction rolled back");
constexpr Status kWaitTimedOut(StatusCode::kBusyTimeout,
                              "statement timeout reached while waiting for a commit to become durable");
constexpr Status kLogClosed(StatusCode::kMisuse, "the database is closed");
constexpr Status kCursorClosed(StatusCode::kMisuse, "cursor is closed");
constexpr Status kCursorRolledBack(StatusCode::kMisuse, "cursor's transaction was rolled back");
constexpr std::size_t kExtensionBatchRows = 256;
constexpr Status kLostInsertRace(StatusCode::kConstraint,
                                 "unique constraint violated: key inserted concurrently; "
                                 "transaction rolled back");

// Include the last key examined. Forward scans cover a prefix (a key's
// exclusive successor is key + '\0'), reverse scans a suffix.
KeyRange covered_part(const KeyRange& range, const VersionedTable::ScanBatch& batch) {
  KeyRange covered = range;
  if (batch.more) {
    if (range.reverse) {
      covered.start = batch.resume_key;
      covered.start_inclusive = true;
    } else {
      covered.end = batch.resume_key + std::string(1, '\0');
    }
  }
  return covered;
}

// A descending LIMIT must also stream when most rows are private inserts.
// Cap the range at the batch's last private key before scanning committed
// rows. Whichever source stops first determines the next exclusive end.
VersionedTable::ScanBatch scan_committed(VersionedTable& table, const KeyRange& range,
                                         Timestamp snapshot, std::size_t max_rows,
                                         const std::atomic<bool>* expired, const StagedWrites* own) {
  if (range.reverse && own && own->size() > max_rows && max_rows > 0) {
    const auto& writes = own->entries();
    auto it = range.end ? writes.lower_bound(*range.end) : writes.end();
    for (std::size_t n = 0; n < max_rows && it != writes.begin(); ++n) --it;
    if (it != writes.begin() && (!range.start || it->first > *range.start)) {
      const KeyRange suffix{it->first, true, range.end, true};
      auto batch = table.scan(suffix, snapshot, max_rows, expired);
      if (!batch.more && !batch.expired && batch.error.ok()) {
        batch.more = true;
        batch.resume_key = it->first;
      }
      return batch;
    }
  }
  return table.scan(range, snapshot, max_rows, expired);
}

// Lays the staged writes in `covered` over the committed rows of a batch
// (both sorted): own inserts and updates appear with CTS kNoTimestamp, own
// deletes hide rows.
std::vector<VersionedTable::Row> overlay(std::vector<VersionedTable::Row> committed,
                                         const KeyRange& covered, const StagedWrites* own) {
  if (own == nullptr || own->empty()) return committed;
  std::vector<VersionedTable::Row> merged;
  auto c = committed.begin();
  covered.in_order(own->entries(), [&](auto o, auto last) {
    while (c != committed.end() || o != last) {
      if (o == last || (c != committed.end() && covered.precedes(c->key, o->first))) {
        merged.push_back(std::move(*c++));
        continue;
      }
      if (c != committed.end() && c->key == o->first) ++c;  // overridden by own write
      if (o->second.has_value()) merged.push_back(VersionedTable::Row{o->first, *o->second, kNoTimestamp});
      ++o;
    }
  });
  return merged;
}

}  // namespace

// --- Transaction ------------------------------------------------------------

Transaction::~Transaction() {
  if (state_ == State::kActive) metrics_->add(Counter::kRollbacks);  // implicit rollback
  if (state_ == State::kActive && exclusive_ && manager_ != nullptr) manager_->release_token(*this);
  for (Cursor* cursor : cursors_) cursor->end(Cursor::State::kAborted);
}

void Transaction::detach_cursor(Cursor* cursor) noexcept {
  for (auto it = cursors_.begin(); it != cursors_.end(); ++it) {
    if (*it == cursor) {
      cursors_.erase(it);
      return;
    }
  }
}

Result<std::unique_ptr<Cursor>> Transaction::open_cursor(VersionedTable& table, KeyRange range) {
  check_active();
  use_table(table);
  Result<Snapshot> registration = snapshot_.share();
  if (!registration.ok()) {
    if (registration.status().code() == StatusCode::kSnapshotTooOld) return too_old();
    return registration.status();
  }
  std::unique_ptr<Cursor> cursor(
      new Cursor(this, &table, std::move(range), std::move(registration).value(), metrics_));
  cursor->kept_ = table.weak_from_this().lock();  // it may read on after the transaction ends
  cursors_.push_back(cursor.get());  // if this throws, ~Cursor finds nothing to detach
  return Result<std::unique_ptr<Cursor>>(std::move(cursor));
}

Status Transaction::extend_open_cursors(std::vector<StagedWrites>& frozen) {
  frozen.clear();
  frozen.reserve(cursors_.size());
  for (Cursor* cursor : cursors_) {
    SQLIO_TEST_POINT("transaction.transaction.extend_open_cursors");
    if (cursor->drained_) {  // nothing unread: no extension, no frozen copy
      frozen.emplace_back();
      continue;
    }
    // Read the unread range at the snapshot; scan() records each batch.
    KeyRange range = cursor->remaining_;
    bool expired = false;
    for (;;) {
      const Result<VersionedTable::ScanBatch> batch =
          scan_uncounted(*cursor->table_, range, kExtensionBatchRows);
      if (!batch.ok()) {
        // Without writes the transaction still commits after expiry (its
        // reads either succeeded or failed); only the cursor ends.
        if (has_writes()) return kExpiredCommit;
        expired = true;
        break;
      }
      if (!batch.value().more) break;
      range = range.resume_after(batch.value().resume_key);
    }
    if (expired) {
      cursor->end(Cursor::State::kExpired);  // stays listed until finish()
      frozen.emplace_back();
      continue;
    }
    StagedWrites copy;
    if (const StagedWrites* own = own_writes(cursor->table_)) {
      cursor->remaining_.in_order(own->entries(), [&](auto it, auto last) {
        for (; it != last; ++it) {
          if (it->second.has_value()) {
            copy.put(it->first, *it->second);
          } else {
            copy.erase(it->first);
          }
        }
      });
    }
    frozen.push_back(std::move(copy));
  }
  return Status::Ok();
}

Status Transaction::too_old() const { return too_old(kSnapshotTooOld); }

Status Transaction::too_old(Status status) const {
  metrics_->add(Counter::kReadsTooOld);
  return status;
}

void Transaction::check_active() const {
  SQLIO_CHECK(state_ == State::kActive, "transaction is not active");
}

bool Transaction::has_writes() const {
  for (const auto& entry : writes_) {
    if (!entry.second.empty()) return true;
  }
  return false;
}

Result<Lookup> Transaction::get(VersionedTable& table, std::string_view key) {
  check_active();
  use_table(table);
  const std::atomic<bool>* expired = snapshot_.expiry_flag();
  const StagedWrites* staged = own_writes(&table);
  Lookup lookup = staged == nullptr ? table.get(key, snapshot(), expired)
                                    : table.get(key, snapshot(), *staged, expired);
  if (lookup.expired) return too_old();
  if (!lookup.error.ok()) {
    return lookup.error.code() == StatusCode::kSnapshotTooOld ? too_old(lookup.error) : lookup.error;
  }
  if (!lookup.from_own_writes) {
    reads_.push_back(ReadEntry{&table, std::string(key), lookup.found, lookup.cts});
  }
  return lookup;
}

const StagedWrites* Transaction::own_writes(const VersionedTable* table) const {
  const auto it = writes_.find(const_cast<VersionedTable*>(table));
  if (it == writes_.end()) return nullptr;
  SQLIO_CHECK(it->first == table, "two tables with the same id in one transaction");
  return &it->second;
}

void Transaction::use_table(const VersionedTable& table) {
  kept_tables_.reserve(kept_tables_.size() + 1);  // may throw: no change
  const auto inserted = tables_.emplace(table.id(), &table);  // may throw: no change
  SQLIO_CHECK(inserted.first->second == &table, "two tables with the same id in one transaction");
  if (inserted.second) {
    std::shared_ptr<const VersionedTable> owner = table.weak_from_this().lock();
    if (owner) kept_tables_.push_back(std::move(owner));  // within the reserved capacity
  }
}

void Transaction::hold(const VersionedTable& table) {
  check_active();
  use_table(table);
}

void Transaction::discard_writes(VersionedTable& table) { writes_.erase(&table); }

void Transaction::begin_statement() {
  check_active();
  SQLIO_CHECK(!in_statement_, "statements do not nest");
  undo_.clear();
  in_statement_ = true;
}

void Transaction::end_statement() noexcept {
  undo_.clear();
  in_statement_ = false;
  // Every table here already has its entry (note_inserted_rowid): no allocation.
  for (const auto& noted : statement_inserted_rowids_) {
    std::int64_t& largest = inserted_rowids_.find(noted.first)->second;
    largest = std::max(largest, noted.second);
  }
  statement_inserted_rowids_.clear();
}

void Transaction::note_inserted_rowid(VersionedTable& table, std::int64_t rowid) {
  auto& ended = inserted_rowids_.emplace(&table, std::numeric_limits<std::int64_t>::min()).first->second;
  if (!in_statement_) {
    ended = std::max(ended, rowid);
    return;
  }
  auto& running = statement_inserted_rowids_.emplace(&table, std::numeric_limits<std::int64_t>::min()).first->second;
  running = std::max(running, rowid);
}

std::int64_t Transaction::largest_inserted_rowid(VersionedTable* table) const noexcept {
  const auto it = inserted_rowids_.find(table);
  return it == inserted_rowids_.end() ? std::numeric_limits<std::int64_t>::min() : it->second;
}

void Transaction::remember(VersionedTable& table, const std::string& key) {
  if (!in_statement_) return;
  Undo undo{&table, key, false, std::nullopt, inserted(&table, key)};
  const StagedWrites* own = own_writes(&table);
  const std::optional<std::string>* staged = own == nullptr ? nullptr : own->find(key);
  if (staged != nullptr) {
    undo.was_staged = true;
    undo.old = *staged;
  }
  undo_.push_back(std::move(undo));
}

void Transaction::rollback_statement() {
  SQLIO_CHECK(in_statement_, "no statement to roll back");
  statement_inserted_rowids_.clear();
  try {
    undo_statement();
  } catch (...) {
    // Out of memory while taking the statement back: what is left is half a
    // statement, which must never commit. The transaction keeps nothing and
    // its commit fails (kNoMemory); it can only roll back.
    writes_.clear();
    inserts_.clear();
    broken_ = true;
    undo_.clear();
    in_statement_ = false;
    throw;
  }
}

void Transaction::undo_statement() {
  for (auto it = undo_.rbegin(); it != undo_.rend(); ++it) {
    StagedWrites& writes = writes_for(*it->table);
    if (!it->was_staged) {
      writes.forget(it->key);
    } else if (it->old.has_value()) {
      writes.put(it->key, *it->old);
    } else {
      writes.erase(it->key);
    }
    std::set<std::string, std::less<>>& inserted_keys = inserts_for(*it->table);
    if (it->was_inserted) {
      inserted_keys.insert(it->key);
    } else {
      inserted_keys.erase(it->key);
    }
  }
  undo_.clear();
  in_statement_ = false;
}

StagedWrites& Transaction::writes_for(VersionedTable& table) {
  auto it = writes_.find(&table);
  if (it == writes_.end()) it = writes_.emplace(&table, StagedWrites()).first;
  SQLIO_CHECK(it->first == &table, "two tables with the same id in one transaction");
  return it->second;
}

std::set<std::string, std::less<>>& Transaction::inserts_for(VersionedTable& table) {
  auto it = inserts_.find(&table);
  if (it == inserts_.end()) it = inserts_.emplace(&table, std::set<std::string, std::less<>>()).first;
  SQLIO_CHECK(it->first == &table, "two tables with the same id in one transaction");
  return it->second;
}

std::vector<const VersionedTable*> Transaction::written_tables() const {
  std::vector<const VersionedTable*> tables;
  for (const auto& entry : writes_) {
    if (!entry.second.empty()) tables.push_back(entry.first);
  }
  return tables;
}

Result<VersionedTable::ScanBatch> Transaction::scan(VersionedTable& table, const KeyRange& range,
                                                    std::size_t max_rows) {
  Result<VersionedTable::ScanBatch> batch = scan_uncounted(table, range, max_rows);
  if (!batch.ok() && batch.status().code() == StatusCode::kSnapshotTooOld) return too_old(batch.status());
  return batch;
}

Result<VersionedTable::ScanBatch> Transaction::scan_uncounted(VersionedTable& table,
                                                              const KeyRange& range,
                                                              std::size_t max_rows) {
  check_active();
  use_table(table);
  const StagedWrites* own = own_writes(&table);
  VersionedTable::ScanBatch committed =
      scan_committed(table, range, snapshot(), max_rows, snapshot_.expiry_flag(), own);
  if (committed.expired) return kSnapshotTooOld;
  if (!committed.error.ok()) return committed.error;

  const KeyRange covered = covered_part(range, committed);
  ScanEntry entry{&table, covered, {}};
  entry.visited.reserve(committed.rows.size());
  for (const auto& row : committed.rows) entry.visited.emplace_back(row.key, row.cts);
  std::vector<VersionedTable::Row> merged =
      overlay(std::move(committed.rows), covered, own);

  scans_.push_back(std::move(entry));
  committed.rows = std::move(merged);
  return committed;
}

void Transaction::put(VersionedTable& table, std::string key, std::string value) {
  check_active();
  use_table(table);
  remember(table, key);
  writes_for(table).put(std::move(key), std::move(value));
  // No lock is held here: concurrent writers may all stand at this point.
  SQLIO_TEST_POINT("transaction.transaction.put.staged");
}

void Transaction::erase(VersionedTable& table, std::string key) {
  check_active();
  use_table(table);
  // Find the insert flag first, clear it only once the (allocating) erase
  // is staged, so a failed statement changes nothing.
  std::set<std::string, std::less<>>* inserted_keys = nullptr;
  std::set<std::string, std::less<>>::iterator flag;
  const auto inserts = inserts_.find(&table);
  if (inserts != inserts_.end() && inserts->first == &table) {
    flag = inserts->second.find(key);
    if (flag != inserts->second.end()) inserted_keys = &inserts->second;
  }
  remember(table, key);
  writes_for(table).erase(std::move(key));
  if (inserted_keys != nullptr) inserted_keys->erase(flag);
}

bool Transaction::inserted(const VersionedTable* table, std::string_view key) const {
  const auto it = inserts_.find(const_cast<VersionedTable*>(table));
  return it != inserts_.end() && it->first == table && it->second.find(key) != it->second.end();
}

Status Transaction::insert(VersionedTable& table, std::string key, std::string value) {
  check_active();
  return insert_key(table, std::move(key), std::move(value), /*record_existing=*/true);
}

Status Transaction::insert_key(VersionedTable& table, std::string key, std::string value,
                               bool record_existing) {
  use_table(table);
  const StagedWrites* own = own_writes(&table);
  const std::optional<std::string>* staged = own == nullptr ? nullptr : own->find(key);
  if (staged != nullptr && staged->has_value()) return kKeyExists;  // our own live row

  const Lookup at_snapshot = table.get(key, snapshot(), snapshot_.expiry_flag());
  if (at_snapshot.expired) return too_old();
  if (!at_snapshot.error.ok()) {
    return at_snapshot.error.code() == StatusCode::kSnapshotTooOld ? too_old(at_snapshot.error)
                                                                    : at_snapshot.error;
  }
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
  if (!newest.error.ok()) return newest.error;
  if (newest.state == VersionState::kLive) {
    // The key may come from a commit that is accepted but not yet durable:
    // report it only once it is (a crash could take it back).
    const Status durable = wait_durable(newest.cts);
    if (!durable.ok()) return durable;
    if (record_existing) {
      reads_.push_back(ReadEntry{&table, std::move(key), true, newest.cts});
      observed_beyond_snapshot_ = true;
    }
    return kKeyExists;
  }

  // Bookkeeping with the strong guarantee: undo on std::bad_alloc.
  remember(table, key);
  reads_.push_back(ReadEntry{&table, key, false, at_snapshot.cts});  // absent-key read
  try {
    std::set<std::string, std::less<>>& inserted_keys = inserts_for(table);
    const bool added = inserted_keys.insert(key).second;
    try {
      writes_for(table).put(key, std::move(value));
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

Result<std::int64_t> Transaction::insert_with_new_rowid(VersionedTable& table, std::string value,
                                                        bool random_when_full) {
  check_active();
  for (;;) {
    const Result<std::int64_t> rowid = table.rowids().allocate();
    if (!rowid.ok()) {
      if (rowid.status().code() != StatusCode::kFull || !random_when_full) return rowid.status();
      // OP_NewRowid once the largest rowid is taken: random positive
      // candidates (v & (MAX_ROWID >> 1)) + 1, up to 100, then FULL.
      thread_local std::mt19937_64 random{std::random_device{}()};
      for (int tries = 0; tries < 100; ++tries) {
        const auto candidate = static_cast<std::int64_t>(random() & (std::uint64_t{INT64_MAX} >> 1)) + 1;
        const Status status = insert_key(table, encode_rowid(candidate), value, /*record_existing=*/false);
        if (status.ok()) {
          note_inserted_rowid(table, candidate);
          return candidate;
        }
        if (status.code() != StatusCode::kConstraint) return status;
      }
      return rowid.status();
    }
    // A skipped id was never shown to the caller: no read to record.
    const Status status = insert_key(table, encode_rowid(rowid.value()), value,
                                     /*record_existing=*/false);
    if (status.ok()) {
      note_inserted_rowid(table, rowid.value());
      return rowid.value();
    }
    if (status.code() != StatusCode::kConstraint) return status;
    // The id is already live (written with an explicit id or a raw key):
    // skip it and take the next one.
  }
}

Status Transaction::insert_with_rowid(VersionedTable& table, std::int64_t rowid, std::string value,
                                      bool counts_for_sequence) {
  check_active();
  table.rowids().advance_past(rowid);  // before the check, so implicit ids move on
  const Status status = insert(table, encode_rowid(rowid), std::move(value));
  if (status.ok() && counts_for_sequence) note_inserted_rowid(table, rowid);
  return status;
}

// --- TransactionManager -------------------------------------------------------

std::unique_ptr<Transaction> TransactionManager::begin() {
  // The snapshot is visible_ts, taken and registered atomically.
  std::unique_ptr<Transaction> txn(new Transaction(snapshots_.take(), &metrics_, this));
  metrics_.add(Counter::kTransactionsBegun);
  return txn;
}

void TransactionManager::finish(Transaction& txn, Transaction::State state, bool keep_reads) noexcept {
  // Open cursors outlive a commit (reading their snapshot and frozen copy)
  // and a rollback that keeps reads (their snapshot alone); else they end.
  for (Cursor* cursor : txn.cursors_) {
    if (cursor->state_ != Cursor::State::kAttached) continue;  // ended at commit (expired)
    if (state == Transaction::State::kCommitted && cursor->drained_) {
      cursor->end(Cursor::State::kExhausted);  // read to its end: nothing to read on
    } else if (state == Transaction::State::kCommitted || keep_reads) {
      // An attached cursor has no frozen copy yet (commit makes it), so after
      // a rollback it reads its snapshot alone, none of the transaction's
      // writes; its reader restarts it past what it returned (rollbacks()).
      cursor->txn_ = nullptr;
      cursor->state_ = Cursor::State::kDetached;
      if (state != Transaction::State::kCommitted) ++cursor->rollbacks_;
    } else {
      cursor->end(Cursor::State::kAborted);
    }
  }
  txn.cursors_.clear();
  txn.state_ = state;
  txn.in_statement_ = false;
  txn.undo_.clear();
  if (state != Transaction::State::kCommitted) {
    // Also after COMMIT_OUTCOME_UNKNOWN: the caller is not told it committed.
    txn.commit_ts_ = kNoTimestamp;
    txn.serialized_at_ = kNoTimestamp;
  }
  txn.reads_.clear();
  txn.scans_.clear();
  txn.writes_.clear();
  txn.inserts_.clear();
  txn.tables_.clear();
  txn.kept_tables_.clear();  // may free a table nobody else holds (memory only)
  txn.snapshot_.release();
}

void TransactionManager::rollback(Transaction& txn, bool keep_reads) {
  if (txn.state_ == Transaction::State::kAborted) return;  // e.g. after a failed commit
  SQLIO_CHECK(txn.state_ == Transaction::State::kActive, "rollback after commit");
  finish(txn, Transaction::State::kAborted, keep_reads);
  metrics_.add(Counter::kRollbacks);
  if (txn.exclusive_) release_token(txn);
}

namespace {

// Waits on `cv` for `ready` until `deadline` (time_point::max(): no limit).
template <typename Ready>
bool wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                std::chrono::steady_clock::time_point deadline, Ready ready) {
  if (deadline == std::chrono::steady_clock::time_point::max()) {
    cv.wait(lock, ready);
    return true;
  }
  return cv.wait_until(lock, deadline, ready);
}

constexpr Status kTokenTimeout(StatusCode::kBusyTimeout, "timed out waiting for the exclusive writer");

}  // namespace

Result<std::unique_ptr<Transaction>> TransactionManager::begin_exclusive(std::chrono::steady_clock::time_point deadline) {
  Timestamp accepted = kNoTimestamp;
  {
    std::unique_lock<std::mutex> lock(commit_mutex_);
    const std::uint64_t ticket = next_ticket_++;
    exclusive_queue_.push_back(ticket);
    SQLIO_TEST_POINT("transaction.transaction_manager.begin_exclusive.queued");  // under the mutex
    const bool turn = wait_until(token_changed_, lock, deadline,
                                 [&] { return !token_taken_ && exclusive_queue_.front() == ticket; });
    if (!turn) {
      exclusive_queue_.erase(std::find(exclusive_queue_.begin(), exclusive_queue_.end(), ticket));
      token_changed_.notify_all();  // the queue changed
      return kTokenTimeout;
    }
    exclusive_queue_.pop_front();
    token_taken_ = true;
    token_ = nullptr;
    accepted = commit_counter_;  // no write is accepted from here on
    token_changed_.notify_all();
  }
  // Every commit accepted before is visible (durable) before the snapshot,
  // waited for holding no mutex.
  const auto give_back = [this] {
    std::lock_guard<std::mutex> lock(commit_mutex_);
    token_taken_ = false;
    token_changed_.notify_all();
  };
  if (log_ != nullptr && failed()) {  // read-only until reopen: no write lock (SQLite refuses it too)
    give_back();
    return kLogFailed;
  }
  if (accepted != kNoTimestamp) {
    const Result<bool> published = wait_published(accepted, deadline);
    if (!published.ok()) {
      give_back();
      return published.status();
    }
    if (!published.value() || !snapshots_.wait_visible(accepted, deadline)) {
      give_back();
      return kTokenTimeout;
    }
  }
  std::unique_ptr<Transaction> txn;
  try {
    txn = begin();
  } catch (...) {  // std::bad_alloc: the token must not stay taken by nobody
    give_back();
    throw;
  }
  txn->exclusive_ = true;
  std::lock_guard<std::mutex> lock(commit_mutex_);
  token_ = txn.get();
  return txn;
}

void TransactionManager::release_token(const Transaction& txn) noexcept {
  std::lock_guard<std::mutex> lock(commit_mutex_);
  if (!token_taken_ || token_ != &txn) return;
  token_taken_ = false;
  token_ = nullptr;
  token_changed_.notify_all();
}

// An exclusive transaction gives the token back in its commit, once it is
// accepted (ADR-0008, under the commit mutex); if the commit failed
// before, which rolled the transaction back, it is given back here.
Status TransactionManager::commit(Transaction& txn) {
  const Status status = commit_impl(txn);
  if (txn.exclusive_ && !txn.active()) release_token(txn);
  return status;
}

Status TransactionManager::commit_impl(Transaction& txn) {
  txn.check_active();
  if (txn.broken_) {  // a statement could not be taken back
    finish(txn, Transaction::State::kAborted);
    return Status(StatusCode::kNoMemory, "a failed statement could not be taken back");
  }
  if (!txn.has_writes() && !txn.observed_beyond_snapshot_) {
    txn.serialized_at_ = txn.snapshot();
    finish(txn, Transaction::State::kCommitted);  // serialized at its snapshot
    metrics_.add(Counter::kReadOnlyCommits);
    SQLIO_TEST_POINT("transaction.transaction_manager.commit.finished");
    return Status::Ok();
  }

  const Timestamp snapshot = txn.snapshot();
  // A commit accepted with a timestamp counts as a user of the log until
  // commit() returns (exceptions included), so that close_log() returns
  // only once nothing of this call touches the manager or the log again.
  struct LogUse {
    TransactionManager* manager;
    bool active = false;
    ~LogUse() {
      if (!active) return;
      std::lock_guard<std::mutex> guard(manager->commit_mutex_);
      if (--manager->log_users_ == 0) manager->log_idle_.notify_all();
    }
  } log_use{this};
  // Open cursors: their unread ranges join the scan set, and each gets a
  // copy of our writes in its range, used after commit (ADR-0001).
  std::vector<StagedWrites> frozen;
  Status outcome = Status::Ok();
  if (log_ != nullptr && failed()) outcome = kLogFailed;
  const std::size_t scans_before = txn.scans_.size();
  if (outcome.ok()) {
    try {
      outcome = txn.extend_open_cursors(frozen);
    } catch (const std::bad_alloc&) {
      outcome = kNoMemory;
    }
  }
  if (outcome.ok()) {
    std::unique_lock<std::mutex> guard(commit_mutex_);
    // A commit with writes waits while an exclusive transaction holds the
    // token or a BEGIN waits for it (ADR-0008); on timeout it changes
    // nothing and the transaction stays active.
    if (txn.has_writes() && !txn.exclusive_) {
      const auto free = [this] { return !token_taken_ && exclusive_queue_.empty(); };
      if (!wait_until(token_changed_, guard, txn.wait_deadline_, free)) {
        // The transaction stays: its cursors' ranges are added again by
        // the next COMMIT, so the ones added now go.
        txn.scans_.erase(txn.scans_.begin() + static_cast<std::ptrdiff_t>(scans_before), txn.scans_.end());
        return kTokenTimeout;
      }
    }
    const auto entered = std::chrono::steady_clock::now();
    // Validation and preparation allocate; running out of memory there is
    // harmless (nothing is installed yet). install_and_publish cannot throw.
    try {
      outcome = validate_and_install(txn, snapshot);
    } catch (const std::bad_alloc&) {
      outcome = kNoMemory;
    }
    // Accepted (or refused, which rolls it back): the exclusive transaction
    // gives the token back now, under the mutex, so that other writers'
    // commits join this one's sync (group commit).
    if (txn.exclusive_ && token_ == &txn) {
      token_taken_ = false;
      token_ = nullptr;
      token_changed_.notify_all();
    }
    // Accepted with a timestamp: it uses the log (and the manager) until commit() returns.
    if (outcome.ok() && log_ != nullptr && txn.commit_ts_ != kNoTimestamp) {
      ++log_users_;
      log_use.active = true;
    }
    metrics_.add(Counter::kCommitCriticalSectionNanos,
                 static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - entered)
                                                .count()));
  }
  // With a commit log: durable, then published, then acknowledged.
  if (outcome.ok() && log_ != nullptr) outcome = make_durable_and_publish(txn);

  // A lost insert race is reported once the winning commit is durable.
  if (outcome.code() == StatusCode::kConstraint && log_ != nullptr && txn.conflict_ts_ != kNoTimestamp) {
    const Status durable = txn.wait_durable(txn.conflict_ts_);
    if (!durable.ok()) outcome = durable;
  }
  if (outcome.ok()) {
    for (std::size_t i = 0; i < frozen.size(); ++i) {
      if (txn.cursors_[i]->state_ == Cursor::State::kAttached) {
        txn.cursors_[i]->frozen_ = std::move(frozen[i]);
      }
    }
  }
  // Freeing the read and write sets happens outside the critical section.
  finish(txn, outcome.ok() ? Transaction::State::kCommitted : Transaction::State::kAborted);
  switch (outcome.code()) {
    case StatusCode::kOk:
      metrics_.add(txn.commit_ts_ != kNoTimestamp ? Counter::kReadWriteCommits
                                                  : Counter::kReadOnlyCommits);
      break;
    case StatusCode::kConflict: metrics_.add(Counter::kConflicts); break;
    case StatusCode::kConstraint: metrics_.add(Counter::kConstraintFailures); break;
    case StatusCode::kSnapshotTooOld: metrics_.add(Counter::kCommitsTooOld); break;
    case StatusCode::kNoMemory: metrics_.add(Counter::kCommitsOutOfMemory); break;
    default: metrics_.add(Counter::kCommitsFailed); break;
  }
  SQLIO_TEST_POINT("transaction.transaction_manager.commit.finished");  // published if ok
  return outcome;
}

// Called with commit_mutex_ held.
Status TransactionManager::validate_and_install(Transaction& txn, Timestamp snapshot) {
  if (log_ != nullptr && failed()) return kLogFailed;  // failed while this commit waited for the mutex
  if (log_closed_ && txn.has_writes()) return kLogClosed;
  // GC reclaims only under the commit mutex, so if the snapshot has not
  // expired by now, everything step 3 compares with is still there.
  if (txn.has_writes() && txn.snapshot_.expired()) return kExpiredCommit;
  // A read-only transaction whose reads are validated still commits after
  // its snapshot expired (ADR-0001) — except where a durable table answers
  // with its base's version: once the horizon passed the snapshot, a chain
  // may have been collected after a newer version, so the base's version
  // no longer tells whether the key changed.
  const bool expired = txn.snapshot_.expired();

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

  metrics_.add(Counter::kReadSetEntriesValidated, txn.reads_.size());
  metrics_.add(Counter::kScanSetEntriesValidated, txn.scans_.size());

  // Step 1: every read of shared state is still current. A newest version
  // with CTS kNoTimestamp comes from a durable table's base after its chain
  // was collected: it is the version read, unchanged (a newer one would
  // still have its chain).
  for (const Transaction::ReadEntry& read : txn.reads_) {
    const VersionInfo newest = read.table->newest_accepted(read.key);
    if (!newest.error.ok()) return newest.error;
    if (expired && read.table->durable() && newest.cts == kNoTimestamp) return kExpiredCommit;
    const bool same_version = newest.cts == read.cts || newest.cts == kNoTimestamp;
    const bool still_current = read.found ? newest.state == VersionState::kLive && same_version
                                          : newest.state != VersionState::kLive;
    if (!still_current) record_failure(read.table, read.key);
  }

  // Step 2: every scanned range still holds exactly what the scan saw.
  for (const Transaction::ScanEntry& scan : txn.scans_) {
    if (expired && scan.table->durable()) return kExpiredCommit;  // as for reads above
    const Result<bool> current = scan_still_current(txn, scan);
    if (!current.ok()) return current.status();
    if (!current.value()) other_failure = true;
  }

  // Step 3: no written key changed after the snapshot (for inserted keys,
  // this also catches another transaction inserting the same key).
  for (const auto& table_writes : txn.writes_) {
    for (const auto& write : table_writes.second) {
      const VersionInfo newest = table_writes.first->newest_accepted(write.first);
      if (!newest.error.ok()) return newest.error;
      if (newest.cts > snapshot) record_failure(table_writes.first, write.first);
    }
  }

  // Step 4: classify. CONSTRAINT only if every failure is about a key this
  // transaction inserted and each such key is live now.
  if (other_failure || !insert_failures.empty()) txn.conflict_ts_ = commit_counter_;
  if (other_failure) return kConflict;
  if (!insert_failures.empty()) {
    for (const auto& failure : insert_failures) {
      const VersionInfo newest = failure.first->newest_accepted(*failure.second);
      if (!newest.error.ok()) return newest.error;
      if (newest.state != VersionState::kLive) return kConflict;  // e.g. inserted and deleted again concurrently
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
  // With durable tables this also writes the bases (pending until the
  // commit is durable); any failure, a std::bad_alloc included, drops every
  // table's pending changes, so nothing of a commit without a timestamp
  // stays in a base.
  // Each durable table's exclusive latch is held from its prepare until all
  // are prepared or abandoned: readers of a table never walk base pages that
  // an abandon drops. Taken in TableOrder (ascending id). The only other
  // holder of two is the catalog's prepare (id 1, the lowest), which marks a
  // table it drops under that table's latch: ascending too, so this cannot
  // deadlock (INV-07).
  std::vector<std::unique_lock<SharedLatch>> held;
  held.reserve(txn.writes_.size());  // before anything is pending
  // Only the bases this commit began are abandoned: one it did not begin
  // (an empty write set, or a begin not reached) may still hold what it
  // needs to undo nothing but an earlier, successful commit.
  std::size_t begun_bases = 0;
  const auto abandon_all = [&txn, &begun_bases]() noexcept {
    std::size_t left = begun_bases;
    for (const auto& written : txn.writes_) {
      if (left == 0) break;
      if (written.second.empty()) continue;
      written.first->abandon_base();
      --left;
    }
  };
  try {
    for (const auto& table_writes : txn.writes_) {
      if (table_writes.second.empty()) continue;
      // A refusal leaves everything as it is: nothing of this commit is
      // pending yet, and what is pending belongs to an earlier one.
      const Status begun = table_writes.first->begin_commit();
      if (!begun.ok()) return begun;
      ++begun_bases;
    }
    for (const auto& table_writes : txn.writes_) {
      if (table_writes.second.empty()) continue;
      held.emplace_back();  // within the reserved capacity: cannot throw
      table_writes.first->inserted_up_to(txn.largest_inserted_rowid(table_writes.first));
      const Status prepared = table_writes.first->prepare_install(table_writes.second, &held.back());
      if (!prepared.ok()) {
        SQLIO_TEST_POINT("transaction.transaction_manager.commit.prepare_failed");
        abandon_all();
        return prepared;
      }
    }
  } catch (...) {
    abandon_all();
    throw;
  }
  held.clear();  // prepared: the pending changes stay, readers may go on

  // Inside the commit mutex: a handler must not begin a commit itself.
  SQLIO_TEST_POINT("transaction.transaction_manager.commit.validated");

  install_and_publish(txn);
  if (log_ != nullptr) {
    // In commit-timestamp order, as the critical section orders commits.
    // From here the commit has a timestamp and installed versions: any
    // failure, an exception included, leaves its outcome unknown.
    Status appended = Status::Ok();
    try {
      appended = log_->append();
    } catch (...) {
      appended = kOutcomeUnknown;
    }
    if (!appended.ok()) {
      failed_.store(true, std::memory_order_release);
      return kOutcomeUnknown;
    }
  }
  return Status::Ok();
}

// Outside the critical section, so that other commits append meanwhile
// and one sync covers several of them (group commit).
Status TransactionManager::make_durable_and_publish(Transaction& txn) {
  if (txn.commit_ts_ == kNoTimestamp) {
    // A validated read-only transaction is serialized after the newest
    // accepted commit, which may not be durable yet: it waits until that is
    // published (or the log fails), so it never reports state a crash could
    // take back.
    return txn.wait_durable(txn.serialized_at_);
  }
  SQLIO_TEST_POINT("transaction.transaction_manager.make_durable.before_sync");
  Status synced = Status::Ok();
  try {
    synced = log_->sync();
  } catch (...) {
    synced = kOutcomeUnknown;  // durable or not: unknown, as for a failed sync
  }
  if (!synced.ok()) {
    failed_.store(true, std::memory_order_release);
    return kOutcomeUnknown;
  }
  // Everything appended before this commit is durable too: publishing up
  // to its timestamp makes no non-durable commit visible.
  snapshots_.publish_at_least(txn.commit_ts_);
  // The commit is durable and visible: nothing from here may fail it (a
  // checkpoint that fails, or throws, is tried again later).
  try {
    if (log_->checkpoint_due()) {
      // Checked again inside: several committers may have found it due.
      (void)run_exclusive([this] { return log_->checkpoint_due() ? log_->checkpoint() : Status::Ok(); });
    }
  } catch (...) {
  }
  return Status::Ok();
}

Status Transaction::wait_durable(Timestamp cts) const {
  const Result<bool> published = manager_->wait_published(cts, wait_deadline_);
  if (!published.ok()) return published.status();
  return published.value() ? Status::Ok() : kWaitTimedOut;
}

Result<bool> TransactionManager::wait_published(Timestamp cts, std::chrono::steady_clock::time_point deadline) {
  if (log_ == nullptr) return true;
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    const auto slice = deadline - now < std::chrono::milliseconds(20) ? deadline : now + std::chrono::milliseconds(20);
    if (snapshots_.wait_visible(cts, slice)) return true;
    if (failed()) return kLogFailed;
    if (std::chrono::steady_clock::now() >= deadline) return false;
  }
}

Status TransactionManager::run_exclusive(const std::function<Status()>& fn) {
  std::lock_guard<std::mutex> guard(commit_mutex_);
  return fn();
}

void TransactionManager::close_log() {
  std::unique_lock<std::mutex> lock(commit_mutex_);
  log_closed_ = true;
  log_idle_.wait(lock, [this] { return log_users_ == 0; });
}

// Re-scans `scan.covered` at the newest accepted state and compares the live
// (key, CTS) pairs with the recorded ones. Keys the transaction wrote are
// removed from both sides (at commit time, since writes may follow the scan);
// concurrent changes to them are caught by step 3.
Result<bool> TransactionManager::scan_still_current(const Transaction& txn,
                                                    const Transaction::ScanEntry& scan) {
  SQLIO_TEST_POINT("transaction.transaction_manager.scan_still_current");
  const StagedWrites* own = txn.own_writes(scan.table);
  auto not_own = [own](const std::string& key) { return own == nullptr || own->find(key) == nullptr; };

  std::vector<std::pair<std::string, Timestamp>> recorded;
  for (const auto& pair : scan.visited) {
    if (not_own(pair.first)) recorded.push_back(pair);
  }

  // A table a later commit dropped holds nothing the scan saw: a conflict
  // with that commit (SQL spec §4), not an error of this one.
  if (scan.table->dropped()) return false;
  std::vector<std::pair<std::string, Timestamp>> current;
  KeyRange range = scan.covered;
  for (;;) {
    const VersionedTable::ScanBatch batch = scan.table->scan(range, kNewestTimestamp, 256);
    if (!batch.error.ok()) return batch.error;
    for (const auto& row : batch.rows) {
      if (not_own(row.key)) current.emplace_back(row.key, row.cts);
    }
    if (current.size() > recorded.size()) return false;  // stop early: already different
    if (!batch.more) break;
    range = range.resume_after(batch.resume_key);
  }
  // Same keys, and per key the same version; CTS kNoTimestamp now means a
  // durable base's version whose chain was collected: the one recorded.
  if (current.size() != recorded.size()) return false;
  for (std::size_t i = 0; i < current.size(); ++i) {
    if (current[i].first != recorded[i].first) return false;
    if (current[i].second != recorded[i].second && current[i].second != kNoTimestamp) return false;
  }
  return true;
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
  // Without a commit log, visible before commit() returns; with one, after
  // the commit is durable (make_durable_and_publish).
  if (log_ == nullptr) snapshots_.publish(cts);
}

// --- Garbage collection --------------------------------------------------------

Timestamp TransactionManager::oldest_snapshot_lag() const {
  const std::optional<Timestamp> oldest = snapshots_.oldest();
  const Timestamp visible = snapshots_.visible_ts();
  return oldest.has_value() && *oldest < visible ? visible - *oldest : 0;
}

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
  metrics_.add(Counter::kGcRuns);
  metrics_.add(Counter::kVersionsReclaimed, stats.versions_freed);
  metrics_.add(Counter::kRegistrationsExpired, stats.registrations_expired);
  return stats;
}

void TransactionManager::collect_pass(const std::vector<VersionedTable*>& tables,
                                      std::size_t keys_per_batch, GcStats& stats) {
  // Computed under the registry mutex: no snapshot being taken is missed,
  // and every snapshot taken later is at visible_ts >= horizon (INV-05).
  const Timestamp horizon = snapshots_.horizon();
  stats.horizon = horizon;
  SQLIO_TEST_POINT("transaction.transaction_manager.collect_garbage.horizon");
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
      SQLIO_TEST_POINT("transaction.transaction_manager.collect_garbage.between_batches");
    }
    stats.old_version_bytes += table->old_version_bytes();
  }
}

// --- Cursor ------------------------------------------------------------------

Cursor::~Cursor() { close(); }

void Cursor::close() noexcept {
  if (state_ == State::kAttached) txn_->detach_cursor(this);
  end(State::kClosed);
}

void Cursor::end(State state) noexcept {
  state_ = state;
  txn_ = nullptr;
  registration_.release();
  frozen_.clear();  // cannot allocate (unlike assigning a new map)
}

void Cursor::advance(const VersionedTable::ScanBatch& batch) {
  if (batch.more) {
    remaining_ = remaining_.resume_after(batch.resume_key);
    return;
  }
  if (state_ == State::kAttached) {
    drained_ = true;  // kept registered until its transaction ends (see drained_)
    return;
  }
  end(State::kExhausted);  // releases the registration
}

void Cursor::restart(KeyRange range) {
  if (state_ != State::kDetached) return;
  remaining_ = std::move(range);
  drained_ = false;
}

Result<VersionedTable::ScanBatch> Cursor::next(std::size_t max_rows) {
  switch (state_) {
    case State::kExhausted:
      return VersionedTable::ScanBatch();
    case State::kClosed:
      return kCursorClosed;
    case State::kAborted:
      return kCursorRolledBack;
    case State::kExpired:
      metrics_->add(Counter::kReadsTooOld);
      return kSnapshotTooOld;
    case State::kAttached: {
      if (drained_) return VersionedTable::ScanBatch();
      Result<VersionedTable::ScanBatch> batch = txn_->scan(*table_, remaining_, max_rows);
      if (batch.ok()) advance(batch.value());
      return batch;
    }
    case State::kDetached:
      if (drained_) {  // read to its end before a rollback, and not restarted
        end(State::kExhausted);
        return VersionedTable::ScanBatch();
      }
      break;
  }
  // After commit: the snapshot overlaid with the frozen copy of our writes.
  VersionedTable::ScanBatch batch = scan_committed(*table_, remaining_, registration_.timestamp(), max_rows,
                                                  registration_.expiry_flag(), &frozen_);
  if (!batch.error.ok()) {
    if (batch.error.code() == StatusCode::kSnapshotTooOld) {  // a table a later commit dropped
      end(State::kExpired);
      metrics_->add(Counter::kReadsTooOld);
    }
    return batch.error;
  }
  if (batch.expired) {
    end(State::kExpired);  // frees the frozen copy; later calls fail the same way
    metrics_->add(Counter::kReadsTooOld);
    return kSnapshotTooOld;
  }
  batch.rows = overlay(std::move(batch.rows), covered_part(remaining_, batch), &frozen_);
  advance(batch);
  return batch;
}

}  // namespace sqlio
