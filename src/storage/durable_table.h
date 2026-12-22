#ifndef SQLITE_MT_STORAGE_DURABLE_TABLE_H
#define SQLITE_MT_STORAGE_DURABLE_TABLE_H

// Tables of a SQLite file as transactional tables (roadmap M3-12, ADR-0002
// M3): the table b-tree holds the latest committed version of every row,
// the VersionedTable's chains hold what open snapshots still need. Keys are
// encode_rowid(rowid), values are the rows' records.

#include "core/result.h"
#include "storage/pager.h"
#include "storage/table_base.h"
#include "storage/versioned_table.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>

namespace sqlite_mt {

// The base of a rowid table, in a Pager. Calls run under the owning
// VersionedTable's latch (shared for get and scan, exclusive for apply), so
// a table's pages are never read while they change; tables share the
// Pager, whose own state is thread-safe.
class BtreeTableBase final : public TableBase {
 public:
  // Table `name` of the database (names compare without case). NOT_FOUND
  // if there is none; UNSUPPORTED for a table with indexes (kept in step
  // from M6) or an AUTOINCREMENT table without sqlite_sequence. A table of
  // a file that is read-only for sqlite-mt can be read; apply() then fails
  // with UNSUPPORTED.
  static Result<std::unique_ptr<BtreeTableBase>> open(Pager& pager, const std::string& name);

  // A table a transaction creates (M4-5): it has no tree, and no rows,
  // until its commit gives it a root page (attach), before its rows of the
  // same commit are applied.
  static std::unique_ptr<BtreeTableBase> fresh(Pager& pager, const std::string& name, bool autoincrement);
  // The new table's root page, and sqlite_sequence's for an AUTOINCREMENT
  // table; root 0 takes it back (a failed commit).
  PageNumber root() const noexcept { return root_; }  // 0 until a creating commit attaches it
  void attach(PageNumber root, PageNumber sequence_root) noexcept {
    root_ = root;
    sequence_root_ = sequence_root;
  }

  Result<std::optional<std::string>> get(std::string_view key) override;
  // MISUSE while an earlier commit's changes are still pending in the
  // Pager (M3-12a: the caller makes each commit durable first; from M3-12b
  // every commit is written to the WAL at once).
  Status begin_commit() override;
  void inserted_up_to(std::int64_t rowid) noexcept override { commit_inserted_ = rowid; }
  Result<Rows> scan(const KeyRange& range, std::size_t max_rows) override;
  // Puts insert or replace the row (the value must be a record: MISUSE
  // otherwise), deletes remove it; an AUTOINCREMENT table's sqlite_sequence
  // row follows the largest rowid ever written, as SQLite keeps it.
  Status apply(const StagedWrites& writes) override;
  void abandon() noexcept override;

  // Where the table's row id counter starts: max(rowid), or for an
  // AUTOINCREMENT table max(that, its sqlite_sequence value) (spec §13).
  std::int64_t counter_floor() const noexcept { return counter_floor_; }
  bool autoincrement() const noexcept { return autoincrement_; }

 private:
  BtreeTableBase(Pager& pager, PageNumber root) : pager_(pager), root_(root) {}
  Status write_sequence(std::int64_t seq);

  Pager& pager_;
  PageNumber root_;  // 0 for a table created by a transaction until its commit
  std::string name_;
  bool writable_ = false;
  bool autoincrement_ = false;
  PageNumber sequence_root_ = 0;
  std::int64_t sequence_ = 0;          // sqlite_sequence value (committed)
  std::int64_t pending_sequence_ = 0;  // as applied, until abandon()
  std::int64_t commit_inserted_ = std::numeric_limits<std::int64_t>::min();  // inserted_up_to, this commit
  bool applied_ = false;               // apply() ran in the current commit
  std::int64_t counter_floor_ = 0;
};

// A durable VersionedTable for table `name`, its row id counter started at
// the base's floor. Errors as BtreeTableBase::open.
Result<std::unique_ptr<VersionedTable>> open_durable_table(Pager& pager, const std::string& name);

// Deletes `name`'s row from sqlite_sequence, if there is one (DROP TABLE of
// an AUTOINCREMENT table, as SQLite does).
Status delete_sequence_row(Pager& pager, const std::string& name);

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_DURABLE_TABLE_H
