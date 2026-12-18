#ifndef MULTISQLITE_TESTS_SUPPORT_REFERENCE_MODEL_H
#define MULTISQLITE_TESTS_SUPPORT_REFERENCE_MODEL_H

// Trivially correct reference model of an ordered table (roadmap M1-6,
// docs/testing/strategy.md "Property"). Property tests and, from M2, the
// history checker compare the engine with it.
//
// It is deliberately naive so that it is obviously right: rows live in an
// unsorted vector, lookups are linear, and ordering uses its own unsigned
// byte comparison instead of std::string's. Speed does not matter.

#include "storage/ordered_table.h"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace multisqlite {
namespace test_support {

// Unsigned bytewise "a < b", written out independently of std::string.
inline bool bytes_less(const std::string& a, const std::string& b) {
  const std::size_t n = a.size() < b.size() ? a.size() : b.size();
  for (std::size_t i = 0; i < n; ++i) {
    const auto x = static_cast<unsigned char>(a[i]);
    const auto y = static_cast<unsigned char>(b[i]);
    if (x != y) return x < y;
  }
  return a.size() < b.size();
}

class ReferenceTable {
 public:
  using Row = std::pair<std::string, std::string>;

  std::optional<std::string> get(const std::string& key) const {
    for (const Row& row : rows_) {
      if (row.first == key) return row.second;
    }
    return std::nullopt;
  }

  bool put(const std::string& key, const std::string& value) {
    for (Row& row : rows_) {
      if (row.first == key) {
        row.second = value;
        return false;
      }
    }
    rows_.emplace_back(key, value);
    return true;
  }

  bool erase(const std::string& key) {
    for (std::size_t i = 0; i < rows_.size(); ++i) {
      if (rows_[i].first == key) {
        rows_.erase(rows_.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
      }
    }
    return false;
  }

  std::size_t size() const { return rows_.size(); }

  // Every row inside `range`, in key order.
  std::vector<Row> range(const KeyRange& range) const {
    std::vector<Row> out;
    for (const Row& row : rows_) {
      if (in_range(row.first, range)) out.push_back(row);
    }
    // Insertion sort with bytes_less: simple, and fine for small tables.
    for (std::size_t i = 1; i < out.size(); ++i) {
      for (std::size_t j = i; j > 0 && bytes_less(out[j].first, out[j - 1].first); --j) {
        std::swap(out[j], out[j - 1]);
      }
    }
    return out;
  }

 private:
  static bool in_range(const std::string& key, const KeyRange& range) {
    if (range.start.has_value()) {
      if (range.start_inclusive ? bytes_less(key, *range.start)
                                : !bytes_less(*range.start, key)) {
        return false;
      }
    }
    return !range.end.has_value() || bytes_less(key, *range.end);
  }

  std::vector<Row> rows_;
};

}  // namespace test_support
}  // namespace multisqlite

#endif  // MULTISQLITE_TESTS_SUPPORT_REFERENCE_MODEL_H
