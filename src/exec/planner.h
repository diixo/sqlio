#ifndef SQLITE_MT_EXEC_PLANNER_H
#define SQLITE_MT_EXEC_PLANNER_H

// The access path of a statement's table (roadmap M4-7; docs/sql/spec.md
// §5): the rows a WHERE can match, from its terms (joined by AND) that
// compare the rowid with a constant or a parameter: =, <, <=, >, >= and
// BETWEEN, under SQLite's comparison rules (NUMERIC affinity; a NULL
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

}  // namespace exec
}  // namespace sqlite_mt

#endif  // SQLITE_MT_EXEC_PLANNER_H
