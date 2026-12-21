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
// sqlite_schema when the database opens. Writing them to the file (root
// pages at commit, the schema cookie) is the DDL's part (M4-5); until then
// commits to the catalog change it in memory only.

#include "core/result.h"
#include "storage/schema.h"
#include "storage/table_base.h"
#include "storage/versioned_table.h"

#include <cstdint>
#include <map>
#include <memory>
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
  std::int64_t root_page = 0;
  std::string sql;

  friend bool operator==(const CatalogEntry& a, const CatalogEntry& b) {
    return a.type == b.type && a.name == b.name && a.table_name == b.table_name && a.root_page == b.root_page &&
           a.sql == b.sql;
  }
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

  // Sets a committed row directly (Catalog::add_committed).
  void set(std::string key, std::string value) {
    rows_.insert_or_assign(std::move(key), std::optional<std::string>(std::move(value)));
  }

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

  // Makes `entry` committed at once, outside any transaction: for
  // Database::create_table, the DDL that precedes M4-5's, which runs
  // between commits. Snapshots taken before it see it too.
  void add_committed(const CatalogEntry& entry);

 private:
  Catalog(std::unique_ptr<VersionedTable> table, CatalogBase* base) : table_(std::move(table)), base_(base) {}
  std::unique_ptr<VersionedTable> table_;
  CatalogBase* base_;  // owned by table_
};

}  // namespace catalog
}  // namespace sqlite_mt

#endif  // SQLITE_MT_CATALOG_CATALOG_H
