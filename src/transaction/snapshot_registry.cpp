#include "transaction/snapshot_registry.h"

#include "core/check.h"

#include <algorithm>
#include <utility>

namespace sqlite_mt {
namespace {

constexpr Status kSnapshotTooOld(StatusCode::kSnapshotTooOld,
                                 "snapshot expired by the long-reader limit");

}  // namespace

Snapshot::Snapshot(SnapshotRegistry* registry,
                   std::shared_ptr<snapshot_detail::Group> group) noexcept
    : registry_(registry), group_(std::move(group)), timestamp_(group_->timestamp) {}

Snapshot::Snapshot(Snapshot&& other) noexcept
    : registry_(std::exchange(other.registry_, nullptr)),
      group_(std::move(other.group_)),
      timestamp_(other.timestamp_) {}

Snapshot& Snapshot::operator=(Snapshot&& other) noexcept {
  if (this != &other) {
    release();
    registry_ = std::exchange(other.registry_, nullptr);
    group_ = std::move(other.group_);
    timestamp_ = other.timestamp_;
  }
  return *this;
}

Snapshot::~Snapshot() { release(); }

void Snapshot::release() noexcept {
  if (registry_ != nullptr) {
    registry_->release(*group_);
    registry_ = nullptr;
    group_.reset();
  }
}

Result<Snapshot> Snapshot::share() const {
  SQLITE_MT_CHECK(registry_ != nullptr, "sharing a snapshot that is not registered here");
  return registry_->share(*this);
}

SnapshotRegistry::~SnapshotRegistry() {
  std::lock_guard<std::mutex> guard(mutex_);
  SQLITE_MT_CHECK(handles_ == 0, "snapshot registry destroyed while snapshots are active");
}

Snapshot SnapshotRegistry::take() {
  std::lock_guard<std::mutex> guard(mutex_);
  // Read visible_ts and register in one step. A group in active_ is never
  // expired: expiry removes it from the map.
  auto it = active_.find(visible_);
  if (it == active_.end()) {  // may throw; then nothing has changed
    it = active_.emplace(visible_, std::make_shared<snapshot_detail::Group>(visible_)).first;
  }
  const std::shared_ptr<snapshot_detail::Group>& group = it->second;
  ++group->registrations;
  ++active_registrations_;
  ++handles_;
  return Snapshot(this, group);
}

Result<Snapshot> SnapshotRegistry::share(const Snapshot& snapshot) {
  std::lock_guard<std::mutex> guard(mutex_);
  SQLITE_MT_CHECK(snapshot.registry_ == this, "sharing a snapshot that is not registered here");
  if (snapshot.group_->expired.load(std::memory_order_relaxed)) return kSnapshotTooOld;
  ++snapshot.group_->registrations;
  ++active_registrations_;
  ++handles_;
  return Snapshot(this, snapshot.group_);
}

void SnapshotRegistry::publish(Timestamp ts) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  SQLITE_MT_CHECK(ts > visible_, "visible_ts must increase");
  visible_ = ts;
  visible_changed_.notify_all();
}

void SnapshotRegistry::publish_at_least(Timestamp ts) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  if (ts <= visible_) return;
  visible_ = ts;
  visible_changed_.notify_all();
}

bool SnapshotRegistry::wait_visible(Timestamp ts,
                                    std::chrono::steady_clock::time_point deadline) const {
  std::unique_lock<std::mutex> guard(mutex_);
  const auto visible = [&] { return visible_ >= ts; };
  if (deadline == std::chrono::steady_clock::time_point::max()) {  // no limit; avoids
    visible_changed_.wait(guard, visible);                        // overflow in wait_until
    return true;
  }
  return visible_changed_.wait_until(guard, deadline, visible);
}

std::size_t SnapshotRegistry::expire(Timestamp ts) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  if (ts >= visible_) return 0;
  const auto it = active_.find(ts);
  if (it == active_.end()) return 0;
  snapshot_detail::Group& group = *it->second;
  // Readers check the flag after taking a table latch; GC reclaims under
  // the exclusive latch only after this, so the latch orders the two.
  group.expired.store(true, std::memory_order_release);
  const std::size_t expired = group.registrations;
  active_registrations_ -= expired;
  active_.erase(it);
  return expired;
}

Timestamp SnapshotRegistry::visible_ts() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return visible_;
}

Timestamp SnapshotRegistry::horizon() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return active_.empty() ? visible_ : std::min(active_.begin()->first, visible_);
}

std::optional<Timestamp> SnapshotRegistry::oldest() const {
  std::lock_guard<std::mutex> guard(mutex_);
  if (active_.empty()) return std::nullopt;
  return active_.begin()->first;
}

std::size_t SnapshotRegistry::active_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return active_registrations_;
}

void SnapshotRegistry::release(snapshot_detail::Group& group) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  SQLITE_MT_CHECK(handles_ > 0 && group.registrations > 0,
                  "releasing a snapshot that is not registered");
  --handles_;
  --group.registrations;
  if (group.expired.load(std::memory_order_relaxed)) return;  // already left the horizon
  --active_registrations_;
  if (group.registrations == 0) active_.erase(group.timestamp);
}

}  // namespace sqlite_mt
