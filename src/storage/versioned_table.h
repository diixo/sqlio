#ifndef SQLITE_MT_STORAGE_VERSIONED_TABLE_H
#define SQLITE_MT_STORAGE_VERSIONED_TABLE_H

#include "core/latch.h"
#include "storage/key_range.h"
#include "storage/rowid.h"
#include "storage/staged_writes.h"
#include "storage/timestamp.h"

#include <cstddef>
#include <functional>
#include <map>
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
};

enum class VersionState { kAbsent, kTombstone, kLive };

// The newest accepted version of a key, used by commit validation.
struct VersionInfo {
  VersionState state = VersionState::kAbsent;
  Timestamp cts = kNoTimestamp;
};

// One table with multi-version rows (roadmap M2-2, ADR-0001, ADR-0002 M2).
// Each key has a chain of versions, each with its commit timestamp, holding
// a value or a tombstone. A reader at snapshot S sees, per key, the newest
// version with CTS <= S, so commits after S are invisible to it (INV-01).
//
// Thread-safe. Every call holds the table's writer-preferring latch only for
// its own duration and returns copies (INV-06). install() is called inside
// the commit critical section; nothing else changes the table.
// Old versions are kept until garbage collection (roadmap M2-8).
class VersionedTable {
 public:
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
    std::string resume_key;  // the last key examined, when `more` is true
    std::size_t visited = 0;  // entries examined; for tests and diagnostics
  };

  Lookup get(std::string_view key, Timestamp snapshot) const;

  // The same, but the caller's own staged writes are seen first
  // (read-your-own-writes, FR-TX-07).
  Lookup get(std::string_view key, Timestamp snapshot, const StagedWrites& own) const;

  // Up to `max_rows` (> 0) live rows of `range` visible at `snapshot`, in key
  // order, each with the CTS of its visible version. Own staged writes are
  // not overlaid here; Transaction::scan does that.
  ScanBatch scan(const KeyRange& range, Timestamp snapshot, std::size_t max_rows) const;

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
  void prepare_install(const StagedWrites& writes);
  void install_prepared(StagedWrites&& writes, Timestamp cts) noexcept;

  // prepare_install + install_prepared with a copy of `writes`; for tests and simple
  // callers outside a commit.
  void install(const StagedWrites& writes, Timestamp cts);

  // Number of versions kept for `key`; for tests and diagnostics.
  std::size_t version_count(std::string_view key) const;

  // The table's row id counter (outside transactions and latches).
  RowidCounter& rowids() noexcept { return rowids_; }

 private:
  struct Version {
    Timestamp cts;
    std::optional<std::string> value;  // nullopt: tombstone
  };
  using Chain = std::vector<Version>;  // oldest first; the newest is back()

  // The newest version with cts <= snapshot, or nullptr.
  static const Version* visible(const Chain& chain, Timestamp snapshot);

  mutable SharedLatch latch_;
  std::map<std::string, Chain, std::less<>> rows_;
  RowidCounter rowids_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_VERSIONED_TABLE_H
