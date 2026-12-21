#include "transaction/database.h"

#include "core/test_points.h"
#include "storage/btree_write.h"
#include "storage/durable_table.h"
#include "storage/schema.h"
#include "transaction/catalog_lookup.h"
#include "storage/wal.h"

#include <algorithm>
#include <cctype>
#include <new>

namespace sqlite_mt {
namespace {

constexpr Status kClosed(StatusCode::kMisuse, "the database is closed");
constexpr Status kCloseNoMemory(StatusCode::kNoMemory, "out of memory while closing: the WAL is kept for the next open");

// Names fold as SQLite folds them: ASCII letters only, whatever the locale.
std::string upper(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
  return s;
}

// The schema table's own definition (sqlite3InitOne's).
constexpr const char* kSchemaTableSql =
    "CREATE TABLE sqlite_master(type text,name text,tbl_name text,rootpage int,sql text)";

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
  // The catalog, from sqlite_schema. A schema that cannot be read leaves
  // the database open (its tables may still be refused one by one, as
  // before M4-4); name lookups then report why.
  const Result<std::vector<SchemaEntry>> schema = read_schema(*db->storage_.pager);
  if (schema.ok()) {
    Result<std::unique_ptr<catalog::Catalog>> loaded = catalog::Catalog::load(schema.value());
    if (loaded.ok()) {
      db->catalog_ = std::move(loaded).value();
    } else {
      db->catalog_status_ = loaded.status();
    }
  } else {
    db->catalog_status_ = schema.status();
  }
  return db;
}

Result<catalog::Catalog*> Database::catalog() {
  if (catalog_ == nullptr) return catalog_status_;
  return catalog_.get();
}

Result<std::optional<ResolvedTable>> Database::resolve_table(Transaction& txn, const std::string& name) {
  if (closed_) return kClosed;
  if (catalog_ == nullptr) return catalog_status_;
  // sqlite_schema and sqlite_master name the schema table itself
  // (sqlite3FindTable); its rows are read by the executor (M4-8).
  if (catalog::same_name(name, "sqlite_master") || catalog::same_name(name, "sqlite_schema")) {
    ResolvedTable schema_table;
    schema_table.entry = {"table", "sqlite_master", "sqlite_master", 1, kSchemaTableSql};
    std::lock_guard<std::mutex> guard(schemas_mutex_);
    auto it = schemas_.find(kSchemaTableSql);
    if (it == schemas_.end()) {
      Result<catalog::TableSchema> parsed = catalog::table_schema(kSchemaTableSql);
      if (!parsed.ok()) return parsed.status();
      it = schemas_.emplace(kSchemaTableSql, std::make_shared<const catalog::TableSchema>(std::move(parsed).value()))
               .first;
    }
    schema_table.schema = it->second;
    schema_table.table_status = Status(StatusCode::kUnsupported, "reading sqlite_schema comes with the executor");
    return std::optional<ResolvedTable>(std::move(schema_table));
  }
  if (catalog::same_name(name, "sqlite_temp_master") || catalog::same_name(name, "sqlite_temp_schema")) {
    return Status(StatusCode::kUnsupported, "the temp schema is not supported");
  }
  Result<std::optional<catalog::CatalogEntry>> found = find_in_catalog(txn, *catalog_, name);
  if (!found.ok()) return found.status();
  if (!found.value() || found.value()->type == "index" || found.value()->type == "trigger") {
    return std::optional<ResolvedTable>();
  }
  ResolvedTable resolved;
  resolved.entry = std::move(*found.value());
  if (resolved.entry.type != "table") return Status(StatusCode::kUnsupported, "views are not supported");
  {
    std::lock_guard<std::mutex> guard(schemas_mutex_);
    const auto it = schemas_.find(resolved.entry.sql);
    if (it != schemas_.end()) {
      resolved.schema = it->second;
    } else {
      Result<catalog::TableSchema> parsed = catalog::table_schema(resolved.entry.sql);
      if (!parsed.ok()) return parsed.status();
      resolved.schema = std::make_shared<const catalog::TableSchema>(std::move(parsed).value());
      schemas_.emplace(resolved.entry.sql, resolved.schema);
    }
  }
  Result<VersionedTable*> table = this->table(resolved.entry.name);
  if (table.ok()) {
    resolved.table = table.value();
  } else {
    resolved.table_status = table.status();
  }
  return std::optional<ResolvedTable>(std::move(resolved));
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
    if (!synced.ok()) {
      manager_->mark_failed();
      return synced;
    }
    if (catalog_ != nullptr) catalog_->add_committed({"table", name, name, root.value(), sql});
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
