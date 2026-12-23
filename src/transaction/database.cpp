#include "transaction/database.h"

#include "core/test_points.h"
#include "storage/btree_write.h"
#include "storage/durable_table.h"
#include "storage/schema.h"
#include "transaction/catalog_lookup.h"
#include "sql/parser.h"
#include "storage/wal.h"

#include <algorithm>
#include <limits>
#include <cctype>
#include <new>

namespace sqlite_mt {
namespace {

constexpr Status kClosed(StatusCode::kMisuse, "the database is closed");
constexpr Status kNoSuchTable(StatusCode::kNotFound, "no such table");
constexpr Status kDroppedTable(StatusCode::kSnapshotTooOld, "the table was dropped by a later commit");
constexpr const char* kSequenceSql = "CREATE TABLE sqlite_sequence(name,seq)";  // SQLite's exact text
constexpr Status kReadOnly(StatusCode::kUnsupported, StatusDetail::kReadOnly, "the database is read-only");
constexpr Status kNotCreateTable(StatusCode::kMisuse, "not a CREATE TABLE statement");
constexpr Status kOtherName(StatusCode::kMisuse, "the statement creates another table");
constexpr int kMaxColumns = 2000;  // SQLITE_MAX_COLUMN
constexpr Status kCloseNoMemory(StatusCode::kNoMemory, "out of memory while closing: the WAL is kept for the next open");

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
  if (!db->storage_.pager->is_new()) {
    // Fixed while the file is open (sqlite-mt holds it exclusively and
    // changes neither): read now, so statements need not read the header a
    // commit may be writing.
    db->text_encoding_ = db->storage_.pager->header().text_encoding;
    db->schema_format_ = sqlite_format::effective_schema_format(db->storage_.pager->header());
    const Result<sqlite_format::Writability> writability = classify_file(*db->storage_.pager);
    if (writability.ok()) {
      db->writability_ = writability.value();
    } else {
      db->writability_ = {false, "the file could not be classified"};
    }
  }
  // Commits that change the catalog write the file.
  if (db->log_ != nullptr && db->catalog_ != nullptr) db->catalog_->set_files(db.get());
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
  if (schemadef::same_name(name, "sqlite_master") || schemadef::same_name(name, "sqlite_schema")) {
    ResolvedTable schema_table;
    schema_table.entry = {"table", "sqlite_master", "sqlite_master", 1, kSchemaTableSql};
    Result<std::shared_ptr<const schemadef::TableSchema>> schema = schema_of(kSchemaTableSql);
    if (!schema.ok()) return schema.status();
    schema_table.schema = std::move(schema).value();
    schema_table.table_status = Status(StatusCode::kUnsupported, "reading sqlite_schema comes with the executor");
    return std::optional<ResolvedTable>(std::move(schema_table));
  }
  if (schemadef::same_name(name, "sqlite_temp_master") || schemadef::same_name(name, "sqlite_temp_schema")) {
    return Status(StatusCode::kUnsupported, "the temp schema is not supported");
  }
  Result<std::optional<catalog::CatalogEntry>> found = find_in_catalog(txn, *catalog_, name);
  if (!found.ok()) return found.status();
  if (!found.value() || found.value()->type == "index" || found.value()->type == "trigger") {
    return std::optional<ResolvedTable>();
  }
  ResolvedTable resolved;
  resolved.entry = std::move(*found.value());
  if (resolved.entry.root_page == 0) {
    // Created by a commit of this session (or by this transaction: then 0).
    const std::optional<std::int64_t> root = catalog_->created_root(resolved.entry.object_id);
    if (root) resolved.entry.root_page = *root;
  }
  if (resolved.entry.type != "table") return Status(StatusCode::kUnsupported, "views are not supported");
  Result<std::shared_ptr<const schemadef::TableSchema>> schema = schema_of(resolved.entry.sql);
  if (!schema.ok()) return schema.status();
  resolved.schema = std::move(schema).value();
  if (schemadef::same_name(resolved.entry.name, "sqlite_sequence")) {
    // Also while only staged in this transaction, which has no table for it.
    resolved.table_status = Status(StatusCode::kUnsupported, "sqlite_sequence is kept by sqlite-mt, not opened as a table");
    return std::optional<ResolvedTable>(std::move(resolved));
  }
  Result<std::shared_ptr<VersionedTable>> table = object_table(resolved.entry);
  if (table.ok()) {
    txn.hold(*table.value());  // before `table` goes: a DDL statement may let the database's reference go
    resolved.table = table.value().get();
  } else {
    resolved.table_status = table.status();
  }
  return std::optional<ResolvedTable>(std::move(resolved));
}

Database::~Database() { (void)close(); }

Result<VersionedTable*> Database::table(const std::string& name) {
  if (closed_) return kClosed;
  SQLITE_MT_TEST_POINT("transaction.database.table.checked");
  if (catalog_ == nullptr) return catalog_status_;
  const Result<std::optional<catalog::CatalogEntry>> entry = committed_entry(name);
  if (!entry.ok()) return entry.status();
  if (!entry.value() || entry.value()->type != "table") return kNoSuchTable;
  Result<std::shared_ptr<VersionedTable>> table = object_table(*entry.value());
  if (!table.ok()) return table.status();
  return table.value().get();
}

Result<std::optional<catalog::CatalogEntry>> Database::committed_entry(const std::string& name) {
  // The newest installed version, whatever the snapshot.
  const Lookup lookup =
      catalog_->table().get(catalog::catalog_key("table", name), std::numeric_limits<Timestamp>::max());
  if (!lookup.error.ok()) return lookup.error;
  if (!lookup.found) return std::optional<catalog::CatalogEntry>();
  Result<catalog::CatalogEntry> entry = catalog::decode_entry(lookup.value);
  if (!entry.ok()) return entry.status();
  return std::optional<catalog::CatalogEntry>(std::move(entry).value());
}

Result<std::shared_ptr<VersionedTable>> Database::object_table(const catalog::CatalogEntry& entry) {
  {
    std::lock_guard<std::mutex> guard(tables_mutex_);
    const auto it = tables_.find(entry.object_id);
    if (it != tables_.end()) return it->second;
  }
  // Not opened yet: a committed table, opened from the file between commits
  // (page 1 may be changing in one), and registered before the commit
  // mutex is released, so that a commit dropping it finds it and marks it
  // dropped. tables_mutex_ is taken under the commit mutex, as commits do.
  std::shared_ptr<VersionedTable> result;
  const Status status = manager_->run_exclusive([&]() -> Status {
    if (closed_) return kClosed;  // close() sets it before it takes the mutex
    {
      std::lock_guard<std::mutex> guard(tables_mutex_);
      const auto it = tables_.find(entry.object_id);
      if (it != tables_.end()) {  // another thread opened it meanwhile
        result = it->second;
        return Status::Ok();
      }
    }
    // The file holds the newest committed object of that name: if that is
    // another one, the snapshot's table was dropped (and its pages freed).
    const Result<std::optional<catalog::CatalogEntry>> newest = committed_entry(entry.name);
    if (!newest.ok()) return newest.status();
    if (!newest.value() || newest.value()->object_id != entry.object_id) return kDroppedTable;
    Result<std::unique_ptr<VersionedTable>> table = open_durable_table(*storage_.pager, entry.name);
    if (!table.ok()) return table.status();
    std::lock_guard<std::mutex> guard(tables_mutex_);
    result = std::shared_ptr<VersionedTable>(std::move(table).value());
    tables_.emplace(entry.object_id, result);
    return Status::Ok();
  });
  if (!status.ok()) return status;
  return result;
}

Result<std::shared_ptr<const schemadef::TableSchema>> Database::schema_of(const std::string& sql) {
  {
    std::lock_guard<std::mutex> guard(schemas_mutex_);
    const auto it = schemas_.find(sql);
    if (it != schemas_.end()) {
      schemas_lru_.splice(schemas_lru_.begin(), schemas_lru_, it->second.position);
      return it->second.schema;
    }
  }
  // Parsed outside the lock, which every statement run takes; another
  // thread may parse the same text meanwhile, and the first kept wins.
  Result<schemadef::TableSchema> parsed = schemadef::table_schema(sql);
  if (!parsed.ok()) return parsed.status();
  auto schema = std::make_shared<const schemadef::TableSchema>(std::move(parsed).value());
  std::lock_guard<std::mutex> guard(schemas_mutex_);
  const auto it = schemas_.find(sql);
  if (it != schemas_.end()) {
    schemas_lru_.splice(schemas_lru_.begin(), schemas_lru_, it->second.position);
    return it->second.schema;
  }
  // The list node first, so that a failed insert into the map (bad_alloc)
  // leaves both as they were.
  schemas_lru_.push_front(nullptr);
  try {
    const auto added = schemas_.emplace(sql, CachedSchema{schema, schemas_lru_.begin()}).first;
    schemas_lru_.front() = &added->first;
  } catch (...) {
    schemas_lru_.pop_front();
    throw;
  }
  schemas_text_ += sql.size();
  // The bound (M4.5-7): the least recently used go first, never the one
  // just parsed (a single text over the byte bound is kept alone).
  while (schemas_.size() > 1 && (schemas_.size() > kMaxCachedSchemas || schemas_text_ > kMaxCachedSchemaText)) {
    const auto oldest = schemas_.find(*schemas_lru_.back());
    schemas_text_ -= oldest->first.size();
    schemas_lru_.pop_back();
    schemas_.erase(oldest);
  }
  return std::shared_ptr<const schemadef::TableSchema>(std::move(schema));
}

std::size_t Database::cached_schemas() const {
  std::lock_guard<std::mutex> guard(schemas_mutex_);
  return schemas_.size();
}

std::size_t Database::cached_schema_text() const {
  std::lock_guard<std::mutex> guard(schemas_mutex_);
  return schemas_text_;
}

Status Database::check_writable() const {
  if (log_ == nullptr) return kReadOnly;
  if (!writability_.writable) return Status(StatusCode::kUnsupported, StatusDetail::kReadOnly, "the file is read-only for sqlite-mt");
  return Status::Ok();
}

Status Database::create_table(const std::string& name, const std::string& sql) {
  if (closed_) return kClosed;
  const sql::ParseResult parsed = sql::parse_statement(sql);
  if (!parsed.status.ok()) return parsed.status;
  if (!parsed.has_statement || parsed.statement.kind != sql::StatementKind::kCreateTable) return kNotCreateTable;
  if (!schemadef::same_name(parsed.statement.create_table.table.name, name)) return kOtherName;
  auto txn = manager_->begin();
  const Status created = create_table(*txn, parsed.statement.create_table, sql);
  if (!created.ok()) {
    manager_->rollback(*txn);
    return created;
  }
  return manager_->commit(*txn);
}

Status Database::create_table(Transaction& txn, std::string_view sql) {
  const sql::ParseResult parsed = sql::parse_statement(sql);
  if (!parsed.status.ok()) return parsed.status;
  if (!parsed.has_statement || parsed.statement.kind != sql::StatementKind::kCreateTable) return kNotCreateTable;
  return create_table(txn, parsed.statement.create_table, sql);
}

Status Database::create_table(Transaction& txn, const sql::CreateTable& create, std::string_view text) {
  return create_table_impl(txn, create, text, true);
}

Status Database::check_create_table(Transaction& txn, const sql::CreateTable& create, std::string_view text) {
  return create_table_impl(txn, create, text, false);
}

Status Database::create_table_impl(Transaction& txn, const sql::CreateTable& create, std::string_view text,
                                   bool apply) {
  if (closed_) return kClosed;
  if (catalog_ == nullptr) return catalog_status_;
  if (apply) release_unreachable_tables();
  const std::string& name = create.table.name;
  if (!create.table.schema.empty() && !schemadef::same_name(create.table.schema, "main")) {
    return Status(StatusCode::kUnsupported, "a schema other than main is not supported");
  }
  // As sqlite3StartTable: the name (sqlite3CheckObjectName), then whether
  // it is taken, before anything about the columns, so that IF NOT EXISTS
  // on an existing table does nothing whatever its definition.
  if (name.size() >= 7 && schemadef::same_name(std::string_view(name).substr(0, 7), "sqlite_")) {
    return Status(StatusCode::kError, "object name reserved for internal use");
  }
  // The name, as the transaction sees it: a read it validates (D22). A
  // concurrent commit that creates the name since the snapshot fails it at
  // commit, with CONFLICT; a retry then sees the table, as a serial
  // execution would.
  const Result<std::optional<catalog::CatalogEntry>> found = find_in_catalog(txn, *catalog_, name);
  if (!found.ok()) return found.status();
  if (found.value()) {
    if (found.value()->type == "index") return Status(StatusCode::kError, "there is already an index of that name");
    if (create.if_not_exists && found.value()->type != "trigger") return Status::Ok();
    return Status(StatusCode::kError, "a table of that name already exists");
  }
  const Status writable = check_writable();
  if (!writable.ok()) return writable;
  // The subset of spec §2.1: the rowid's PRIMARY KEY is the only constraint.
  for (const sql::ColumnDefinition& c : create.columns) {
    if (c.not_null || c.unique || c.has_default || c.has_collation || !c.checks.empty() || c.references ||
        c.generated || c.other_constraints || c.has_conflict_clause) {
      return Status(StatusCode::kUnsupported, "column constraints other than PRIMARY KEY are not supported");
    }
  }
  for (const sql::TableConstraint& c : create.constraints) {
    if (c.kind != sql::ConstraintKind::kPrimaryKey) {
      return Status(StatusCode::kUnsupported, "table constraints other than PRIMARY KEY are not supported");
    }
    if (c.has_conflict_clause) return Status(StatusCode::kUnsupported, "conflict clauses are not supported");
    for (const sql::OrderingTerm& term : c.terms) {
      if (term.nulls != sql::NullsOrder::kUndefined) return Status(StatusCode::kError, "unsupported use of NULLS");
    }
  }
  if (create.without_rowid || create.strict) {
    return Status(StatusCode::kUnsupported, "WITHOUT ROWID and STRICT are not supported");
  }
  if (create.columns.size() > static_cast<std::size_t>(kMaxColumns)) return Status(StatusCode::kError, "too many columns");
  // The text SQLite stores (sqlite3EndTable): from the name to the ')'.
  std::string stored = "CREATE TABLE ";
  stored.append(text.substr(create.text_begin, create.text_end - create.text_begin));
  const Result<std::shared_ptr<const schemadef::TableSchema>> schema = schema_of(stored);
  if (!schema.ok()) return schema.status();  // duplicate columns, two keys, AUTOINCREMENT misplaced
  if (schema.value()->has_primary_key && schema.value()->rowid_alias < 0) {
    return Status(StatusCode::kUnsupported, "a PRIMARY KEY that is not the rowid needs an index (M6)");
  }

  if (!apply) return Status::Ok();
  // The first AUTOINCREMENT table brings sqlite_sequence with it in its
  // transaction (sqlite3EndTable): readers of sqlite_schema in the
  // transaction see it, and it stays if the table is dropped before the
  // commit, as in SQLite.
  bool stage_sequence = false;
  if (schema.value()->autoincrement) {
    const Result<std::optional<catalog::CatalogEntry>> sequence = find_in_catalog(txn, *catalog_, "sqlite_sequence");
    if (!sequence.ok()) return sequence.status();
    stage_sequence = !sequence.value().has_value();
  }
  catalog::CatalogEntry entry{"table", name, name, 0, stored, catalog_->new_object_id()};
  std::string key = catalog::catalog_key("table", name);
  std::string value = catalog::encode_entry(entry);
  // The table first, the catalog row last: whatever throws on the way
  // leaves at most an object nothing names.
  std::unique_ptr<BtreeTableBase> base = BtreeTableBase::fresh(*storage_.pager, name, schema.value()->autoincrement);
  BtreeTableBase* raw = base.get();
  auto table = std::make_shared<VersionedTable>(std::unique_ptr<TableBase>(std::move(base)));
  txn.hold(*table);  // until the transaction ends: nothing else can reach it before its commit
  {
    // created_bases_ first: a table registered without it would never count
    // as a creation the sweep may let go.
    std::lock_guard<std::mutex> guard(tables_mutex_);
    created_bases_.emplace(entry.object_id, raw);
    try {
      tables_.emplace(entry.object_id, std::move(table));
    } catch (...) {
      created_bases_.erase(entry.object_id);
      throw;
    }
  }
  txn.put(catalog_->table(), std::move(key), std::move(value));
  if (stage_sequence) {
    // A later object id: created after the table at commit, SQLite's order.
    const catalog::CatalogEntry sequence{"table", "sqlite_sequence", "sqlite_sequence", 0, kSequenceSql,
                                         catalog_->new_object_id()};
    txn.put(catalog_->table(), catalog::catalog_key("table", "sqlite_sequence"), catalog::encode_entry(sequence));
  }
  return Status::Ok();
}

Status Database::drop_table(Transaction& txn, const std::string& name, bool if_exists) {
  return drop_table_impl(txn, name, if_exists, true);
}

Status Database::check_drop_table(Transaction& txn, const std::string& name, bool if_exists) {
  return drop_table_impl(txn, name, if_exists, false);
}

Status Database::drop_table_impl(Transaction& txn, const std::string& name, bool if_exists, bool apply) {
  if (closed_) return kClosed;
  if (catalog_ == nullptr) return catalog_status_;
  if (apply) release_unreachable_tables();
  // The schema table is found under both names and may not be dropped
  // (sqlite3LocateTable, tableMayNotBeDropped).
  if (schemadef::same_name(name, "sqlite_master") || schemadef::same_name(name, "sqlite_schema")) {
    return Status(StatusCode::kError, "this table may not be dropped");
  }
  if (schemadef::same_name(name, "sqlite_temp_master") || schemadef::same_name(name, "sqlite_temp_schema")) {
    return Status(StatusCode::kUnsupported, "the temp schema is not supported");
  }
  const Result<std::optional<catalog::CatalogEntry>> found = find_in_catalog(txn, *catalog_, name);
  if (!found.ok()) return found.status();
  if (!found.value() || found.value()->type == "index") {
    return if_exists ? Status::Ok() : Status(StatusCode::kError, "no such table");
  }
  const catalog::CatalogEntry& entry = *found.value();
  if (entry.type == "view") return Status(StatusCode::kError, "use DROP VIEW to delete a view");
  if (schemadef::same_name(name, "sqlite_sequence")) return Status(StatusCode::kError, "this table may not be dropped");
  const Status writable = check_writable();
  if (!writable.ok()) return writable;
  // Its indexes, and statistics tables, from the whole catalog as the
  // transaction sees it (a scan it validates: a concurrent DDL then
  // conflicts with the drop).
  KeyRange range = KeyRange::all();
  for (;;) {
    const Result<VersionedTable::ScanBatch> batch = txn.scan(catalog_->table(), range, 256);
    if (!batch.ok()) return batch.status();
    for (const auto& row : batch.value().rows) {
      const Result<catalog::CatalogEntry> other = catalog::decode_entry(row.value);
      if (!other.ok()) return other.status();
      if (other.value().type == "index" && schemadef::same_name(other.value().table_name, entry.name)) {
        return Status(StatusCode::kUnsupported, "a table with indexes is not yet dropped transactionally (M6)");
      }
      // SQLite deletes the table's statistics with it (sqlite3ClearStatTables).
      const std::string& other_name = other.value().name;
      if (other.value().type == "table" && other_name.size() == 12 &&
          schemadef::same_name(std::string_view(other_name).substr(0, 11), "sqlite_stat") && other_name[11] >= '1' &&
          other_name[11] <= '4') {
        return Status(StatusCode::kUnsupported, "dropping a table of a database with sqlite_stat tables is not supported");
      }
    }
    if (!batch.value().more) break;
    range = range.resume_after(batch.value().resume_key);
  }
  if (!apply) return Status::Ok();
  txn.erase(catalog_->table(), catalog::catalog_key("table", name));
  // The transaction's writes to the table would go to freed pages.
  std::lock_guard<std::mutex> guard(tables_mutex_);
  const auto it = tables_.find(entry.object_id);
  if (it != tables_.end()) txn.discard_writes(*it->second);
  return Status::Ok();
}

void Database::release_unreachable_tables() {
  // The objects go out of the locks: a dropped table may hold every version
  // written to it, and freeing that under the commit mutex would hold up
  // every commit (map nodes move without allocating).
  std::map<std::uint64_t, std::shared_ptr<VersionedTable>> released;
  (void)manager_->run_exclusive([&]() -> Status {
    std::lock_guard<std::mutex> guard(tables_mutex_);
    for (auto it = tables_.begin(); it != tables_.end();) {
      const auto created = created_bases_.find(it->first);
      const bool never_installed = created != created_bases_.end() && created->second->root() == 0;
      // use_count under tables_mutex_: object_table, the only way to the
      // object for a transaction that does not hold it, needs this mutex.
      if (it->second->dropped() || (never_installed && it->second.use_count() == 1)) {
        if (created != created_bases_.end()) created_bases_.erase(created);
        released.insert(tables_.extract(it++));  // freed below, or by its last holder
      } else {
        ++it;
      }
    }
    return Status::Ok();
  });
}

void Database::after_commit() noexcept {
  if (closed_ || commits_since_gc_.fetch_add(1) + 1 < kGcEveryCommits) return;
  if (gc_running_.exchange(true)) return;
  commits_since_gc_.store(0);
  try {
    // Held while the run goes: a DDL statement may let the database's
    // references go meanwhile.
    std::vector<std::shared_ptr<VersionedTable>> held;
    {
      std::lock_guard<std::mutex> guard(tables_mutex_);
      held.reserve(tables_.size());
      for (const auto& entry : tables_) held.push_back(entry.second);
    }
    std::vector<VersionedTable*> tables;
    tables.reserve(held.size() + 1);
    for (const auto& table : held) tables.push_back(table.get());
    if (catalog_ != nullptr) tables.push_back(&catalog_->table());
    (void)manager_->collect_garbage(tables);
  } catch (const std::bad_alloc&) {
    // Nothing lost: the versions stay for a later run.
  }
  gc_running_.store(false);
}

std::size_t Database::table_objects() {
  std::lock_guard<std::mutex> guard(tables_mutex_);
  return tables_.size();
}

// --- CatalogFiles: inside a commit, under the commit mutex -----------------------

void Database::begin() noexcept {
  dropped_now_.clear();
  attached_now_.clear();
}

Status Database::drop(const catalog::CatalogEntry& entry) {
  VersionedTable* table = nullptr;
  {
    std::lock_guard<std::mutex> guard(tables_mutex_);
    const auto it = tables_.find(entry.object_id);
    if (it != tables_.end()) table = it->second.get();
  }
  // Readers of an older snapshot fail from here on; then the pages go.
  if (table != nullptr) {
    dropped_now_.reserve(dropped_now_.size() + 1);
    table->set_dropped();
    dropped_now_.push_back(table);
  }
  const Result<std::shared_ptr<const schemadef::TableSchema>> schema = schema_of(entry.sql);
  if (!schema.ok()) return schema.status();
  const Status dropped = btree::drop_table_in_schema(*storage_.pager, entry.name);
  if (!dropped.ok()) return dropped;
  if (schema.value()->autoincrement) return delete_sequence_row(*storage_.pager, entry.name);
  return Status::Ok();
}

Result<std::int64_t> Database::create(const catalog::CatalogEntry& entry, std::vector<catalog::CatalogEntry>* also) {
  if (schemadef::same_name(entry.name, "sqlite_sequence")) {
    // Staged with an AUTOINCREMENT table: the file has it already if that
    // table was created in this commit (below); otherwise (the table was
    // dropped before the commit) it is made now.
    const Result<std::vector<SchemaEntry>> rows = read_schema(*storage_.pager);
    if (!rows.ok()) return rows.status();
    for (const SchemaEntry& row : rows.value()) {
      if (row.type == "table" && schemadef::same_name(row.name, "sqlite_sequence")) return row.root_page;
    }
    const Result<PageNumber> created = btree::create_sequence_table(*storage_.pager);
    if (!created.ok()) return created.status();
    return static_cast<std::int64_t>(created.value());
  }
  const Result<std::shared_ptr<const schemadef::TableSchema>> schema = schema_of(entry.sql);
  if (!schema.ok()) return schema.status();
  // The table's root page and schema row first, then (the first
  // AUTOINCREMENT table) sqlite_sequence's, in SQLite's order
  // (sqlite3StartTable allocates the root, sqlite3EndTable then creates
  // sqlite_sequence).
  const Result<PageNumber> root = btree::create_table_in_schema(*storage_.pager, entry.name, entry.sql);
  if (!root.ok()) return root.status();
  PageNumber sequence_root = 0;
  if (schema.value()->autoincrement) {
    const Result<std::vector<SchemaEntry>> rows = read_schema(*storage_.pager);
    if (!rows.ok()) return rows.status();
    for (const SchemaEntry& row : rows.value()) {
      if (row.type == "table" && schemadef::same_name(row.name, "sqlite_sequence")) {
        sequence_root = static_cast<PageNumber>(row.root_page);
      }
    }
    if (sequence_root == 0) {
      const Result<PageNumber> created = btree::create_sequence_table(*storage_.pager);
      if (!created.ok()) return created.status();
      sequence_root = created.value();
      also->push_back({"table", "sqlite_sequence", "sqlite_sequence", sequence_root, kSequenceSql,
                       catalog_->new_object_id()});
    }
  }
  std::lock_guard<std::mutex> guard(tables_mutex_);
  const auto it = created_bases_.find(entry.object_id);
  if (it != created_bases_.end()) {
    attached_now_.reserve(attached_now_.size() + 1);
    it->second->attach(root.value(), sequence_root);
    attached_now_.push_back(it->second);
  }
  return static_cast<std::int64_t>(root.value());
}

void Database::abandon() noexcept {
  // The file first: a table read once it is no longer dropped finds its
  // pages as they were.
  storage_.pager->discard();
  for (VersionedTable* table : dropped_now_) table->undo_dropped();
  for (BtreeTableBase* base : attached_now_) base->attach(0, 0);
  dropped_now_.clear();
  attached_now_.clear();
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
  created_bases_.clear();
  tables_.clear();
  return status;
}

}  // namespace sqlite_mt
