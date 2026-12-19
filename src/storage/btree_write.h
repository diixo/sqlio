#ifndef SQLITE_MT_STORAGE_BTREE_WRITE_H
#define SQLITE_MT_STORAGE_BTREE_WRITE_H

// Writing table b-trees of a SQLite format 3 file (roadmap M3-8;
// docs/file_format/spec.md §3, §4, §7). Changes go to the Pager's dirty
// pages; Pager::flush() writes them. Index b-trees are M3-8b: until then a
// table that has indexes must not be written (see table_is_writable).
//
// A call that fails may leave its changes half applied among the dirty
// pages: the caller must then Pager::discard() (which drops everything
// since the last flush) instead of flushing.
//
// Layout choices (any valid layout is allowed, spec §3): a page whose cells
// no longer fit is split into as many pages as needed, filled in order; the
// root keeps its page number (its content moves down when it splits); a
// non-root page that loses its last cell is removed from its parent; a
// root left with one child takes that child's content back when it fits.

#include "core/bytes.h"
#include "core/result.h"
#include "storage/pager.h"
#include "storage/schema.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace btree {

// A new, empty table b-tree; returns its root page.
Result<PageNumber> create_table(Pager& pager);

// Inserts the row, or replaces it if `rowid` exists (an update).
Status insert_row(Pager& pager, PageNumber root, std::int64_t rowid, ByteView payload);

// Deletes the row; returns whether it existed.
Result<bool> delete_row(Pager& pager, PageNumber root, std::int64_t rowid);

// Frees every page of the tree, the root included, and their overflow pages.
Status drop_tree(Pager& pager, PageNumber root);

// The largest rowid in the table, or nullopt if it is empty.
Result<std::optional<std::int64_t>> max_rowid(Pager& pager, PageNumber root);

// Whether rows of table `name` may be written now: the file must be
// writable (classify_file) and, until M3-8b, the table must have no index.
// UNSUPPORTED with the reason otherwise; NOT_FOUND if there is no such table.
Status table_is_writable(Pager& pager, const std::string& name);

// Adds a table to the schema: a new root page and a sqlite_schema row with
// `sql` (the CREATE TABLE text, which the M4 parser will produce); the
// schema cookie is incremented. Returns the root page. CONSTRAINT if an
// object of that name exists (names compare without case); MISUSE for a
// name starting with "sqlite_" (reserved by SQLite).
Result<PageNumber> create_table_in_schema(Pager& pager, const std::string& name,
                                          const std::string& sql);

// Removes a table: frees its tree and deletes its sqlite_schema row; the
// schema cookie is incremented. NOT_FOUND if there is no such table;
// UNSUPPORTED if it has indexes (M3-8b).
Status drop_table_in_schema(Pager& pager, const std::string& name);

}  // namespace btree
}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_BTREE_WRITE_H
