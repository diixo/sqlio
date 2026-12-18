#include "storage/ordered_table.h"

#include "core/check.h"

#include <mutex>
#include <shared_mutex>

namespace multisqlite {

std::optional<std::string> OrderedTable::get(std::string_view key) const {
  std::shared_lock<SharedLatch> guard(latch_);
  const auto it = rows_.find(key);
  if (it == rows_.end()) return std::nullopt;
  return it->second;  // copied while the latch is held
}

bool OrderedTable::put(std::string key, std::string value) {
  std::unique_lock<SharedLatch> guard(latch_);
  const auto result = rows_.insert_or_assign(std::move(key), std::move(value));
  return result.second;
}

bool OrderedTable::erase(std::string_view key) {
  std::unique_lock<SharedLatch> guard(latch_);
  const auto it = rows_.find(key);  // heterogeneous erase(key) is C++23
  if (it == rows_.end()) return false;
  rows_.erase(it);
  return true;
}

std::size_t OrderedTable::size() const {
  std::shared_lock<SharedLatch> guard(latch_);
  return rows_.size();
}

OrderedTable::ScanBatch OrderedTable::scan(const KeyRange& range,
                                           std::size_t max_rows) const {
  MULTISQLITE_CHECK(max_rows > 0, "scan batch size must be positive");
  ScanBatch batch;
  std::shared_lock<SharedLatch> guard(latch_);

  auto it = rows_.begin();
  if (range.start.has_value()) {
    it = range.start_inclusive ? rows_.lower_bound(*range.start)
                               : rows_.upper_bound(*range.start);
  }
  const auto in_range = [&range](const std::string& key) {
    return !range.end.has_value() || key < *range.end;
  };
  for (; it != rows_.end() && in_range(it->first); ++it) {
    if (batch.rows.size() == max_rows) {
      batch.more = true;
      break;
    }
    batch.rows.push_back(Row{it->first, it->second});
  }
  return batch;
}

}  // namespace multisqlite
