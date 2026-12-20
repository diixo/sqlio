#include "transaction/database.h"

#include "core/test_points.h"
#include "storage/btree_write.h"
#include "storage/durable_table.h"
#include "storage/wal.h"

#include <algorithm>
#include <cctype>
#include <new>

namespace sqlite_mt {
namespace {

constexpr Status kClosed(StatusCode::kMisuse, "the database is closed");
constexpr Status kCloseNoMemory(StatusCode::kNoMemory, "out of memory while closing: the WAL is kept for the next open");

std::string upper(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return s;
}

}  // namespace

bool PagerCommitLog::checkpoint_due() {
  if (autocheckpoint_frames_ == 0) return false;
  return pager_.wal_uncheckpointed_frames() >= autocheckpoint_frames_;
}

Status PagerCommitLog::checkpoint() { return pager_.checkpoint(CheckpointMode::kPassive).status(); }

Result<std::unique_ptr<Database>> Database::open(Vfs& vfs, const std::string& path, StorageOptions options) {
  const std::uint64_t autocheckpoint = options.pager.autocheckpoint_frames;
  options.pager.autocheckpoint_frames = 0;  // the commit log checkpoints, between commits
  Result<Storage> storage = open_storage(vfs, path, options);
  if (!storage.ok()) return storage.status();
  std::unique_ptr<Database> db(new Database());
  db->vfs_ = &vfs;
  db->path_ = path;
  db->storage_ = std::move(storage).value();
  if (db->storage_.wal != nullptr && db->storage_.pager->writable()) {
    db->log_ = std::make_unique<PagerCommitLog>(*db->storage_.pager, autocheckpoint);
    db->manager_ = std::make_unique<TransactionManager>(db->log_.get());
  } else {
    db->manager_ = std::make_unique<TransactionManager>();  // read-only: nothing to commit
  }
  return db;
}

Database::~Database() { (void)close(); }

Result<VersionedTable*> Database::table(const std::string& name) {
  if (closed_) return kClosed;
  SQLITE_MT_TEST_POINT("transaction.database.table.checked");
  std::lock_guard<std::mutex> guard(tables_mutex_);
  const std::string key = upper(name);
  const auto it = tables_.find(key);
  if (it != tables_.end()) return it->second.get();
  // Read the schema between commits (page 1 may be changing in one).
  std::unique_ptr<VersionedTable> opened;
  const Status status = manager_->run_exclusive([&]() -> Status {
    if (closed_) return kClosed;  // close() sets it before it takes the mutex
    Result<std::unique_ptr<VersionedTable>> table = open_durable_table(*storage_.pager, name);
    if (!table.ok()) return table.status();
    opened = std::move(table).value();
    return Status::Ok();
  });
  if (!status.ok()) return status;
  VersionedTable* table = opened.get();
  tables_.emplace(key, std::move(opened));
  return table;
}

Status Database::create_table(const std::string& name, const std::string& sql) {
  if (closed_) return kClosed;
  if (log_ == nullptr) return Status(StatusCode::kUnsupported, "the database is read-only");
  return manager_->run_exclusive([&]() -> Status {
    if (closed_) return kClosed;
    if (manager_->failed()) return Status(StatusCode::kIoError, "an earlier commit's outcome is unknown");
    const Result<PageNumber> root = btree::create_table_in_schema(*storage_.pager, name, sql);
    if (!root.ok()) {
      storage_.pager->discard();
      return root.status();
    }
    const Status written = storage_.pager->write_commit();
    if (!written.ok()) {
      // Nothing reached the WAL: drop the pages, as for a failed commit;
      // if the WAL failed, the outcome is unknown, as for a commit.
      if (storage_.wal != nullptr && storage_.wal->failed()) {
        manager_->mark_failed();
      } else {
        storage_.pager->discard();
      }
      return written;
    }
    const Status synced = storage_.pager->sync();
    if (!synced.ok()) manager_->mark_failed();
    return synced;
  });
}

Result<CheckpointResult> Database::checkpoint(CheckpointMode mode) {
  if (closed_) return kClosed;
  Result<CheckpointResult> result = Status(StatusCode::kMisuse, "no checkpoint ran");
  const Status status = manager_->run_exclusive([&]() -> Status {
    if (closed_) return kClosed;
    result = storage_.pager->checkpoint(mode);
    return result.status();
  });
  if (!status.ok()) return status;
  return result;
}

Status Database::close() {
  if (closed_.exchange(true)) return Status::Ok();
  // open() failed after taking the storage (out of memory making the
  // manager): no commit can have run, close the storage alone.
  // Running out of memory (the checkpoint copies the WAL index) leaves the
  // WAL in place for the next open to recover: NO_MEMORY, never a throw
  // (the destructor closes too).
  Status status = Status::Ok();
  try {
    if (manager_ == nullptr) return close_storage(*vfs_, storage_, path_);
    // Commits already accepted still sync through the pager: let them finish.
    manager_->close_log();
    // Between commits: the tables' bases and the pager are released last.
    status = manager_->run_exclusive([&] { return close_storage(*vfs_, storage_, path_); });
  } catch (const std::bad_alloc&) {
    status = kCloseNoMemory;
  }
  std::lock_guard<std::mutex> guard(tables_mutex_);
  tables_.clear();
  return status;
}

}  // namespace sqlite_mt
