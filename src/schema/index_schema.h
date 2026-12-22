#ifndef SQLITE_MT_SCHEMA_INDEX_SCHEMA_H
#define SQLITE_MT_SCHEMA_INDEX_SCHEMA_H

// The definition of an index from its CREATE INDEX text (module `schema`;
// sqlite3CreateIndex): its table, UNIQUE, the terms of its key and a WHERE
// (a partial index). Resolving the terms needs the table (index_key).

#include "core/result.h"
#include "schema/table_schema.h"
#include "sql/ast.h"

#include <string>
#include <string_view>
#include <vector>

namespace sqlite_mt {
namespace schemadef {

// One term of an index or of a PRIMARY KEY / UNIQUE list, as written.
struct IndexTerm {
  // A name under any COLLATE; false for any other expression. A string in
  // single quotes names a column too (sqlite3StringToId), in an index or
  // UNIQUE only as the whole term or under one COLLATE, in a PRIMARY KEY
  // under any number (sqlite3AddPrimaryKey skips them first).
  bool is_name = false;
  std::string name;
  // A name in quotes: a string if no column has it. SQLite reads only "x"
  // that way, not [x] or `x`; an unknown [x] is then refused as an
  // expression rather than as no such column (both are refused).
  bool double_quoted = false;
  std::string collation;  // the outermost COLLATE, as written; empty without one
  bool descending = false;
  bool explicit_nulls = false;  // NULLS FIRST or LAST, which SQLite refuses in a key
};

IndexTerm index_term(const sql::Statement& statement, const sql::OrderingTerm& term, bool primary_key);

struct IndexSchema {
  std::string name;
  std::string table;
  bool unique = false;
  bool partial = false;  // a WHERE clause
  std::vector<IndexTerm> terms;
};

// The index defined by `sql`, a CREATE INDEX statement SQLite stored; the
// parser's errors, or ERROR if it is another statement.
Result<IndexSchema> index_schema(std::string_view sql);

// The key of `index` on `table` as sqlite3CreateIndex builds it: each term
// a column of the table, its COLLATE or else the column's collation, DESC
// as asked. A rowid name is no column here: SQLite resolves index terms
// with NC_IdxExpr, which never names the rowid. UNSUPPORTED for a term that
// is an expression (a double-quoted name no column has is a string, so an
// expression too); ERROR for a name no column has and for NULLS FIRST or
// LAST, which SQLite refuses.
Result<std::vector<KeyPart>> index_key(const IndexSchema& index, const TableSchema& table);

}  // namespace schemadef
}  // namespace sqlite_mt

#endif  // SQLITE_MT_SCHEMA_INDEX_SCHEMA_H
