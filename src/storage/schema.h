#ifndef SQLITE_MT_STORAGE_SCHEMA_H
#define SQLITE_MT_STORAGE_SCHEMA_H

// The schema table of a SQLite format 3 file and the schema-level part of
// classifying a file (roadmap M3-7; docs/file_format/spec.md §6, §8).

#include "core/result.h"
#include "format/database_header.h"
#include "storage/pager.h"

#include <cstdint>
#include <string>
#include <vector>

namespace sqlite_mt {

// One row of sqlite_schema (root page 1).
struct SchemaEntry {
  std::string type;      // "table", "index", "view" or "trigger"
  std::string name;
  std::string table_name;
  std::int64_t root_page = 0;  // 0 for views and triggers
  std::string sql;       // empty for automatic indexes (NULL in the file)
};

// Reads every row of sqlite_schema. CORRUPT if a row is not a record of the
// five expected columns with the expected types.
Result<std::vector<SchemaEntry>> read_schema(Pager& pager);

// Whether sqlite-mt may write a database with this schema (spec §8). Until
// the SQL parser (M4), the `sql` text is classified by simple, conservative
// tests: triggers, views, virtual tables, WITHOUT ROWID, STRICT, generated
// columns, collations other than BINARY/NOCASE/RTRIM, partial indexes and
// indexes on anything but plain columns make the file read-only; anything
// the tests cannot classify does too.
sqlite_format::Writability classify_schema(const std::vector<SchemaEntry>& schema);

// The header and the schema together: what sqlite-mt may do with the file.
Result<sqlite_format::Writability> classify_file(Pager& pager);

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_SCHEMA_H
