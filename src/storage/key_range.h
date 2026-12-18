#ifndef MULTISQLITE_STORAGE_KEY_RANGE_H
#define MULTISQLITE_STORAGE_KEY_RANGE_H

#include "multisqlite/config.h"

#include <optional>
#include <string>
#include <utility>

namespace multisqlite {

// Key range for scans: start inclusive (or exclusive after resume_after),
// end exclusive. Missing bounds are open. Keys compare as unsigned bytes.
struct KeyRange {
  std::optional<std::string> start;
  bool start_inclusive = true;
  std::optional<std::string> end;

  static KeyRange all() { return KeyRange{}; }
  static KeyRange from(std::string start_key) {
    return KeyRange{std::move(start_key), true, std::nullopt};
  }
  static KeyRange before(std::string end_key) {
    return KeyRange{std::nullopt, true, std::move(end_key)};
  }
  static KeyRange between(std::string start_key, std::string end_key) {
    return KeyRange{std::move(start_key), true, std::move(end_key)};
  }

  // The same range, continuing strictly after `last_key`: how a scan resumes
  // with its next batch.
  KeyRange resume_after(std::string last_key) const {
    return KeyRange{std::move(last_key), false, end};
  }
};

}  // namespace multisqlite

#endif  // MULTISQLITE_STORAGE_KEY_RANGE_H
