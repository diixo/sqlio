#ifndef SQLIO_SQL_BINDER_H
#define SQLIO_SQL_BINDER_H

// The binder of the M4 SQL subset (docs/sql/spec.md §2, §5, §6; ADR-0003;
// roadmap M4-6): resolves the names of a parsed statement as SQLite
// 3.55.0's resolve.c does and gives each expression the affinity and
// collation SQLite's expr.c gives it, so that the executor (M4-7)
// evaluates a statement without looking anything up again.
//
// - Names (lookupName): a column of the statement's table (t.col and
//   main.t.col too, through the table's alias if it has one), then the
//   rowid (rowid, oid, _rowid_, unless a column has the name), then, in
//   WHERE and ORDER BY, an alias of the result, then an unquoted TRUE or
//   FALSE. The INTEGER PRIMARY KEY binds as the rowid. Double-quoted names
//   are only names (SQLITE_DQS=0).
// - Types: sqlite3ExprAffinity, sqlite3ExprCollSeq and, for comparisons,
//   sqlite3CompareAffinity and sqlite3BinaryCompareCollSeq.
// - SELECT: `*` and `t.*` expanded, result names as generateColumnNames
//   gives them, ORDER BY terms that name a result alias or number
//   (resolveOrderGroupBy), LIMIT and OFFSET without names.
// - INSERT: which value goes to which column and to the rowid (the last
//   of several places for the rowid); UPDATE: the columns its SET changes.
//
// Errors are SQLite's classes with fixed texts (NFR-SEC-03): kError for
// what SQLite refuses (no such table or column, wrong number of
// arguments, an ORDER BY term out of range, mismatched value counts, a
// write to sqlite_schema), kUnsupported outside the subset (a temp table,
// a collation other than BINARY, NOCASE and RTRIM, a table the caller
// says cannot be used or written).
//
// The binder names no table itself: TableLookup gives the definition of a
// name, read by the caller in its transaction (D22), so the binder depends
// on neither the catalog nor the transaction layer.

#include "core/result.h"
#include "core/status.h"
#include "format/compare.h"
#include "sql/ast.h"
#include "sql/user_functions.h"
#include "sql/value.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sqlio {
namespace sql {

// A column of a table as the binder needs it.
struct BindColumn {
  std::string name;
  Affinity affinity = Affinity::kBlob;
  std::string collation = "BINARY";  // as declared; BINARY, NOCASE or RTRIM in any case
  bool has_default = false;          // DEFAULT: an INSERT must not leave it out (M6)
};

// A table as the binder needs it.
struct BindTable {
  std::string name;  // as stored (sqlite_master for the schema table)
  std::vector<BindColumn> columns;
  std::int32_t rowid_alias = -1;  // the INTEGER PRIMARY KEY's column, or -1
  bool autoincrement = false;     // AUTOINCREMENT: FULL at once when the largest rowid is taken
  bool schema_table = false;      // sqlite_schema: read only, and named as both
  Status unusable;                // not OK: every statement on it fails so
  Status unwritable;              // not OK: INSERT and UPDATE fail so
};

// The definition of a table name (schema already checked), or nothing if
// there is no such table.
using TableLookup = std::function<Result<std::optional<BindTable>>(const std::string& name)>;

struct BindLimits {
  std::int32_t max_columns = 2000;  // SQLITE_LIMIT_COLUMN: result columns and ORDER BY terms
};

// What a name means.
enum class Ref : std::uint8_t {
  kNone,    // not a name
  kColumn,  // `column` of the table
  kRowid,   // the rowid (`column`: the INTEGER PRIMARY KEY's column, or -1)
  kAlias,   // the result column `result` (its expression stands here)
  kTrue,    // TRUE
  kFalse,   // FALSE
};

enum class Function : std::uint8_t {
  kNone,
  kAbs,
  kCoalesce,
  kIfnull,
  kLength,
  kLike,
  kLower,
  kNullif,
  kRound,
  kSubstr,
  kTypeof,
  kUpper,
  kQuote,              // M6-2
  kCompileoptionUsed,  // sqlite_compileoption_used, M6-2
  kUser,               // a function the connection registered (BoundExpr::user)
};

// How two values compare: the affinity applied and the collation.
struct Comparison {
  Affinity affinity = Affinity::kNone;
  Collation collation = Collation::kBinary;
};

// What the binder knows of an expression node (parallel to Statement::exprs).
struct BoundExpr {
  Ref ref = Ref::kNone;
  std::int32_t column = -1;
  std::int32_t result = -1;
  Function function = Function::kNone;
  Affinity affinity = Affinity::kNone;  // sqlite3ExprAffinity
  std::optional<Collation> collation;   // sqlite3ExprCollSeq: none if it has none
  // =, <>, <, <=, >, >=, IS, IS NOT: how its operands compare. IN: how the
  // left operand compares with each element (its affinity, or BLOB, and
  // its collation, whatever the elements'). nullif: its collation
  // (sqlite3ExprCollSeq of its first argument that has one). An IN of more
  // than two constants is a lookup in SQLite, whose values take the
  // affinity with REAL as NUMERIC (sqlite3CodeRhsOfIN): the executor's.
  Comparison comparison;
  // x IS [NOT] TRUE/FALSE (SQLite's TK_TRUTH): the right operand, under
  // COLLATE, is a TRUE or FALSE (or an alias of one), so x is tested for
  // truth (`truth_value`) instead of compared: 2 IS TRUE is 1, 2 IS 1 is 0.
  bool truth = false;
  bool truth_value = false;
  // BETWEEN: low then high; CASE x: each WHEN. Each is the comparison of
  // the left operand (or x) with it, as SQLite codes it.
  std::vector<Comparison> elements;
  // kUser: the definition the call binds to (kept alive by the statement).
  std::shared_ptr<const FunctionDef> user;
};

// A column of a SELECT's result.
struct ResultItem {
  ExprId expr = kNoExpr;  // the expression; kNoExpr for a column `*` gave
  std::int32_t column = -1;  // the column `*` gave
  std::string name;          // sqlite3_column_name
};

struct OrderItem {
  ExprId expr = kNoExpr;      // the term's expression, when it names no result column
  std::int32_t result = -1;   // the result column it sorts by (an alias or a number)
  Collation collation = Collation::kBinary;
  SortOrder order = SortOrder::kUndefined;
  NullsOrder nulls = NullsOrder::kUndefined;
};

struct BoundSelect {
  std::optional<BindTable> table;
  std::vector<ResultItem> results;
  ExprId where = kNoExpr;
  std::vector<OrderItem> order_by;
  ExprId limit = kNoExpr;
  ExprId offset = kNoExpr;
};

struct BoundInsert {
  BindTable table;
  // For each column of the table: the index of its value in a row of
  // values (or in the SELECT's result), or -1 for NULL.
  std::vector<std::int32_t> column_values;
  std::int32_t rowid_value = -1;  // the index of the rowid's value, or -1 for a new rowid
  BoundSelect select;             // INSERT ... SELECT
};

struct BoundUpdate {
  BindTable table;
  std::vector<ExprId> column_values;  // for each column: its new value, or kNoExpr
  ExprId rowid_value = kNoExpr;       // SET of the rowid (or the INTEGER PRIMARY KEY)
  ExprId where = kNoExpr;
};

struct BoundDelete {
  BindTable table;
  ExprId where = kNoExpr;
};

struct BoundStatement {
  StatementKind kind = StatementKind::kSelect;
  std::vector<BoundExpr> exprs;  // parallel to the statement's
  std::int32_t parameter_count = 0;
  BoundSelect select;
  BoundInsert insert;
  BoundUpdate update;
  BoundDelete del;
};

// Binds `statement`, parsed from `sql`. BEGIN, COMMIT, ROLLBACK, CREATE
// TABLE and DROP TABLE have nothing to bind (OK, only the kind is set).
// Whether SQLite has a built-in function of that name (ASCII
// case-insensitive) registered with exactly that many arguments, among
// those sqlio implements (coalesce, registered for any count from 2, is
// not): what sqlite3FindFunction finds when the connection has none.
bool is_builtin_function(std::string_view name, int arguments);

// `functions`: the connection's own functions, looked up before the
// built-in ones (sqlite3FindFunction); none if null.
Result<BoundStatement> bind_statement(const Statement& statement, std::string_view sql, const TableLookup& lookup,
                                      const BindLimits& limits = BindLimits{},
                                      const FunctionRegistry* functions = nullptr);

}  // namespace sql
}  // namespace sqlio

#endif  // SQLIO_SQL_BINDER_H
