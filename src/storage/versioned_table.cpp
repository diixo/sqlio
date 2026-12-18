#include "storage/versioned_table.h"

#include "core/check.h"
#include "core/test_points.h"

#include <mutex>
#include <shared_mutex>

namespace multisqlite {

const VersionedTable::Version* VersionedTable::visible(const Chain& chain, Timestamp snapshot) {
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    if (it->cts <= snapshot) return &*it;
  }
  return nullptr;
}

Lookup VersionedTable::get(std::string_view key, Timestamp snapshot) const {
  std::shared_lock<SharedLatch> guard(latch_);
  Lookup lookup;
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

Lookup VersionedTable::get(std::string_view key, Timestamp snapshot,
                           const StagedWrites& own) const {
  if (const std::optional<std::string>* staged = own.find(key)) {
    Lookup lookup;
    lookup.from_own_writes = true;
    if (staged->has_value()) {
      lookup.found = true;
      lookup.value = **staged;
    }
    return lookup;  // own writes have no commit timestamp yet
  }
  return get(key, snapshot);
}

VersionedTable::ScanBatch VersionedTable::scan(const KeyRange& range, Timestamp snapshot,
                                               std::size_t max_rows) const {
  MULTISQLITE_CHECK(max_rows > 0, "scan batch size must be positive");
  ScanBatch batch;
  std::shared_lock<SharedLatch> guard(latch_);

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

void VersionedTable::install(const StagedWrites& writes, Timestamp cts) {
  MULTISQLITE_CHECK(cts != kNoTimestamp, "install needs a commit timestamp");
  MULTISQLITE_TEST_POINT("storage.versioned_table.install.before_latch");
  std::unique_lock<SharedLatch> guard(latch_);
  // Check every key first, so that a violated precondition aborts before
  // anything is installed.
  for (const auto& write : writes) {
    const auto it = rows_.find(write.first);
    MULTISQLITE_CHECK(it == rows_.end() || it->second.empty() || it->second.back().cts < cts,
                      "commit timestamps must increase per key");
  }
  for (const auto& write : writes) {
    rows_[write.first].push_back(Version{cts, write.second});
  }
}

std::size_t VersionedTable::version_count(std::string_view key) const {
  std::shared_lock<SharedLatch> guard(latch_);
  const auto it = rows_.find(key);
  return it == rows_.end() ? 0 : it->second.size();
}

}  // namespace multisqlite
