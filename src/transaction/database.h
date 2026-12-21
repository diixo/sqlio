#ifndef SQLITE_MT_TRANSACTION_DATABASE_H
#define SQLITE_MT_TRANSACTION_DATABASE_H

// A SQLite format 3 database with concurrent transactions on its tables
// (roadmap M3-12b): open_storage (recovery), durable tables (M3-12a), and a
// TransactionManager whose commits go through the WAL: appended in the
// commit critical section, synced after it (group commit), published and
// acknowledged once durable. Checkpoints and DDL run inside the commit
// critical section.

#include "catalog/catalog.h"
#include "catalog/table_schema.h"
#include "core/result.h"
#include "storage/storage.h"
#include "storage/versioned_table.h"
#include "transaction/commit_log.h"
#include "transaction/transaction_manager.h"
#include "vfs/vfs.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace sqlite_mt {

// A CommitLog over a Pager with a WAL.
class PagerCommitLog final : public CommitLog {
 public:
  explicit PagerCommitLog(Pager& pager, std::uint64_t autocheckpoint_frames)
      : pager_(pager), autocheckpoint_frames_(autocheckpoint_frames) {}
  Status append() override { return pager_.write_commit(); }
  Status sync() override { return pager_.sync(); }
  bool checkpoint_due() override;
  Status checkpoint() override;

 private:
  Pager& pager_;
  const std::uint64_t autocheckpoint_frames_;
};

// A table a statement uses (roadmap M4-4): its catalog entry, its rows and
// its definition.
struct ResolvedTable {
  catalog::CatalogEntry entry;
  std::shared_ptr<const catalog::TableSchema> schema;
  // Its rows, or nullptr with the reason in table_status: a table with
  // indexes is not opened for transactions until M6 (UNSUPPORTED).
  VersionedTable* table = nullptr;
  Status table_status;
};

class Database {
 public:
  // Opens (with `options.create`, creates) the database at `path`, with
  // recovery (open_storage). Commits need a writable database; a read-only
  // one is read through its WAL.
  static Result<std::unique_ptr<Database>> open(Vfs& vfs, const std::string& path,
                                                StorageOptions options = StorageOptions());

  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;
  // Closes as close() does, ignoring its error.
  ~Database();

  TransactionManager& manager() noexcept { return *manager_; }
  Pager& pager() noexcept { return *storage_.pager; }

  // The durable table `name` (opened once, then the same object; its row id
  // counter continues from the file). Errors as open_durable_table.
  Result<VersionedTable*> table(const std::string& name);

  // Creates a table outside transactions (M4-5 brings transactional DDL):
  // `sql` is its CREATE TABLE text. Durable when it returns; in the catalog
  // at once.
  Status create_table(const std::string& name, const std::string& sql);

  // The table `name` as `txn` sees it, the catalog lookup recorded as a read
  // the transaction validates (D22): a concurrent commit that changes,
  // creates or drops the name makes `txn` conflict. nullopt if no table has
  // that name (an index of that name is no table either); sqlite_schema and
  // sqlite_master are the schema table (rows from M4-8); UNSUPPORTED for a
  // view and for the temp schema's names; the catalog's error if sqlite_schema could not be read when the
  // database opened (CORRUPT), or the definition's if it cannot be parsed.
  // Whether its rows can be used is ResolvedTable::table_status.
  Result<std::optional<ResolvedTable>> resolve_table(Transaction& txn, const std::string& name);

  // The catalog, or why sqlite_schema could not be read at open.
  Result<catalog::Catalog*> catalog();

  // A checkpoint, between commits.
  Result<CheckpointResult> checkpoint(CheckpointMode mode);

  // Checkpoints (TRUNCATE) and deletes the WAL, as SQLite closes a WAL
  // database (close_storage). Commits already accepted finish first (they
  // become durable); a commit that starts later fails with MISUSE, and so
  // do table(), create_table() and checkpoint() racing the close. No
  // transaction, cursor or table may be used once close() returned.
  // NO_MEMORY if it ran out of memory: the WAL is kept for the next open to
  // recover, and the file stays open (and locked) until the Database is
  // destroyed.
  Status close();

 private:
  Database() = default;

  Vfs* vfs_ = nullptr;
  std::string path_;
  Storage storage_;
  std::unique_ptr<PagerCommitLog> log_;
  std::unique_ptr<TransactionManager> manager_;
  std::mutex tables_mutex_;
  std::map<std::string, std::unique_ptr<VersionedTable>> tables_;  // by upper-case name
  std::unique_ptr<catalog::Catalog> catalog_;
  Status catalog_status_;  // why catalog_ is null
  std::mutex schemas_mutex_;
  std::map<std::string, std::shared_ptr<const catalog::TableSchema>> schemas_;  // by CREATE TABLE text
  std::atomic<bool> closed_{false};
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_DATABASE_H
