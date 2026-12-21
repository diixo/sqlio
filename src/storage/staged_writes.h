#ifndef SQLITE_MT_STORAGE_STAGED_WRITES_H
#define SQLITE_MT_STORAGE_STAGED_WRITES_H

#include "sqlite_mt/config.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sqlite_mt {

// The private writes of one transaction to one table (ADR-0001 "Execution"):
// nothing shared changes until commit installs them. The last write to a key
// wins; std::nullopt is a staged delete.
class StagedWrites {
 public:
  using Map = std::map<std::string, std::optional<std::string>, std::less<>>;

  void put(std::string key, std::string value) {
    writes_.insert_or_assign(std::move(key), std::optional<std::string>(std::move(value)));
  }

  void erase(std::string key) {
    writes_.insert_or_assign(std::move(key), std::optional<std::string>());
  }

  // Forgets the key's staged write, as if it had never been written.
  void forget(std::string_view key) {
    const auto it = writes_.find(key);
    if (it != writes_.end()) writes_.erase(it);
  }

  // nullptr if the key was not written; otherwise the staged value, or an
  // empty optional for a staged delete.
  const std::optional<std::string>* find(std::string_view key) const {
    const auto it = writes_.find(key);
    return it == writes_.end() ? nullptr : &it->second;
  }

  // Hands the writes over (for install), leaving this object empty.
  Map release() && { return std::move(writes_); }

  // The writes, for an install that moves the values out one by one and
  // must not fail: moving the map itself may allocate (MSVC's std::map
  // gives the moved-from map a new head node).
  Map& entries_to_move() & noexcept { return writes_; }

  const Map& entries() const { return writes_; }
  std::size_t size() const { return writes_.size(); }
  bool empty() const { return writes_.empty(); }
  void clear() noexcept { writes_.clear(); }
  Map::const_iterator begin() const { return writes_.begin(); }
  Map::const_iterator end() const { return writes_.end(); }

 private:
  Map writes_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_STAGED_WRITES_H
