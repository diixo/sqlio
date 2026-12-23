#ifndef SQLITE_MT_STORAGE_KEY_RANGE_H
#define SQLITE_MT_STORAGE_KEY_RANGE_H

#include "sqlite_mt/config.h"

#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sqlite_mt {

// Key range for scans: start inclusive (or exclusive after resume_after),
// end exclusive. Missing bounds are open. Keys compare as unsigned bytes.
struct KeyRange {
  std::optional<std::string> start;
  bool start_inclusive = true;
  std::optional<std::string> end;
  bool reverse = false;  // bounds stay in ascending key order in both directions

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

  // Strictly after the last key in scan order, including across gaps.
  KeyRange resume_after(std::string last_key) const {
    if (reverse) return KeyRange{start, start_inclusive, std::move(last_key), true};
    return KeyRange{std::move(last_key), false, end};
  }

  bool precedes(std::string_view a, std::string_view b) const {
    return reverse ? a > b : a < b;
  }

  // Pass the map's half-open iterator range to fn in scan order. Use
  // the same bounds for version chains, staged writes and catalog rows.
  template <class Map, class Fn>
  auto in_order(const Map& map, Fn fn) const {
    auto first = !start ? map.begin() : start_inclusive ? map.lower_bound(*start) : map.upper_bound(*start);
    const auto last = end ? map.lower_bound(*end) : map.end();
    if (start && end && *start >= *end) first = last;
    if (reverse) return fn(std::make_reverse_iterator(last), std::make_reverse_iterator(first));
    return fn(first, last);
  }
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_KEY_RANGE_H
