#ifndef SQLITE_MT_CATALOG_CATALOG_H
#define SQLITE_MT_CATALOG_CATALOG_H

// The catalog (roadmap M4-4; ADR-0001 "schema changes", owner decision
// D22): the rows of sqlite_schema as a versioned table keyed by name, so
// that a statement's use of a table is a point read its transaction
// validates (transaction/catalog_lookup.h does the reads; this module
// depends on storage only, as the module map has it). Resolving a name,
// found or not, records the catalog entry's version; a concurrent commit
// that changes, creates or drops that entry makes the transaction
// conflict, as a write to a row it read would.
//
// Tables, indexes and views share one namespace and triggers have their
// own, as in SQLite; names compare as SQLite compares them (ASCII letters
// in any case). The committed entries live in memory, loaded from
// sqlite_schema when the database opens. A commit that changes them writes
// the file through CatalogFiles (M4-5): trees dropped, trees and schema
// rows created with their root pages, the schema cookie bumped; without
// one (tests, read-only databases) it changes the catalog in memory only.

#include "core/result.h"
#include "storage/schema.h"
#include "storage/table_base.h"
#include "storage/versioned_table.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sqlite_mt {

namespace catalog {

// One row of sqlite_schema.
struct CatalogEntry {
  std::string type;        // "table", "index", "view" or "trigger"
  std::string name;
  std::string table_name;
  std::int64_t root_page = 0;  // 0 for a table a transaction created, until its commit
  std::string sql;
  // Which object this is, in memory only: a table dropped and created again
  // under its name, even in one transaction, is another object (M4-5).
  std::uint64_t object_id = 0;

  friend bool operator==(const CatalogEntry& a, const CatalogEntry& b) {
    return a.type == b.type && a.name == b.name && a.table_name == b.table_name && a.root_page == b.root_page &&
           a.sql == b.sql && a.object_id == b.object_id;
  }
};

// The catalog's table id: below every automatic id, so a commit applies
// the catalog before the tables it creates (whose rows need their root
// pages) and checks it before the tables it drops.
inline constexpr TableId kCatalogTableId = 1;

// Writes a commit's catalog changes into the database file (M4-5). Called
// by CatalogBase::apply inside the commit, every drop before any create;
// abandon() if the commit fails afterwards.
class CatalogFiles {
 public:
  virtual ~CatalogFiles() = default;
  // `entry`, a table, is dropped: its tree, its sqlite_schema row and its
  // sqlite_sequence row go.
  virtual Status drop(const CatalogEntry& entry) = 0;
  // `entry`, a table, is created: its tree and sqlite_schema row. Returns
  // its root page; `also` gets entries the file needed besides
  // (sqlite_sequence for the first AUTOINCREMENT table).
  virtual Result<std::int64_t> create(const CatalogEntry& entry, std::vector<CatalogEntry>* also) = 0;
  // A commit begins: the previous one succeeded.
  virtual void begin() noexcept = 0;
  virtual void abandon() noexcept = 0;
};

// The catalog key of an object: its namespace and its name with ASCII
// letters in lower case.
std::string catalog_key(std::string_view type, std::string_view name);

std::string encode_entry(const CatalogEntry& entry);
Result<CatalogEntry> decode_entry(std::string_view value);

// The committed catalog entries: the base of the catalog's VersionedTable.
class CatalogBase final : public TableBase {
 public:
  explicit CatalogBase(const std::map<std::string, std::string>& rows) {
    for (const auto& row : rows) rows_.emplace(row.first, row.second);
  }

  Result<std::optional<std::string>> get(std::string_view key) override;
  Result<Rows> scan(const KeyRange& range, std::size_t max_rows) override;
  Status begin_commit() override;
  Status apply(const StagedWrites& writes) override;
  void abandon() noexcept override;

  // Where a commit's changes go in the file (nullptr: in memory only).
  void set_files(CatalogFiles* files) noexcept { files_ = files; }

  // The root page a commit gave the table `object_id` created in this
  // session, if one did. A transaction reads the catalog entry it was
  // committed with (root page 0): the versioned table installs the staged
  // value, not the one apply() completed.
  std::optional<std::int64_t> created_root(std::uint64_t object_id) const;

 private:
  // A deleted row stays as nullopt until the next commit begins, so that
  // abandon() can put its value back without allocating.
  std::map<std::string, std::optional<std::string>, std::less<>> rows_;
  // What apply() replaced, to put back if the commit fails: the key, and
  // whether apply() added it (else the value it replaced, moved here).
  struct Undo {
    std::string key;
    bool added = false;
    std::optional<std::string> value;
  };
  std::vector<Undo> undo_;
  CatalogFiles* files_ = nullptr;
  // Root pages of tables created in this session, by object id; an entry
  // of a commit that failed stays, for an object nothing can name.
  mutable std::mutex roots_mutex_;
  std::map<std::uint64_t, std::int64_t> created_roots_;
  // Records an undo for `key` and sets its value.
  void change(const std::string& key, std::optional<std::string> value);
};

class Catalog {
 public:
  // The catalog of a database whose sqlite_schema holds `schema`. CORRUPT
  // if two objects of one namespace share a name.
  static Result<std::unique_ptr<Catalog>> load(const std::vector<SchemaEntry>& schema);

  Catalog(const Catalog&) = delete;
  Catalog& operator=(const Catalog&) = delete;

  // The versioned table of entries (for DDL's writes, M4-5).
  VersionedTable& table() noexcept { return *table_; }

  // Commits change the file through `files` from now on.
  void set_files(CatalogFiles* files) noexcept { base_->set_files(files); }

  // The root page of a table whose entry says 0: one created in this
  // session (see CatalogBase::created_root).
  std::optional<std::int64_t> created_root(std::uint64_t object_id) const { return base_->created_root(object_id); }

  // A new object id, for a table a transaction creates.
  std::uint64_t new_object_id() noexcept { return next_object_id_.fetch_add(1, std::memory_order_relaxed); }

 private:
  Catalog(std::unique_ptr<VersionedTable> table, CatalogBase* base, std::uint64_t next_object_id)
      : table_(std::move(table)), base_(base), next_object_id_(next_object_id) {}
  std::unique_ptr<VersionedTable> table_;
  CatalogBase* base_;  // owned by table_
  std::atomic<std::uint64_t> next_object_id_;
};

}  // namespace catalog
}  // namespace sqlite_mt

#endif  // SQLITE_MT_CATALOG_CATALOG_H
