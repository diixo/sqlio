#ifndef SQLITE_MT_SQL_VALUE_H
#define SQLITE_MT_SQL_VALUE_H

// SQL values and the operators on them, as SQLite 3.55.0 computes them
// (docs/sql/spec.md §3; roadmap M4-2): affinity and the conversion on store,
// comparison with affinity, arithmetic, bitwise and logical operators,
// concatenation and CAST. Each function is a port of the SQLite code it
// names, and the differential tests compare it with the pinned SQLite on
// many random values.
//
// The values are the record values of the file format. SQLite's registers
// may hold a value in two forms at once (an INTEGER with its text, or a
// REAL stored as an integer, MEM_IntReal); these functions work on the one
// form a value has to the user, which is all an expression can observe.

#include "format/compare.h"
#include "format/sqlite_codec.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace sqlite_mt {
namespace sql {

using Value = sqlite_format::Value;
using Collation = sqlite_format::Collation;

// --- Affinity (sqlite3AffinityType, applyAffinity) ----------------------------------

// SQLite's affinities, in SQLite's order (SQLITE_AFF_NONE … SQLITE_AFF_REAL):
// kNone is the affinity of an expression that has none.
enum class Affinity { kNone, kBlob, kText, kNumeric, kInteger, kReal };

bool is_numeric(Affinity affinity) noexcept;

// The affinity of a declared column type or a CAST type name
// (sqlite3AffinityType): INT → INTEGER; CHAR, CLOB, TEXT → TEXT; BLOB → BLOB;
// REAL, FLOA, DOUB → REAL; otherwise NUMERIC. The words are matched in
// SQLite's order, anywhere in the name and in any case, so "FLOATING POINT"
// is INTEGER. A column with no declared type has BLOB affinity; that case is
// the caller's, since an empty CAST type name is NUMERIC.
Affinity affinity_of_type(std::string_view type_name) noexcept;

// The value a column of `affinity` stores (applyAffinity, then OP_Affinity's
// REAL step): see the spec's §3.3. A REAL column's value is REAL whenever it
// is a number; SQLite may write an integral one as an integer on disk, but
// it reads back as REAL.
Value apply_column_affinity(Value value, Affinity affinity);

// --- Comparison (sqlite3CompareAffinity, OP_Eq … OP_Ge) -----------------------------

// The affinity a comparison applies to both operands, from the operands'
// own affinities (comparisonAffinity): NUMERIC if either is numeric and
// both have one, BLOB if both have a non-numeric one, else the one that
// exists, else kNone.
Affinity comparison_affinity(Affinity left, Affinity right) noexcept;

enum class CompareOp { kEq, kNe, kLt, kLe, kGt, kGe };

// `left op right` after `affinity` (from comparison_affinity) is applied as
// OP_Eq … OP_Ge apply it: NUMERIC, INTEGER and REAL turn TEXT that is a
// well-formed number into a number; TEXT turns numbers into text; BLOB and
// kNone change nothing. NULL if either operand is NULL, else 0 or 1.
Value compare(CompareOp op, const Value& left, const Value& right, Affinity affinity,
              Collation collation);

// `left IS right` (OP_Eq with SQLITE_NULLEQ): as compare(kEq), but two NULLs
// are equal and the result is never NULL. `IS NOT` is its negation.
bool is_same(const Value& left, const Value& right, Affinity affinity, Collation collation);

// --- Arithmetic and bitwise operators (OP_Add … OP_ShiftRight, OP_BitNot) -----------

enum class ArithmeticOp { kAdd, kSubtract, kMultiply, kDivide, kRemainder };

// `left op right`: two INTEGERs give an INTEGER, falling back to REAL on
// overflow; TEXT and BLOB become numbers as numericType makes them; NULL,
// a division or remainder by zero and a NaN result give NULL.
Value arithmetic(ArithmeticOp op, const Value& left, const Value& right);

// Unary minus of an expression: 0 - value, as SQLite codes it. A minus in
// front of a numeric literal is not this: SQLite folds it into the literal
// (codeInteger, codeReal), so -0.0 is the REAL -0.0 and
// -9223372036854775808 the INTEGER INT64_MIN; the parser must do the same.
Value negate(const Value& value);

enum class BitwiseOp { kAnd, kOr, kShiftLeft, kShiftRight };

// `left op right` on the integers of the operands (to_int64); NULL if
// either is NULL. A shift by a negative count shifts the other way.
Value bitwise(BitwiseOp op, const Value& left, const Value& right);

// `~value`; NULL stays NULL.
Value bit_not(const Value& value);

// --- Logic (OP_And, OP_Or, OP_Not, OP_IsTrue) ---------------------------------------

// Three-valued AND, OR and NOT: a value is true when it is non-zero as a
// number (sqlite3VdbeBooleanValue); NULL is unknown.
Value logical_and(const Value& left, const Value& right);
Value logical_or(const Value& left, const Value& right);
Value logical_not(const Value& value);

// `value IS TRUE` (`IS FALSE`, `IS NOT TRUE`, `IS NOT FALSE` by the caller's
// negation): the truth of value, `if_null` for NULL.
bool is_true(const Value& value, bool if_null);

// --- Concatenation and CAST (OP_Concat, sqlite3VdbeMemCast) -------------------------

// `left || right`: the text forms of both, NULL if either is NULL. The
// length limit is the caller's.
Value concat(const Value& left, const Value& right);

// CAST(value AS type) with the affinity of the type name (spec §3.6).
Value cast(const Value& value, Affinity affinity);

// --- The forms of a value (sqlite3VdbeIntValue, RealValue, MemStringify) ------------

// The INTEGER of a value: TEXT and BLOB by their integer prefix, REAL
// truncated and saturated, NULL 0.
std::int64_t to_int64(const Value& value) noexcept;

// The REAL of a value: TEXT and BLOB by their longest numeric prefix,
// NULL 0.0.
double to_double(const Value& value);

// The text of a value as column_text gives it: numbers rendered (spec
// §3.7), TEXT and BLOB bytes as they are, NULL empty.
std::string to_text(const Value& value);

}  // namespace sql
}  // namespace sqlite_mt

#endif  // SQLITE_MT_SQL_VALUE_H
