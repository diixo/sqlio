#ifndef SQLITE_MT_STORAGE_TABLE_BASE_H
#define SQLITE_MT_STORAGE_TABLE_BASE_H

// The durable base of a VersionedTable (roadmap M3-12, ADR-0002 M3): the
// latest committed version of every key, on disk. Versions older than the
// newest, needed by open snapshots, stay in the table's in-memory chains.

#include "core/result.h"
#include "storage/key_range.h"
#include "storage/staged_writes.h"

#include <cstdint>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sqlite_mt {

class TableBase {
 public:
  virtual ~TableBase() = default;

  // The latest committed value of `key`, or nullopt if it has none.
  virtual Result<std::optional<std::string>> get(std::string_view key) = 0;

  struct Rows {
    std::vector<std::pair<std::string, std::string>> rows;  // in scan order
    bool more = false;  // the range has keys after the last one returned
  };
  // Up to `max_rows` (> 0) keys of `range`, in scan order, with their values.
  virtual Result<Rows> scan(const KeyRange& range, std::size_t max_rows) = 0;

  // Called for every written table of a commit before any of them is
  // written (apply), after validation. A base may refuse (e.g. MISUSE while
  // an earlier commit's changes are still pending, which a failure would
  // otherwise drop together with this one's).
  virtual Status begin_commit() = 0;

  // Writes a commit's puts and deletes into the base, before the commit
  // gets its timestamp (so that nothing fails after it). The writes become
  // durable with the commit (M3-12b); until then they are pending.
  virtual Status apply(const StagedWrites& writes) = 0;

  // Before apply: the largest row id the committing transaction's INSERT
  // statements inserted (INT64_MIN for none; rows moved by UPDATE do not
  // count, rows inserted and deleted again do), which an AUTOINCREMENT
  // table's sqlite_sequence takes (sqlite3AutoincrementEnd). Other bases
  // ignore it.
  virtual void inserted_up_to(std::int64_t /*rowid*/) noexcept {}

  // Drops the commit's pending changes (after it failed before getting its
  // timestamp). Called for every written table of the commit, applied or
  // not.
  virtual void abandon() noexcept = 0;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_TABLE_BASE_H
