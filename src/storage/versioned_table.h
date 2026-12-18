#ifndef MULTISQLITE_STORAGE_VERSIONED_TABLE_H
#define MULTISQLITE_STORAGE_VERSIONED_TABLE_H

#include "core/latch.h"
#include "storage/key_range.h"
#include "storage/staged_writes.h"
#include "storage/timestamp.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace multisqlite {

// Result of a snapshot read. `cts` is the commit timestamp of the version
// that decided the result: of the live version, of a tombstone, or
// kNoTimestamp if no version existed at the snapshot (or the value comes
// from the caller's own staged writes). Transactions record it in their read
// set (ADR-0001 "Execution").
struct Lookup {
  bool found = false;
  std::string value;
  Timestamp cts = kNoTimestamp;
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
  struct ScanBatch {
    std::vector<Row> rows;
    bool more = false;  // true if the range has visible rows after this batch
  };

  Lookup get(std::string_view key, Timestamp snapshot) const;

  // The same, but the caller's own staged writes are seen first
  // (read-your-own-writes, FR-TX-07).
  Lookup get(std::string_view key, Timestamp snapshot, const StagedWrites& own) const;

  // Up to `max_rows` (> 0) live rows of `range` visible at `snapshot`, in key
  // order, each with the CTS of its visible version.
  ScanBatch scan(const KeyRange& range, Timestamp snapshot, std::size_t max_rows) const;

  // The newest version regardless of snapshots, including versions accepted
  // but not yet visible to new snapshots.
  VersionInfo newest_accepted(std::string_view key) const;

  // Installs every staged write as a new version with commit timestamp
  // `cts`. `cts` must be greater than the CTS of every existing version of
  // each key (commits are installed in CTS order).
  void install(const StagedWrites& writes, Timestamp cts);

  // Number of versions kept for `key`; for tests and diagnostics.
  std::size_t version_count(std::string_view key) const;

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
};

}  // namespace multisqlite

#endif  // MULTISQLITE_STORAGE_VERSIONED_TABLE_H
