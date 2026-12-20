#ifndef SQLITE_MT_TRANSACTION_SNAPSHOT_REGISTRY_H
#define SQLITE_MT_TRANSACTION_SNAPSHOT_REGISTRY_H

#include "core/result.h"
#include "storage/timestamp.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace sqlite_mt {

class SnapshotRegistry;

namespace snapshot_detail {

// Every registration of one snapshot timestamp shares a group. Expiry marks
// the group and removes it from the horizon at once; each handle keeps the
// group alive until its owner releases it.
struct Group {
  explicit Group(Timestamp ts) noexcept : timestamp(ts) {}
  const Timestamp timestamp;
  std::atomic<bool> expired{false};  // written under the registry mutex
  std::size_t registrations = 0;     // guarded by the registry mutex
};

}  // namespace snapshot_detail

// One registration of a snapshot (RAII). While it is active and not
// expired, garbage collection keeps every version it can see (INV-05).
// Movable, not copyable; releasing twice is harmless. An expired handle
// stays active (its owner still has to release it) but no longer protects
// anything: reads through it must fail with SNAPSHOT_TOO_OLD.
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
  bool expired() const noexcept {
    return group_ != nullptr && group_->expired.load(std::memory_order_acquire);
  }
  // The flag readers check after taking a table latch (ADR-0001: the check
  // follows the latch, so GC cannot reclaim between check and read);
  // nullptr when not active.
  const std::atomic<bool>* expiry_flag() const noexcept {
    return group_ == nullptr ? nullptr : &group_->expired;
  }
  void release() noexcept;
  // Another registration of the same snapshot (SnapshotRegistry::share).
  Result<Snapshot> share() const;

 private:
  friend class SnapshotRegistry;
  Snapshot(SnapshotRegistry* registry, std::shared_ptr<snapshot_detail::Group> group) noexcept;

  SnapshotRegistry* registry_ = nullptr;
  std::shared_ptr<snapshot_detail::Group> group_;
  Timestamp timestamp_ = kNoTimestamp;
};

// visible_ts and the active snapshot registrations (ADR-0001 "Timestamps"
// and "Garbage collection"). Thread-safe.
//
// take() reads visible_ts and registers the snapshot in one step under the
// registry mutex, so a garbage collector computing horizon() can never miss
// a snapshot that is being taken. horizon() includes visible_ts, which
// protects versions that new snapshots will need while later commits are
// accepted but not yet visible.
//
// expire(ts) implements the long-reader limits: every registration of
// snapshot `ts` (a transaction's, and later its cursors') leaves the
// horizon at once and is marked expired; the handles are released by their
// owners whenever they get to it.
class SnapshotRegistry {
 public:
  SnapshotRegistry() = default;
  SnapshotRegistry(const SnapshotRegistry&) = delete;
  SnapshotRegistry& operator=(const SnapshotRegistry&) = delete;
  ~SnapshotRegistry();  // aborts if any handle, expired or not, still exists

  Snapshot take();

  // Another registration of `snapshot`'s timestamp, released separately
  // (for statements that outlive their transaction). SNAPSHOT_TOO_OLD if it
  // has expired. `snapshot` must be an active handle of this registry.
  Result<Snapshot> share(const Snapshot& snapshot);

  // Makes commits up to `ts` visible to new snapshots; `ts` must increase.
  void publish(Timestamp ts) noexcept;
  // visible_ts = max(visible_ts, ts): for commits published after their
  // sync, where a later commit's sync may already have covered (and
  // published) an earlier one.
  void publish_at_least(Timestamp ts) noexcept;

  // Expires every registration of snapshot `ts` and returns how many there
  // were. A snapshot at visible_ts is not expired (it would free nothing),
  // so 0 is returned then, and when no such snapshot is registered.
  std::size_t expire(Timestamp ts) noexcept;

  Timestamp visible_ts() const;
  // Waits until visible_ts >= ts or `deadline` passes and returns whether
  // visible_ts got there. Used before retrying an autocommit statement, so
  // its new snapshot sees the commit it conflicted with (ADR-0001).
  bool wait_visible(Timestamp ts, std::chrono::steady_clock::time_point deadline) const;
  Timestamp horizon() const;  // min(active snapshots and visible_ts)
  std::optional<Timestamp> oldest() const;  // the oldest active snapshot
  std::size_t active_count() const;         // registrations not expired

 private:
  friend class Snapshot;
  void release(snapshot_detail::Group& group) noexcept;

  mutable std::mutex mutex_;
  mutable std::condition_variable visible_changed_;
  Timestamp visible_ = kNoTimestamp;
  std::map<Timestamp, std::shared_ptr<snapshot_detail::Group>> active_;
  std::size_t active_registrations_ = 0;
  std::size_t handles_ = 0;  // including expired ones
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_SNAPSHOT_REGISTRY_H
