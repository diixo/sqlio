#ifndef MULTISQLITE_TRANSACTION_SNAPSHOT_REGISTRY_H
#define MULTISQLITE_TRANSACTION_SNAPSHOT_REGISTRY_H

#include "storage/timestamp.h"

#include <cstddef>
#include <mutex>
#include <set>

namespace multisqlite {

class SnapshotRegistry;

// A registered snapshot (RAII). While it exists, garbage collection keeps
// every version it can see (INV-05). Movable, not copyable; releasing twice
// is harmless.
class Snapshot {
 public:
  Snapshot() = default;
  Snapshot(Snapshot&& other) noexcept;
  Snapshot& operator=(Snapshot&& other) noexcept;
  Snapshot(const Snapshot&) = delete;
  Snapshot& operator=(const Snapshot&) = delete;
  ~Snapshot();

  Timestamp timestamp() const noexcept { return timestamp_; }
  bool active() const noexcept { return registry_ != nullptr; }
  void release() noexcept;

 private:
  friend class SnapshotRegistry;
  Snapshot(SnapshotRegistry* registry, Timestamp timestamp) noexcept
      : registry_(registry), timestamp_(timestamp) {}

  SnapshotRegistry* registry_ = nullptr;
  Timestamp timestamp_ = kNoTimestamp;
};

// visible_ts and the set of active snapshots (ADR-0001 "Timestamps" and
// "Garbage collection"). Thread-safe.
//
// take() reads visible_ts and registers the snapshot in one step under the
// registry mutex, so a garbage collector computing horizon() can never miss
// a snapshot that is being taken. horizon() includes visible_ts, which
// protects versions that new snapshots will need while later commits are
// accepted but not yet visible.
class SnapshotRegistry {
 public:
  SnapshotRegistry() = default;
  SnapshotRegistry(const SnapshotRegistry&) = delete;
  SnapshotRegistry& operator=(const SnapshotRegistry&) = delete;
  ~SnapshotRegistry();  // aborts if snapshots are still active

  Snapshot take();

  // Makes commits up to `ts` visible to new snapshots; `ts` must increase.
  void publish(Timestamp ts);

  Timestamp visible_ts() const;
  Timestamp horizon() const;  // min(active snapshots and visible_ts)
  std::size_t active_count() const;

 private:
  friend class Snapshot;
  void release(Timestamp timestamp) noexcept;

  mutable std::mutex mutex_;
  Timestamp visible_ = kNoTimestamp;
  std::multiset<Timestamp> active_;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_TRANSACTION_SNAPSHOT_REGISTRY_H
