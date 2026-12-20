#ifndef SQLITE_MT_SQL_FUNCTIONS_H
#define SQLITE_MT_SQL_FUNCTIONS_H

// The built-in functions of M4 and LIKE, as SQLite 3.55.0 computes them
// (docs/sql/spec.md §3.5, §4; src/func.c): each is a port of the SQLite
// function it names, compared with the pinned SQLite by the differential
// tests. coalesce() and ifnull() are the executor's, since they evaluate
// their arguments lazily.

#include "core/result.h"
#include "sql/value.h"

#include <cstddef>

namespace sqlite_mt {
namespace sql {

// SQLite's default SQLITE_LIMIT_LIKE_PATTERN_LENGTH.
inline constexpr std::size_t kDefaultLikePatternLength = 50000;

// typeof(x): "null", "integer", "real", "text" or "blob".
Value typeof_function(const Value& x);

// length(x): characters of TEXT up to its first NUL, bytes of a BLOB,
// characters of a number's text; NULL for NULL.
Value length_function(const Value& x);

// abs(x): an INTEGER stays INTEGER, abs(INT64_MIN) is the error "integer
// overflow" (ERROR); any other non-NULL value gives the REAL of its
// magnitude.
Result<Value> abs_function(const Value& x);

// lower(x), upper(x): the text of x with ASCII letters folded.
Value lower_function(const Value& x);
Value upper_function(const Value& x);

// nullif(x, y): NULL if x and y compare equal under `collation`, with no
// affinity; else x.
Value nullif_function(const Value& x, const Value& y, Collation collation);

// substr(x, start) and substr(x, start, length) (substrFunc): characters of
// TEXT, bytes of a BLOB.
Value substr_function(const Value& x, const Value& start);
Value substr_function(const Value& x, const Value& start, const Value& length);

// round(x) and round(x, digits) (roundFunc): a REAL, rounded on SQLite's
// decimal digits of x.
Value round_function(const Value& x);
Value round_function(const Value& x, const Value& digits);

// `string LIKE pattern [ESCAPE escape]` (likeFunc with SQLite's default,
// case-insensitive LIKE): 1 or 0, NULL if an operand is NULL. A pattern
// longer than `max_pattern_bytes` is the error "LIKE or GLOB pattern too
// complex", an escape that is not one character is an error too (ERROR).
Result<Value> like(const Value& string, const Value& pattern,
                   std::size_t max_pattern_bytes = kDefaultLikePatternLength);
Result<Value> like(const Value& string, const Value& pattern, const Value& escape,
                   std::size_t max_pattern_bytes = kDefaultLikePatternLength);

}  // namespace sql
}  // namespace sqlite_mt

#endif  // SQLITE_MT_SQL_FUNCTIONS_H
