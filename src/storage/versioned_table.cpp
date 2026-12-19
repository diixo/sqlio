#include "storage/versioned_table.h"

#include "core/check.h"
#include "core/test_points.h"

#include <mutex>
#include <shared_mutex>

namespace sqlite_mt {
namespace {

bool is_expired(const std::atomic<bool>* expired) noexcept {
  return expired != nullptr && expired->load(std::memory_order_acquire);
}

}  // namespace

namespace {
std::atomic<TableId> next_auto_table_id{kFirstAutoTableId};
}  // namespace

VersionedTable::VersionedTable()
    : id_(next_auto_table_id.fetch_add(1, std::memory_order_relaxed)) {}

VersionedTable::VersionedTable(TableId id) : id_(id) {
  SQLITE_MT_CHECK(id != 0 && id < kFirstAutoTableId, "explicit table id out of range");
}

std::size_t VersionedTable::cost(const Version& version) noexcept {
  return sizeof(Version) + (version.value.has_value() ? version.value->size() : 0);
}

const VersionedTable::Version* VersionedTable::visible(const Chain& chain, Timestamp snapshot) {
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    if (it->cts <= snapshot) return &*it;
  }
  return nullptr;
}

Lookup VersionedTable::get(std::string_view key, Timestamp snapshot,
                           const std::atomic<bool>* expired) const {
  SQLITE_MT_TEST_POINT("storage.versioned_table.read.before_latch");
  std::shared_lock<SharedLatch> guard(latch_);
  Lookup lookup;
  if (is_expired(expired)) {  // after the latch: see the class comment
    lookup.expired = true;
    return lookup;
  }
  const auto it = rows_.find(key);
  if (it == rows_.end()) return lookup;
  const Version* version = visible(it->second, snapshot);
  if (version == nullptr) return lookup;
  lookup.cts = version->cts;
  if (version->value.has_value()) {
    lookup.found = true;
    lookup.value = *version->value;  // copied while the latch is held
  }
  return lookup;
}

Lookup VersionedTable::get(std::string_view key, Timestamp snapshot, const StagedWrites& own,
                           const std::atomic<bool>* expired) const {
  if (const std::optional<std::string>* staged = own.find(key)) {
    Lookup lookup;
    if (is_expired(expired)) {  // reads no shared state, but fails all the same
      lookup.expired = true;
      return lookup;
    }
    lookup.from_own_writes = true;
    if (staged->has_value()) {
      lookup.found = true;
      lookup.value = **staged;
    }
    return lookup;  // own writes have no commit timestamp yet
  }
  return get(key, snapshot, expired);
}

VersionedTable::ScanBatch VersionedTable::scan(const KeyRange& range, Timestamp snapshot,
                                               std::size_t max_rows,
                                               const std::atomic<bool>* expired) const {
  SQLITE_MT_CHECK(max_rows > 0, "scan batch size must be positive");
  ScanBatch batch;
  SQLITE_MT_TEST_POINT("storage.versioned_table.read.before_latch");
  std::shared_lock<SharedLatch> guard(latch_);
  if (is_expired(expired)) {  // after the latch: see the class comment
    batch.expired = true;
    return batch;
  }

  auto it = rows_.begin();
  if (range.start.has_value()) {
    it = range.start_inclusive ? rows_.lower_bound(*range.start)
                               : rows_.upper_bound(*range.start);
  }
  const std::size_t visit_limit = max_rows + kExtraVisitsPerBatch;
  for (; it != rows_.end(); ++it) {
    if (range.end.has_value() && !(it->first < *range.end)) break;
    if (batch.visited == visit_limit) {  // bound the time the latch is held
      batch.more = true;
      break;
    }
    const Version* version = visible(it->second, snapshot);
    if (version != nullptr && version->value.has_value()) {
      if (batch.rows.size() == max_rows) {  // a further visible row exists
        batch.more = true;
        break;
      }
      batch.rows.push_back(Row{it->first, *version->value, version->cts});
    }
    ++batch.visited;
    batch.resume_key = it->first;
  }
  if (!batch.more) batch.resume_key.clear();
  return batch;
}

VersionInfo VersionedTable::newest_accepted(std::string_view key) const {
  std::shared_lock<SharedLatch> guard(latch_);
  VersionInfo info;
  const auto it = rows_.find(key);
  if (it == rows_.end() || it->second.empty()) return info;
  const Version& newest = it->second.back();
  info.cts = newest.cts;
  info.state = newest.value.has_value() ? VersionState::kLive : VersionState::kTombstone;
  return info;
}

void VersionedTable::prepare_install(const StagedWrites& writes) {
  SQLITE_MT_TEST_POINT("storage.versioned_table.prepare_install.before_latch");
  std::unique_lock<SharedLatch> guard(latch_);
  for (const auto& write : writes) {
    Chain& chain = rows_[write.first];  // may allocate the key and its chain
    if (chain.capacity() == chain.size()) chain.reserve(chain.size() * 2 + 1);
  }
}

void VersionedTable::install_prepared(StagedWrites&& writes, Timestamp cts) noexcept {
  SQLITE_MT_CHECK(cts != kNoTimestamp, "install needs a commit timestamp");
  SQLITE_MT_TEST_POINT("storage.versioned_table.install.before_latch");
  StagedWrites::Map entries = std::move(writes).release();
  std::unique_lock<SharedLatch> guard(latch_);
  // Check every key first, so that a violated precondition aborts before
  // anything is installed.
  for (const auto& write : entries) {
    const auto it = rows_.find(write.first);
    SQLITE_MT_CHECK(it != rows_.end() && it->second.capacity() > it->second.size(),
                      "install without prepare_install");
    SQLITE_MT_CHECK(it->second.empty() || it->second.back().cts < cts,
                      "commit timestamps must increase per key");
  }
  for (auto& write : entries) {
    Chain& chain = rows_.find(write.first)->second;
    if (!chain.empty()) old_version_bytes_ += cost(chain.back());  // no longer the newest
    // Within reserved capacity, with a moved value: cannot throw.
    chain.push_back(Version{cts, std::move(write.second)});
  }
}

void VersionedTable::install(const StagedWrites& writes, Timestamp cts) {
  StagedWrites copy = writes;
  prepare_install(copy);
  install_prepared(std::move(copy), cts);
}

VersionedTable::CollectBatch VersionedTable::collect(
    Timestamp horizon, const std::optional<std::string>& resume_after, std::size_t max_keys) {
  SQLITE_MT_CHECK(max_keys > 0, "collect batch size must be positive");
  CollectBatch batch;
  std::unique_lock<SharedLatch> guard(latch_);
  auto it = resume_after.has_value() ? rows_.upper_bound(*resume_after) : rows_.begin();
  while (it != rows_.end()) {
    if (batch.keys_visited == max_keys) {  // bound the time the latch is held
      batch.more = true;
      break;
    }
    ++batch.keys_visited;
    batch.resume_key = it->first;
    Chain& chain = it->second;

    // Keep the newest version with cts <= horizon and everything newer.
    std::size_t keep_from = 0;
    for (std::size_t i = chain.size(); i > 0; --i) {
      if (chain[i - 1].cts <= horizon) {
        keep_from = i - 1;
        break;
      }
    }
    for (std::size_t i = 0; i < keep_from; ++i) {  // all older than the newest
      const std::size_t bytes = cost(chain[i]);
      old_version_bytes_ -= bytes;
      batch.bytes_freed += bytes;
      ++batch.versions_freed;
    }
    // Erasing from a vector moves elements but cannot throw for Version
    // (nothrow move); the capacity install reserved is kept.
    chain.erase(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(keep_from));

    const bool deleted_for_everyone =
        chain.size() == 1 && !chain.front().value.has_value() && chain.front().cts <= horizon;
    if (chain.empty() || deleted_for_everyone) {
      batch.versions_freed += chain.size();
      it = rows_.erase(it);
      continue;
    }
    ++it;
  }
  if (!batch.more) batch.resume_key.clear();
  return batch;
}

std::size_t VersionedTable::old_version_bytes() const {
  std::shared_lock<SharedLatch> guard(latch_);
  return old_version_bytes_;
}

std::size_t VersionedTable::key_count() const {
  std::shared_lock<SharedLatch> guard(latch_);
  return rows_.size();
}

std::size_t VersionedTable::version_count(std::string_view key) const {
  std::shared_lock<SharedLatch> guard(latch_);
  const auto it = rows_.find(key);
  return it == rows_.end() ? 0 : it->second.size();
}

}  // namespace sqlite_mt
