#ifndef SQLIO_SQL_PARSER_H
#define SQLIO_SQL_PARSER_H

// The parser of the M4 SQL subset (docs/sql/spec.md §1, §2, §7; ADR-0003;
// roadmap M4-3): recursive descent over SQLite 3.55.0's grammar (parse.y)
// for the statements of the subset, building ast.h's tree.
//
// A text is classified as SQLite classifies it: what SQLite accepts is a
// statement here or UNSUPPORTED (a construct outside the subset, named in
// the message); what SQLite rejects is rejected here. Keywords stand for
// names exactly where SQLite's %fallback lets them (where the keyword
// itself cannot continue the statement), and the parse-time limits are
// SQLite's: the SQL length, the expression height (SQLite's nHeight), the
// parameter numbers, the arguments of a function. Messages are fixed texts
// without user data (NFR-SEC-03); the offset says where the error is.
//
// Nesting is limited further (`max_nesting` levels of operators waiting for
// an operand, parentheses, calls and other constructs): SQLite's own limit
// is 2500 entries of its parser stack, which a recursive-descent parser
// cannot count, and every text within this limit is well within SQLite's
// (spec §7, §9).
//
// SQLite checks the expression height while parsing (sqlite3PExpr and the
// like) and again while resolving names; a CAST at the root of an
// expression is checked only at resolution. It is checked here too, so a
// text SQLite refuses only once its names resolve is refused already, and
// where SQLite reports a missing table or column first instead, both
// refuse the text.

#include "core/status.h"
#include "sql/ast.h"
#include "sql/user_functions.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sqlio {
namespace sql {

// Ceilings of ParseLimits: larger values are lowered to them.
inline constexpr std::uint64_t kMaxSqlLength = std::uint64_t{1} << 30;  // core/limits.h's ceiling
inline constexpr std::int32_t kMaxNesting = 200;

struct ParseLimits {
  std::uint64_t max_sql_length = 1000000000;        // SQLITE_LIMIT_SQL_LENGTH, as SQLite
  std::int32_t max_expression_depth = 1000;         // SQLITE_LIMIT_EXPR_DEPTH
  std::int32_t max_parameter_number = 32766;        // SQLITE_LIMIT_VARIABLE_NUMBER
  std::int32_t max_function_arguments = 1000;       // SQLITE_LIMIT_FUNCTION_ARG
  std::int32_t max_columns = 2000;                  // SQLITE_LIMIT_COLUMN (UPDATE, multi-row VALUES, DDL, SELECT)
  std::int32_t max_nesting = 200;                   // sqlio's own (see above)
};

struct ParseResult {
  // OK; kError for a syntax error (SQLite's "syntax error", "unrecognized
  // token", "incomplete input", a parameter number out of range, too many
  // arguments); kUnsupported outside the subset; kLimitExceeded for the SQL
  // length (SQLITE_TOOBIG), the expression height and the nesting
  // (SQLITE_ERROR).
  Status status;
  std::size_t error_offset = 0;  // where the error is, in bytes from the start
  bool has_statement = false;    // false for a text of spaces, comments and ';'
  Statement statement;
  // Where the next statement starts: after the first statement's ';', or at
  // the end (the prepare tail of ADR-0008).
  std::size_t tail = 0;
};

// kStatement: the M4 subset; functions other than the M4 ones, CURRENT_*,
// GLOB/REGEXP/MATCH and -> are UNSUPPORTED. kSchema: the CREATE TABLE text
// of a schema SQLite wrote: the expressions inside DEFAULT (...), CHECK
// (...) and AS (...) are passed over (anything SQLite stored there reads),
// and the rest may use them (catalog, M4-4).
enum class ParseMode : std::uint8_t { kStatement, kSchema };

// Parses the first statement of `sql`, which ends at its first NUL byte if
// it has one.
// `functions`: the connection's own functions (M6-2). A call of one of
// their names parses (the binder checks its argument count), and a
// deterministic one counts as constant, as SQLite's constant test looks the
// connection's functions up (exprNodeIsConstantFunction).
ParseResult parse_statement(std::string_view sql, const ParseLimits& limits = ParseLimits{},
                            ParseMode mode = ParseMode::kStatement, const FunctionRegistry* functions = nullptr);

}  // namespace sql
}  // namespace sqlio

#endif  // SQLIO_SQL_PARSER_H
