#ifndef SQLITE_MT_STORAGE_VERSIONED_TABLE_H
#define SQLITE_MT_STORAGE_VERSIONED_TABLE_H

#include "core/latch.h"
#include "storage/key_range.h"
#include "storage/rowid.h"
#include "storage/staged_writes.h"
#include "storage/table_base.h"
#include "core/status.h"
#include "storage/timestamp.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sqlite_mt {

// Result of a snapshot read. `cts` is the commit timestamp of the version
// that decided the result: of the live version, of a tombstone, or
// kNoTimestamp if no version existed at the snapshot. Transactions record
// (key, cts or absent) in their read set (ADR-0001 "Execution"), except
// when `from_own_writes` is set: a value from the transaction's own staged
// writes is not a read of shared state (commit step 3 covers those keys).
struct Lookup {
  bool found = false;
  std::string value;
  Timestamp cts = kNoTimestamp;
  bool from_own_writes = false;
  // The reader's snapshot had expired (SNAPSHOT_TOO_OLD); nothing else is
  // set. See VersionedTable::get.
  bool expired = false;
  // Reading the durable base failed (I/O, CORRUPT); nothing else is set.
  Status error;
};

enum class VersionState { kAbsent, kTombstone, kLive };

// Identifies a table for ordering commits (ADR-0001 lock order); planned
// for WAL records too. Durable tables (M3-12) are to use an id derived from
// the SQLite root page, which must stay unique within a transaction (see
// the M3-12 roadmap row); tables made without one get a process-wide unique
// id at or above kFirstAutoTableId, above every page number.
using TableId = std::uint64_t;
inline constexpr TableId kFirstAutoTableId = TableId{1} << 32;

// The newest accepted version of a key, used by commit validation.
// A version read from a durable base has CTS kNoTimestamp: it is older
// than every snapshot that can still read (its chain was collected, or the
// key was never written since the table was opened).
struct VersionInfo {
  VersionState state = VersionState::kAbsent;
  Timestamp cts = kNoTimestamp;
  Status error;  // reading the durable base failed; nothing else is set
};

// One table with multi-version rows (roadmap M2-2, ADR-0001, ADR-0002 M2).
// Each key has a chain of versions, each with its commit timestamp, holding
// a value or a tombstone. A reader at snapshot S sees, per key, the newest
// version with CTS <= S, so commits after S are invisible to it (INV-01).
//
// Thread-safe. Every call holds the table's writer-preferring latch only for
// its own duration and returns copies (INV-06). install() is called inside
// the commit critical section; only collect() changes the table otherwise.
// Old versions are kept until collect() reclaims those that no snapshot at
// or after the GC horizon can see (roadmap M2-8, ADR-0001 "Garbage
// collection").
//
// Reads take an optional expiry flag (Snapshot::expiry_flag()). It is
// checked after the shared latch is taken: garbage collection reclaims only
// under the exclusive latch and only after setting the flag, so a reader
// either sees the flag or reads versions that are still there. An expired
// read returns `expired` and no data, never wrong rows.
// A table owned through a std::shared_ptr (a database's tables) can be kept
// alive by those who use it (transactions, cursors) after its owner lets
// it go (enable_shared_from_this; a table owned otherwise is not).
class VersionedTable : public std::enable_shared_from_this<VersionedTable> {
 public:
  VersionedTable();                    // a unique automatic id
  // A durable table (M3-12): `base` holds the latest committed version of
  // every key; chains hold only keys written since (or still needed by a
  // snapshot). A unique automatic id: never derived from a root page, which
  // SQLite may reuse within one transaction.
  explicit VersionedTable(std::unique_ptr<TableBase> base);
  // `id` must be in [1, kFirstAutoTableId) and unique among the tables one
  // transaction uses.
  explicit VersionedTable(TableId id);
  // A durable table with an explicit id in [1, kFirstAutoTableId): the
  // catalog's (M4-5), which must come before every table it creates or
  // drops in a commit's order of tables.
  VersionedTable(std::unique_ptr<TableBase> base, TableId id);
  VersionedTable(const VersionedTable&) = delete;
  VersionedTable& operator=(const VersionedTable&) = delete;

  TableId id() const noexcept { return id_; }

  // Runs `update` on the durable base under the exclusive latch, so no read
  // sees it half done (for a catalog entry committed outside transactions,
  // M4-4). A key that has a chain keeps reading its chain. Nothing without
  // a base.
  void update_base(const std::function<void(TableBase&)>& update);

  // The table was dropped by a commit (M4-5, owner decision of 2026-12-21):
  // its pages are freed, so from now on every read fails as an expired
  // snapshot does (SNAPSHOT_TOO_OLD), and commit validation sees each key
  // as changed. Set under the exclusive latch, before the pages are freed:
  // a read either finished before or sees the flag.
  void set_dropped();
  // Undoes set_dropped() for a commit that failed, once its changes to the
  // file are discarded. Takes no latch: the failing commit may hold this
  // table's (prepare_install hands it over), and a read that starts now
  // finds the pages as they were.
  void undo_dropped() noexcept;
  bool dropped() const noexcept { return dropped_.load(std::memory_order_acquire); }

  // The durable base, or nullptr (for the catalog's DDL, M4-5).
  TableBase* base() noexcept { return base_.get(); }

  struct Row {
    std::string key;
    std::string value;
    Timestamp cts;
  };
  // A batch examines at most `max_rows + kExtraVisitsPerBatch` entries, so
  // tombstones and versions newer than the snapshot cannot keep the latch
  // held for long (INV-06). A batch may therefore hold fewer rows than asked,
  // even none, while `more` is true.
  static constexpr std::size_t kExtraVisitsPerBatch = 256;

  struct ScanBatch {
    std::vector<Row> rows;
    // false: the range has no further visible rows. true: continue with
    // range.resume_after(resume_key).
    bool more = false;
    // When `more` is true: the last key the batch covers (the last examined,
    // or for a descending batch cut by the transaction's own inserts, the
    // last of those it took; the next batch starts past it).
    std::string resume_key;
    std::size_t visited = 0;  // entries examined; for tests and diagnostics
    bool expired = false;     // the snapshot had expired; nothing else is set
    Status error;             // reading the durable base failed; nothing else is set
  };

  // One batch of collect().
  struct CollectBatch {
    bool more = false;        // continue with resume_after = resume_key
    std::string resume_key;   // the last key examined, when `more` is true
    std::size_t keys_visited = 0;
    std::size_t versions_freed = 0;
    std::size_t bytes_freed = 0;  // as counted by old_version_bytes()
  };

  Lookup get(std::string_view key, Timestamp snapshot,
             const std::atomic<bool>* expired = nullptr) const;

  // The same, but the caller's own staged writes are seen first
  // (read-your-own-writes, FR-TX-07). An expired snapshot fails here too.
  Lookup get(std::string_view key, Timestamp snapshot, const StagedWrites& own,
             const std::atomic<bool>* expired = nullptr) const;

  // Up to `max_rows` (> 0) live rows of `range` visible at `snapshot`, in scan
  // order, each with the CTS of its visible version. Own staged writes are
  // not overlaid here; Transaction::scan does that.
  ScanBatch scan(const KeyRange& range, Timestamp snapshot, std::size_t max_rows,
                 const std::atomic<bool>* expired = nullptr) const;

  // The newest version regardless of snapshots, including versions accepted
  // but not yet visible to new snapshots.
  VersionInfo newest_accepted(std::string_view key) const;

  // Installing a commit is split so that nothing can fail once a commit
  // timestamp is assigned (a half-installed commit would later become
  // visible):
  // - prepare_install() allocates everything installing `writes` needs (a
  //   chain per key, room for one more version). It may throw
  //   std::bad_alloc; the table then only holds unused capacity.
  // - install_prepared(writes, cts) moves the values in and cannot fail.
  //   `cts` must be greater than the CTS of every existing version of each
  //   key (commits are installed in CTS order), and nothing else may change
  //   the table between the two calls (both run inside the commit critical
  //   section; garbage collection must not shrink chains concurrently).
  // With a durable base, prepare_install also seeds a chain with the base's
  // value for each key that has none, and applies the writes to the base;
  // either may fail (I/O, CORRUPT, MISUSE for a value that is not a record):
  // then the caller abandons the base's pending changes (abandon_base) and
  // the commit fails before getting a timestamp. With `keep_latch`, a
  // durable table's exclusive latch is moved there instead of released
  // (also when it fails or throws): the caller holds it until the commit's
  // pending base changes are either kept or abandoned, so that no reader is
  // inside pages an abandon drops (an in-memory table leaves it empty).
  Status prepare_install(const StagedWrites& writes, std::unique_lock<SharedLatch>* keep_latch = nullptr);
  Status begin_commit();  // TableBase::begin_commit; OK without a base
  void inserted_up_to(std::int64_t rowid) noexcept {  // TableBase::inserted_up_to
    if (base_ != nullptr) base_->inserted_up_to(rowid);
  }
  void abandon_base() noexcept;
  bool durable() const noexcept { return base_ != nullptr; }
  void install_prepared(StagedWrites&& writes, Timestamp cts) noexcept;

  // prepare_install + install_prepared with a copy of `writes`; for tests and simple
  // callers outside a commit.
  void install(const StagedWrites& writes, Timestamp cts);

  // Reclaims what no snapshot at or after `horizon` can see, for at most
  // `max_keys` (> 0) keys after `resume_after` (from the first key if
  // nullopt), under the exclusive latch: in each chain, every version older
  // than the newest one with CTS <= horizon; then a key whose only version
  // is a tombstone with CTS <= horizon (or that has no version) is removed.
  // Commit validation is unaffected: the newest version of a key is kept
  // unless it is such a tombstone, which reads the same as an absent key.
  // The caller guarantees that no snapshot older than `horizon` will read
  // again (ADR-0001: horizon from the registry, expired snapshots fail) and
  // that no commit is between prepare_install and install_prepared.
  CollectBatch collect(Timestamp horizon, const std::optional<std::string>& resume_after,
                       std::size_t max_keys);

  // Memory held by versions that are not the newest of their key: the size
  // of each value plus a fixed overhead per version. The long-reader memory
  // limit is checked against the sum over tables.
  std::size_t old_version_bytes() const;

  // Number of versions kept for `key`; for tests and diagnostics.
  std::size_t version_count(std::string_view key) const;
  // Number of keys with a chain (live, deleted or not yet collected).
  std::size_t key_count() const;

  // The table's row id counter (outside transactions and latches).
  RowidCounter& rowids() noexcept { return rowids_; }

 private:
  struct Version {
    Timestamp cts;
    std::optional<std::string> value;  // nullopt: tombstone
  };
  using Chain = std::vector<Version>;  // oldest first; the newest is back()
  Status prepare_locked(const StagedWrites& writes);  // with the exclusive latch
  template <class Iterator>
  ScanBatch scan_with_base(const KeyRange& range, Timestamp snapshot, std::size_t max_rows,
                           Iterator it, Iterator last) const;

  // The newest version with cts <= snapshot, or nullptr.
  static const Version* visible(const Chain& chain, Timestamp snapshot);
  static std::size_t cost(const Version& version) noexcept;

  // A key's chain, or nullptr; with a durable base, a missing chain means
  // the base's value, visible to every snapshot.
  Lookup base_lookup(std::string_view key) const;  // under the latch

  const TableId id_;
  std::unique_ptr<TableBase> base_;
  mutable SharedLatch latch_;
  std::map<std::string, Chain, std::less<>> rows_;
  std::size_t old_version_bytes_ = 0;  // guarded by latch_
  std::atomic<bool> dropped_{false};  // set under latch_ (see set_dropped)
  RowidCounter rowids_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_VERSIONED_TABLE_H
