#ifndef SQLITE_MT_EXEC_PLANNER_H
#define SQLITE_MT_EXEC_PLANNER_H

// The access path of a statement's table (roadmap M4-7; docs/sql/spec.md
// §5): the rows a WHERE can match, from its terms (joined by AND) that
// compare the rowid (under any COLLATE) with a constant or a parameter: =,
// IS, <, <=, >, >= and BETWEEN, under SQLite's comparison rules (NUMERIC affinity; a NULL
// matches nothing, a text or BLOB is above every integer, a REAL bounds
// the integers on its side). Any other WHERE reads every row. The range
// holds at least the matching rows: the executor still evaluates the
// whole WHERE on each, and reads (and so validates, ADR-0001) only the
// range.

#include "exec/evaluator.h"
#include "sql/ast.h"
#include "sql/binder.h"

#include <cstdint>
#include <limits>

namespace sqlite_mt {
namespace exec {

struct Access {
  bool empty = false;  // no row can match
  // A rowid = or IS term chose it: at most one row (SQLite's WHERE_ONEROW),
  // whatever else narrowed it.
  bool one_row = false;
  std::int64_t low = std::numeric_limits<std::int64_t>::min();
  std::int64_t high = std::numeric_limits<std::int64_t>::max();
  bool all() const noexcept {
    return !empty && low == std::numeric_limits<std::int64_t>::min() && high == std::numeric_limits<std::int64_t>::max();
  }
};

// The rowids `where` can match (all of them without a WHERE), as SQLite
// sets its loop up before the first row: the terms with no column (joined
// by AND) are tested first, and one not true matches nothing; then the
// rowid's bounds are evaluated. Their errors are the statement's, whether
// or not the table has rows.
Result<Access> plan_access(const sql::Statement& statement, const sql::BoundStatement& bound,
                           const std::vector<sql::ResultItem>* results, sql::ExprId where, Evaluator& evaluator);

// Whether reading the table in rowid order (`access`) already gives the
// rows in ORDER BY order, as SQLite's wherePathSatisfiesOrderBy decides it
// for one table read through its rowid, so that no sort is needed (and a
// LIMIT stops the reading): kAscending or kDescending (the table read
// backwards), else kNone.
// - A read through a rowid = or IS term (Access::one_row) is ordered
//   whatever the ORDER BY; a range that holds one rowid is not.
// - An ORDER BY term that is a column held by a WHERE term (joined by AND)
//   `column = constant`, `column IS constant` (either side) or `column IS
//   NULL` is satisfied: for = and IS, the first such term of the column
//   must compare with the term's collation, and its constant have no
//   affinity or the column's.
// - The first other term must be the rowid (a rowid name or the INTEGER
//   PRIMARY KEY, through an alias or a result number too, a column `*`
//   gave included, under any COLLATE and NULLS): its direction is the
//   order; every term after it is satisfied. No other term left:
//   kAscending.
// A WHERE side under COLLATE still names its column (exprAnalyze skips
// COLLATE); the comparison's collation is what is checked.
enum class ScanOrder { kNone, kAscending, kDescending };
ScanOrder scan_order(const sql::Statement& statement, const sql::BoundStatement& bound,
                     const sql::BindTable& table, const std::vector<sql::ResultItem>& results, sql::ExprId where,
                     const std::vector<sql::OrderItem>& order_by, const Access& access);

}  // namespace exec
}  // namespace sqlite_mt

#endif  // SQLITE_MT_EXEC_PLANNER_H
