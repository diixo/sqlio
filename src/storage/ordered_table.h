#ifndef MULTISQLITE_STORAGE_ORDERED_TABLE_H
#define MULTISQLITE_STORAGE_ORDERED_TABLE_H

#include "core/latch.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace multisqlite {

// Key range for scans: start inclusive (or exclusive after resume_after),
// end exclusive. Missing bounds are open.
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

// One in-memory table: keys and values are arbitrary byte strings, ordered
// by unsigned bytewise comparison (roadmap M1-5, ADR-0002). No transaction
// semantics; M2 adds version chains on top.
//
// Thread-safe. Every operation takes the table's writer-preferring latch for
// its own duration only and returns copies, so no latch is held across
// calls into other code or between batches of a scan (INV-06).
class OrderedTable {
 public:
  struct Row {
    std::string key;
    std::string value;
  };
  struct ScanBatch {
    std::vector<Row> rows;
    bool more = false;  // true if the range has rows after this batch
  };

  std::optional<std::string> get(std::string_view key) const;

  // Inserts or replaces; returns true if the key was new.
  bool put(std::string key, std::string value);

  // Returns true if the key existed.
  bool erase(std::string_view key);

  std::size_t size() const;

  // Up to `max_rows` rows of `range` in key order (max_rows must be > 0).
  // Continue with range.resume_after(batch.rows.back().key) while
  // batch.more; rows changed between batches are seen as of each batch.
  ScanBatch scan(const KeyRange& range, std::size_t max_rows) const;

 private:
  mutable SharedLatch latch_;
  std::map<std::string, std::string, std::less<>> rows_;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_STORAGE_ORDERED_TABLE_H
