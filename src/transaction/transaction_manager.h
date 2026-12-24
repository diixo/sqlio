#ifndef SQLIO_TRANSACTION_TRANSACTION_MANAGER_H
#define SQLIO_TRANSACTION_TRANSACTION_MANAGER_H

#include "core/metrics.h"
#include "core/result.h"
#include "core/status.h"
#include "storage/staged_writes.h"
#include "storage/timestamp.h"
#include "storage/versioned_table.h"
#include "transaction/commit_log.h"
#include "transaction/snapshot_registry.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <optional>
#include <vector>

namespace sqlio {

class Cursor;
class TransactionManager;

// Orders the tables of a transaction by id, never by address, so that
// validation, installation and (from M3) WAL records follow the same order
// in every run and every process.
struct TableOrder {
  bool operator()(const VersionedTable* a, const VersionedTable* b) const noexcept {
    return a->id() < b->id();
  }
};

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
  // Destroying an active transaction rolls it back implicitly; its open
  // cursors then fail with kMisuse.
  ~Transaction();

  Timestamp snapshot() const noexcept { return snapshot_.timestamp(); }
  bool active() const noexcept { return state_ == State::kActive; }
  bool committed() const noexcept { return state_ == State::kCommitted; }
  // Begun with TransactionManager::begin_exclusive (ADR-0008).
  bool exclusive() const noexcept { return exclusive_; }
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

  // After a commit failed validation (kConflict, or kConstraint for a lost
  // insert race): the newest commit accepted when it failed, which is at or
  // after every commit it conflicted with. A retry waits until this is
  // visible, so its new snapshot sees them (ADR-0001 "Conflicts in
  // autocommit statements"). kNoTimestamp otherwise.
  Timestamp conflict_timestamp() const noexcept { return conflict_ts_; }

  // Bounds the waits for a commit to become durable that this transaction's
  // operations and its commit do (an insert finding a key from a commit not
  // yet durable, a lost insert race, a validated read-only commit): at the
  // deadline they fail with BUSY_TIMEOUT. Connection sets it from its
  // statement timeout; no deadline by default.
  void set_wait_deadline(std::chrono::steady_clock::time_point deadline) noexcept { wait_deadline_ = deadline; }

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

  // Forgets this transaction's writes to `table` (DROP TABLE of a table it
  // wrote, M4-5: the dropped table's pages are freed at commit, so nothing
  // may be written to them).
  void discard_writes(VersionedTable& table);
  // A statement's own changes (docs/sql/spec.md §2.6, roadmap M4-7): from
  // begin_statement() the transaction remembers what each write replaced,
  // so rollback_statement() takes back exactly the writes since then and
  // the transaction stays active with the earlier ones; end_statement()
  // keeps them. The reads the statement recorded stay recorded (a commit
  // may then conflict on a row the failed statement only looked at). Row
  // ids it allocated are not given back. Statements do not nest. If memory
  // runs out during rollback_statement(), the exception propagates and the
  // transaction keeps no writes: its commit fails with kNoMemory.
  void begin_statement();
  void end_statement() noexcept;
  void rollback_statement();

  // Inserts with the next implicit row id from the table's counter (keys are
  // encode_rowid(id)); ids already live are skipped. Returns the id. Once
  // the counter is exhausted (INT64_MAX taken), `random_when_full` (a table
  // without AUTOINCREMENT) tries up to 100 random ids from 1 to 2^62, as
  // SQLite's OP_NewRowid does, before FULL.
  Result<std::int64_t> insert_with_new_rowid(VersionedTable& table, std::string value,
                                             bool random_when_full = false);

  // Inserts with an explicit row id; the counter moves past it.
  // `counts_for_sequence` false for a row an UPDATE moves (see below).
  Status insert_with_rowid(VersionedTable& table, std::int64_t rowid, std::string value,
                           bool counts_for_sequence = true);

  // The largest row id each table had inserted by insert_with_new_rowid and
  // insert_with_rowid (the rows an INSERT inserts; not a row an UPDATE
  // moves, nor a raw key from insert()): at commit it goes to the table's
  // base (TableBase::inserted_up_to, for sqlite_sequence). Within a
  // statement a row counts once the statement ends; rollback_statement
  // drops it.
  std::int64_t largest_inserted_rowid(VersionedTable* table) const noexcept;

  // One batch of a range scan at the snapshot, with this transaction's own
  // writes in the batch's covered part laid over it (FR-TX-07): own inserts
  // and updates appear (with CTS kNoTimestamp), own deletes are hidden. A
  // batch can hold more than `max_rows` rows when own inserts add some.
  // Continue with range.resume_after(batch.resume_key) while batch.more.
  //
  // Each batch records its covered range and the committed (key, CTS) pairs
  // visible in it (tombstones and invisible versions are not recorded: a key
  // that becomes live later shows up as added). If rows remain, the covered
  // range ends (a descending range: starts) at the batch's resume key,
  // inclusive, else at the range's own bound, so a scan stopped early
  // (LIMIT) covers only what it looked at. kSnapshotTooOld once the snapshot has
  // expired (checked for every batch).
  Result<VersionedTable::ScanBatch> scan(VersionedTable& table, const KeyRange& range,
                                         std::size_t max_rows);

  // Opens a cursor over `range` (ADR-0001 "Statements and cursors"); see
  // Cursor. kSnapshotTooOld if the snapshot has expired.
  Result<std::unique_ptr<Cursor>> open_cursor(VersionedTable& table, KeyRange range);

  // The tables this transaction has written, in the order commit validates
  // and installs them (ascending table id); for tests and diagnostics.
  std::vector<const VersionedTable*> written_tables() const;

  // Keeps `table` alive until the transaction ends, as using it does (for
  // a table it created and has not used yet: Database::create_table).
  void hold(const VersionedTable& table);

 private:
  friend class Cursor;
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

  Transaction(Snapshot snapshot, Metrics* metrics, TransactionManager* manager)
      : snapshot_(std::move(snapshot)), metrics_(metrics), manager_(manager) {}
  Status too_old() const;  // counts and returns kSnapshotTooOld
  Status too_old(Status status) const;  // counts a SNAPSHOT_TOO_OLD and returns `status`
  // scan() without counting an expiry (for the commit-time extension, whose
  // failure is counted as the commit's outcome).
  Result<VersionedTable::ScanBatch> scan_uncounted(VersionedTable& table, const KeyRange& range,
                                                   std::size_t max_rows);
  const StagedWrites* own_writes(const VersionedTable* table) const;

 public:
  // Whether it has written to the table (staged writes, not yet committed).
  bool wrote(const VersionedTable& table) const {
    const StagedWrites* own = own_writes(&table);
    return own != nullptr && own->size() > 0;  // a statement rollback may leave it empty
  }

 private:
  bool has_writes() const;
  void check_active() const;

  Snapshot snapshot_;
  Metrics* metrics_;
  TransactionManager* manager_;  // for waits on durability (M3-12b)
  State state_ = State::kActive;
  Timestamp commit_ts_ = kNoTimestamp;
  Timestamp serialized_at_ = kNoTimestamp;
  Timestamp conflict_ts_ = kNoTimestamp;
  std::chrono::steady_clock::time_point wait_deadline_ = std::chrono::steady_clock::time_point::max();
  // wait_published up to wait_deadline_: OK once published, BUSY_TIMEOUT at
  // the deadline, IO_ERROR if the log failed.
  Status wait_durable(Timestamp cts) const;
  // Set when the transaction learned something newer than its snapshot
  // (a failed insert on a key committed after it); then even a read-only
  // commit must validate its reads.
  bool observed_beyond_snapshot_ = false;
  bool exclusive_ = false;  // holds the exclusive-writer token while active
  std::vector<ReadEntry> reads_;
  std::vector<ScanEntry> scans_;
  std::map<VersionedTable*, StagedWrites, TableOrder> writes_;
  // Keys written by insert() (and not deleted since), per table.
  std::map<VersionedTable*, std::set<std::string, std::less<>>, TableOrder> inserts_;
  void note_inserted_rowid(VersionedTable& table, std::int64_t rowid);
  // largest_inserted_rowid: per table, of ended statements and of the running one.
  std::map<VersionedTable*, std::int64_t, TableOrder> inserted_rowids_;
  std::map<VersionedTable*, std::int64_t, TableOrder> statement_inserted_rowids_;
  // While a statement runs: what each of its writes replaced, oldest first.
  struct Undo {
    VersionedTable* table;
    std::string key;
    bool was_staged;                 // the key had a staged write...
    std::optional<std::string> old;  // ...this one (empty: a staged delete)
    bool was_inserted;               // it was in inserts_
  };
  bool in_statement_ = false;
  std::vector<Undo> undo_;
  bool broken_ = false;  // a statement's rollback failed: commit refuses
  void undo_statement();
  // Remembers `key`'s staged state before a write changes it, in a statement.
  void remember(VersionedTable& table, const std::string& key);
  // Every table the transaction used, by id; each operation registers its
  // table first and aborts if another table with the same id is there.
  std::map<TableId, const VersionedTable*> tables_;
  void use_table(const VersionedTable& table);
  // A table this transaction used stays alive while the transaction runs
  // (one its database owns through a shared_ptr; see VersionedTable).
  std::vector<std::shared_ptr<const VersionedTable>> kept_tables_;
  // The entries for `table`, created if needed (use_table already ran).
  StagedWrites& writes_for(VersionedTable& table);
  std::set<std::string, std::less<>>& inserts_for(VersionedTable& table);
  // Open cursors still reading through this transaction (not exhausted,
  // closed or destroyed).
  std::vector<Cursor*> cursors_;
  void detach_cursor(Cursor* cursor) noexcept;
  // Commit of a validated transaction: every open cursor's unread range is
  // read at the snapshot and recorded in the scan set (so step 2 validates
  // it), and a copy of this transaction's writes in that range is made for
  // each cursor, in the order of cursors_.
  Status extend_open_cursors(std::vector<StagedWrites>& frozen);
  bool inserted(const VersionedTable* table, std::string_view key) const;
  Status insert_key(VersionedTable& table, std::string key, std::string value,
                    bool record_existing);
};

// An open range scan of a transaction: a statement or cursor (roadmap
// M2-8b, ADR-0001 "Statements and cursors"). It holds its own registration
// of the transaction's snapshot until it is exhausted or closed, so it may
// keep reading after the transaction commits (Python's sqlite3 allows
// conn.commit() before cur.fetchall()).
//
// While the transaction is active, next() reads through Transaction::scan:
// own writes are overlaid and every batch is recorded for validation. When
// a validated transaction (one with writes, or one that observed newer
// state) commits, the cursor's unread range joins the scan set, so a
// concurrent change to rows it has not read yet makes the commit conflict,
// and the cursor keeps a frozen copy of the transaction's writes in that
// range. After commit it reads its snapshot overlaid with that copy, which
// is the state at the transaction's commit point, own writes included. A
// cursor of a read-only transaction simply keeps reading its snapshot.
//
// If the transaction rolls back (explicitly, by a failed commit or by being
// destroyed while active), next() fails with kMisuse; so it does after
// close(). An expired snapshot gives kSnapshotTooOld; after commit the
// cursor then ends and frees its frozen copy (the copy is not counted by
// the GC memory limit, and lives until then). An expired cursor of a
// transaction without writes does not fail that transaction's commit: it
// is ended instead, since a read-only transaction still commits after
// expiry. Used by one thread at
// a time; while its transaction is active, by the transaction's thread. It
// must not outlive its table or its TransactionManager; it may outlive its
// transaction.
class Cursor {
 public:
  Cursor(const Cursor&) = delete;
  Cursor& operator=(const Cursor&) = delete;
  ~Cursor();

  // The next batch, as Transaction::scan describes. Once the range is
  // exhausted the registration is released and further calls return an
  // empty batch with `more` false.
  Result<VersionedTable::ScanBatch> next(std::size_t max_rows);

  bool exhausted() const noexcept { return state_ == State::kExhausted || drained_; }
  // How many rollbacks that kept reads it has been through (0 or 1): rows a
  // reader buffered before one may hold the transaction's own writes, so it
  // drops them and restarts the cursor after the last row it returned (M5-6).
  std::uint64_t rollbacks() const noexcept { return rollbacks_; }
  // After such a rollback: read `range` (the unread rest, as the reader
  // knows it) from the snapshot. Nothing in any other state.
  void restart(KeyRange range);
  // Releases the registration; harmless when repeated.
  void close() noexcept;

 private:
  friend class Transaction;
  friend class TransactionManager;
  enum class State { kAttached, kDetached, kExhausted, kClosed, kAborted, kExpired };

  Cursor(Transaction* txn, VersionedTable* table, KeyRange range, Snapshot registration,
         Metrics* metrics)
      : txn_(txn), table_(table), remaining_(std::move(range)),
        registration_(std::move(registration)), metrics_(metrics) {}
  void advance(const VersionedTable::ScanBatch& batch);
  void end(State state) noexcept;

  State state_ = State::kAttached;
  // Its last batch came while attached: no more rows, but the registration is
  // kept until the transaction ends, so a rollback that keeps reads can still
  // read the snapshot for rows a reader buffered and must drop.
  bool drained_ = false;
  std::uint64_t rollbacks_ = 0;
  Transaction* txn_;  // while attached
  VersionedTable* table_;
  std::shared_ptr<const VersionedTable> kept_;  // the table, alive while the cursor is (see VersionedTable)
  KeyRange remaining_;
  Snapshot registration_;
  StagedWrites frozen_;  // after commit: own writes in the unread range
  Metrics* metrics_;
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
  // Commits go through `log` (M3-12b): appended in the critical section,
  // made durable after it (group commit), and only then published and
  // acknowledged. A failed append or sync leaves the outcome unknown
  // (COMMIT_OUTCOME_UNKNOWN) and every later commit with writes fails with
  // IO_ERROR until the database is reopened. `log` must outlive the manager.
  explicit TransactionManager(CommitLog* log) : log_(log) {}
  TransactionManager(const TransactionManager&) = delete;
  TransactionManager& operator=(const TransactionManager&) = delete;

  std::unique_ptr<Transaction> begin();

  // An exclusive transaction (ADR-0008, BEGIN IMMEDIATE / EXCLUSIVE): it
  // takes the engine-wide exclusive-writer token, waiting while another
  // holds it (waiting BEGINs in arrival order, and ahead of commits with
  // writes that have not entered their critical section), then waits until
  // every commit accepted before is visible (durable) and only then takes
  // its snapshot. So no write is accepted under it: its commit never
  // reports CONFLICT. While it is active, a commit with writes of another
  // transaction waits for the token, up to that transaction's wait
  // deadline (then BUSY_TIMEOUT, the transaction staying active); reads and
  // read-only commits do not wait (nor while an exclusive BEGIN is
  // queued, which goes first). The token goes once its commit is accepted
  // (before the sync), or at rollback. BUSY_TIMEOUT at `deadline` (the
  // token given back), IO_ERROR if the log has failed or fails meanwhile.
  Result<std::unique_ptr<Transaction>> begin_exclusive(
      std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());
  Status commit(Transaction& txn);

  // Rolls back an active transaction. Rolling back one that a failed
  // commit already rolled back does nothing, so `if (!commit(t).ok())
  // rollback(t);` is safe; rolling back a committed one aborts.
  // `keep_reads`: its open cursors read on from their snapshots, without
  // the transaction's writes (SQLite 3.7.11+ trips only the write cursors at
  // a ROLLBACK that changed no schema, sqlite3RollbackAll); otherwise they
  // fail from their next fetch.
  void rollback(Transaction& txn, bool keep_reads = false);

  Timestamp visible_ts() const { return snapshots_.visible_ts(); }
  SnapshotRegistry& snapshots() { return snapshots_; }
  // Counters of this manager's transactions, garbage collection and the
  // connections using it (NFR-OBS-01).
  Metrics& metrics() noexcept { return metrics_; }
  const Metrics& metrics() const noexcept { return metrics_; }
  // How many commits the oldest active snapshot is behind visible_ts (0
  // without snapshots): the age the long-reader lag limit applies to.
  Timestamp oldest_snapshot_lag() const;

  // One garbage collection run over `tables`: expire snapshots over the
  // lag limit, reclaim at the horizon min(active snapshots, visible_ts),
  // then, while the memory limit is exceeded, expire the oldest snapshot
  // and reclaim again. Safe to call from any thread, also concurrently with
  // commits, readers and itself. May throw std::bad_alloc (nothing is lost:
  // a later run continues).
  GcStats collect_garbage(const std::vector<VersionedTable*>& tables,
                          const GcLimits& limits = GcLimits(),
                          std::size_t keys_per_batch = 256);

  // Runs `fn` inside the commit critical section, so no commit is between
  // its steps (DDL outside transactions, checkpoints).
  Status run_exclusive(const std::function<Status()>& fn);

  // A commit log failed: the outcome of a commit is unknown, nothing more
  // is committed until the database is reopened. mark_failed() records such
  // a failure found outside commits (e.g. DDL through run_exclusive).
  bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }
  void mark_failed() noexcept { failed_.store(true, std::memory_order_release); }

  // Before the commit log goes away (Database::close): commits that are
  // past the critical section but not yet durable finish first, and every
  // later commit with writes fails with MISUSE. Returns once none uses the log.
  void close_log();

  // With a commit log: waits until the commit `cts` is published (durable),
  // so that nothing a crash could take back is reported (INV-08): before a
  // CONSTRAINT that a not yet durable commit caused, and before an
  // autocommit retry. true once published; false at `deadline`; IO_ERROR
  // if the log fails meanwhile. Without a log: true at once.
  Result<bool> wait_published(Timestamp cts,
                              std::chrono::steady_clock::time_point deadline =
                                  std::chrono::steady_clock::time_point::max());

 private:
  void finish(Transaction& txn, Transaction::State state, bool keep_reads = false) noexcept;
  Status validate_and_install(Transaction& txn, Timestamp snapshot);
  static Result<bool> scan_still_current(const Transaction& txn, const Transaction::ScanEntry& scan);
  void install_and_publish(Transaction& txn) noexcept;
  Status make_durable_and_publish(Transaction& txn);  // outside the critical section
  CommitLog* const log_ = nullptr;
  std::atomic<bool> failed_{false};
  void collect_pass(const std::vector<VersionedTable*>& tables, std::size_t keys_per_batch,
                    GcStats& stats);

  Metrics metrics_;  // before snapshots_: transactions may count until the end
  SnapshotRegistry snapshots_;
  std::mutex commit_mutex_;
  Timestamp commit_counter_ = kNoTimestamp;  // guarded by commit_mutex_
  // Guarded by commit_mutex_: commits accepted but not yet through
  // make_durable_and_publish, and whether close_log() stopped new ones.
  std::size_t log_users_ = 0;
  bool log_closed_ = false;
  std::condition_variable log_idle_;
  // The exclusive-writer token (ADR-0008), guarded by commit_mutex_: taken
  // (by `token_`, or by a BEGIN still waiting for visibility), and the
  // tickets of the BEGINs waiting for it, in arrival order.
  bool token_taken_ = false;
  const Transaction* token_ = nullptr;
  std::deque<std::uint64_t> exclusive_queue_;
  std::uint64_t next_ticket_ = 0;
  std::condition_variable token_changed_;
  friend class Transaction;
  void release_token(const Transaction& txn) noexcept;
  Status commit_impl(Transaction& txn);
};

}  // namespace sqlio

#endif  // SQLIO_TRANSACTION_TRANSACTION_MANAGER_H
