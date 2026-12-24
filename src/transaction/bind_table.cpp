#include "transaction/bind_table.h"

#include "schema/table_schema.h"

#include <cstddef>
#include <utility>

namespace sqlio {
namespace {

constexpr Status kStatTable(StatusCode::kUnsupported, "the sqlite_stat tables are not supported");
constexpr Status kGenerated(StatusCode::kUnsupported, "tables with generated columns are not supported");
constexpr Status kConstraints(StatusCode::kUnsupported,
                              "writing a table with CHECK, NOT NULL or ON CONFLICT constraints is not supported");
constexpr Status kWithoutRowid(StatusCode::kUnsupported, "WITHOUT ROWID and STRICT tables are not supported");

bool is_stat_table(const std::string& name) {
  return name.size() == 12 && schemadef::same_name(std::string_view(name).substr(0, 11), "sqlite_stat") &&
         name[11] >= '1' && name[11] <= '4';
}

}  // namespace

Result<std::optional<sql::BindTable>> bind_table(Database& db, Transaction& txn, const std::string& name) {
  Result<std::optional<ResolvedTable>> resolved = db.resolve_table(txn, name);
  if (!resolved.ok()) return resolved.status();
  if (!resolved.value()) return std::optional<sql::BindTable>();
  return std::optional<sql::BindTable>(bind_table_of(*resolved.value()));
}

sql::BindTable bind_table_of(const ResolvedTable& r) {
  const schemadef::TableSchema& schema = *r.schema;
  sql::BindTable t;
  t.name = r.entry.name;
  t.rowid_alias = schema.rowid_alias;
  t.autoincrement = schema.autoincrement;
  t.schema_table = r.entry.root_page == 1;
  bool not_null = false;
  bool generated = false;
  for (std::size_t i = 0; i < schema.columns.size(); ++i) {
    const schemadef::ColumnSchema& c = schema.columns[i];
    sql::BindColumn column;
    column.name = c.name;
    column.affinity = c.affinity;
    column.collation = c.collation;
    column.has_default = c.has_default;
    t.columns.push_back(std::move(column));
    if (c.not_null && static_cast<int>(i) != schema.rowid_alias) not_null = true;
    if (c.generated != schemadef::Generated::kNo) generated = true;
  }
  if (!t.schema_table) {
    // Its rows are read by the executor (M4-7, M4-8) for the schema table.
    if (schema.without_rowid || schema.strict) {
      t.unusable = kWithoutRowid;  // no rowid, or type rules: not M4's (its rows would not even open)
    } else if (!r.table_status.ok()) {
      t.unusable = r.table_status;
    } else if (is_stat_table(t.name)) {
      t.unusable = kStatTable;
    } else if (generated) {
      t.unusable = kGenerated;
    }
  }
  if (schema.has_check || schema.has_conflict_clause || not_null) t.unwritable = kConstraints;
  return t;
}

sql::TableLookup table_lookup(Database& db, Transaction& txn) {
  return [&db, &txn](const std::string& name) { return bind_table(db, txn, name); };
}

}  // namespace sqlio
