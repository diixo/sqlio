#ifndef MULTISQLITE_STORAGE_STAGED_WRITES_H
#define MULTISQLITE_STORAGE_STAGED_WRITES_H

#include "multisqlite/config.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace multisqlite {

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

  // nullptr if the key was not written; otherwise the staged value, or an
  // empty optional for a staged delete.
  const std::optional<std::string>* find(std::string_view key) const {
    const auto it = writes_.find(key);
    return it == writes_.end() ? nullptr : &it->second;
  }

  std::size_t size() const { return writes_.size(); }
  bool empty() const { return writes_.empty(); }
  Map::const_iterator begin() const { return writes_.begin(); }
  Map::const_iterator end() const { return writes_.end(); }

 private:
  Map writes_;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_STORAGE_STAGED_WRITES_H
