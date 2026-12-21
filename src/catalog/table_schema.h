#ifndef SQLITE_MT_CATALOG_TABLE_SCHEMA_H
#define SQLITE_MT_CATALOG_TABLE_SCHEMA_H

// The definition of a table from its CREATE TABLE text (roadmap M4-4;
// docs/sql/spec.md §2.1, §3.2): columns, declared types, affinities,
// collations and the INTEGER PRIMARY KEY, as SQLite 3.55.0 derives them
// while it parses a schema (sqlite3AddColumn, sqlite3AddPrimaryKey,
// sqlite3AddCollateType, sqlite3AddGenerated). The text is any CREATE TABLE
// SQLite writes, constraints of every kind included (ParseMode::kSchema);
// which of them a new table may use is the DDL's decision (M4-5).

#include "core/result.h"
#include "sql/ast.h"
#include "sql/value.h"

#include <string>
#include <string_view>
#include <vector>

namespace sqlite_mt {
namespace catalog {

enum class Generated : std::uint8_t { kNo, kVirtual, kStored };

struct ColumnSchema {
  std::string name;
  // The declared type as SQLite keeps it (PRAGMA table_info's type): the
  // text as written, dequoted, without a trailing "GENERATED ALWAYS"; the
  // standard names ANY, BLOB, INT, INTEGER, REAL and TEXT in upper case.
  std::string declared_type;
  sql::Affinity affinity = sql::Affinity::kBlob;  // BLOB without a type (a type that dequotes to "" is NUMERIC)
  std::string collation = "BINARY";               // COLLATE (the last one), as written
  bool not_null = false;  // NOT NULL, or as SQLite adds it (WITHOUT ROWID, STRICT keys)
  bool has_default = false;
  bool primary_key = false;  // part of the PRIMARY KEY (SQLite's COLFLAG_PRIMKEY)
  Generated generated = Generated::kNo;  // a VIRTUAL column is not stored in records
};

struct TableSchema {
  std::string name;
  std::vector<ColumnSchema> columns;
  int rowid_alias = -1;          // the INTEGER PRIMARY KEY column, or -1 (always -1 WITHOUT ROWID)
  bool autoincrement = false;    // AUTOINCREMENT on that key
  bool has_primary_key = false;  // a PRIMARY KEY of any kind
  bool without_rowid = false;
  bool strict = false;
  bool has_check = false;        // a CHECK constraint, on a column or the table
  bool has_conflict_clause = false;  // ON CONFLICT on any constraint (keyConf and the like)

  // The column `name` (compared as SQLite compares names: ASCII letters in
  // any case), or -1.
  int find_column(std::string_view name) const;
};

// The table defined by `sql`, a CREATE TABLE statement. ERROR for what
// SQLite refuses while parsing a schema (duplicate column names, a second
// PRIMARY KEY, AUTOINCREMENT off an INTEGER PRIMARY KEY or in a WITHOUT
// ROWID table), with the parser's errors otherwise; UNSUPPORTED for
// CREATE TABLE ... AS SELECT, whose text SQLite never stores.
// sqlite3EndTable's adjustments apply: in a WITHOUT ROWID table every key
// column is NOT NULL and there is no rowid alias; in a STRICT table an ANY
// column has BLOB affinity and key columns other than the rowid are NOT
// NULL.
Result<TableSchema> table_schema(std::string_view sql);

// SQLite's comparison of names (sqlite3StrICmp): ASCII letters fold.
bool same_name(std::string_view a, std::string_view b) noexcept;

}  // namespace catalog
}  // namespace sqlite_mt

#endif  // SQLITE_MT_CATALOG_TABLE_SCHEMA_H
