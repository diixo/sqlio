#include "transaction/snapshot_registry.h"

#include "core/check.h"

#include <algorithm>
#include <utility>

namespace multisqlite {

Snapshot::Snapshot(Snapshot&& other) noexcept
    : registry_(std::exchange(other.registry_, nullptr)), timestamp_(other.timestamp_) {}

Snapshot& Snapshot::operator=(Snapshot&& other) noexcept {
  if (this != &other) {
    release();
    registry_ = std::exchange(other.registry_, nullptr);
    timestamp_ = other.timestamp_;
  }
  return *this;
}

Snapshot::~Snapshot() { release(); }

void Snapshot::release() noexcept {
  if (registry_ != nullptr) {
    registry_->release(timestamp_);
    registry_ = nullptr;
  }
}

SnapshotRegistry::~SnapshotRegistry() {
  std::lock_guard<std::mutex> guard(mutex_);
  MULTISQLITE_CHECK(active_.empty(), "snapshot registry destroyed while snapshots are active");
}

Snapshot SnapshotRegistry::take() {
  std::lock_guard<std::mutex> guard(mutex_);
  active_.insert(visible_);  // read and register in one step
  return Snapshot(this, visible_);
}

void SnapshotRegistry::publish(Timestamp ts) {
  std::lock_guard<std::mutex> guard(mutex_);
  MULTISQLITE_CHECK(ts > visible_, "visible_ts must increase");
  visible_ = ts;
}

Timestamp SnapshotRegistry::visible_ts() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return visible_;
}

Timestamp SnapshotRegistry::horizon() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return active_.empty() ? visible_ : std::min(*active_.begin(), visible_);
}

std::size_t SnapshotRegistry::active_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return active_.size();
}

void SnapshotRegistry::release(Timestamp timestamp) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  const auto it = active_.find(timestamp);
  MULTISQLITE_CHECK(it != active_.end(), "releasing a snapshot that is not registered");
  active_.erase(it);
}

}  // namespace multisqlite
