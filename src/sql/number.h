#ifndef SQLITE_MT_SQL_NUMBER_H
#define SQLITE_MT_SQL_NUMBER_H

// Numbers and text as SQLite 3.55.0 converts them (docs/sql/spec.md §3.5,
// §3.6, §3.7; roadmap M4-2). The conversions are SQLite's own, not the C
// library's: text to REAL takes at most about 19 significant digits and
// finds the nearest double with 96-bit approximations of powers of ten
// (sqlite3AtoF, sqlite3Fp10Convert2); REAL to text extracts about 18
// approximate digits and rounds them in decimal (sqlite3FpDecode), then
// lays them out as "%!.17g" does. Differential tests check every function
// here against the pinned SQLite on millions of values.

#include <cstdint>
#include <string>
#include <string_view>

namespace sqlite_mt {
namespace sql {

// SQLite's isspace: space, \t, \n, \v, \f, \r.
bool is_space(char c) noexcept;

// --- Text to REAL (sqlite3AtoF) -----------------------------------------------------

// The value of `text` read as SQLite reads a real number, up to the end or a
// NUL byte. Leading and trailing spaces are allowed; "inf" (any case, with
// an optional sign, and nothing after it) is infinity. The result says how
// much of the text is a number, with SQLite's bits:
//   valid (> 0):   the whole text is a number;
//   prefix_only:   a prefix is a number, followed by other text;
//   none (0):      no prefix is a number (the value is 0.0).
struct RealParse {
  double value = 0.0;
  bool any_prefix = false;   // bit 0: some prefix is a number
  bool not_integer = false;  // bit 1: a point, an exponent or "inf"
  bool exact_zero = false;   // bit 2: exactly zero, not an underflow
  bool many_digits = false;  // bit 3: more than about 19 significant digits
  bool special = false;      // bit 4: infinity
  bool whole = false;        // the whole text is a number (SQLite's result > 0)
};
RealParse text_to_real(std::string_view text);

// --- Text to INTEGER (sqlite3Atoi64) ------------------------------------------------

// SQLite's result codes for reading a decimal integer.
enum class IntParse {
  kNoDigits = -1,    // not even a prefix is an integer (value 0)
  kOk = 0,           // the whole text is an integer that fits
  kExtraText = 1,    // an integer that fits, followed by other text
  kOverflow = 2,     // too large (value saturated)
  kPlus2Pow63 = 3,   // exactly 9223372036854775808 (value INT64_MAX)
};
// Leading spaces, an optional sign, decimal digits, trailing spaces; up to
// the end or a NUL byte. `*value` gets the integer, saturated on overflow.
IntParse text_to_int64(std::string_view text, std::int64_t* value) noexcept;

// --- Doubles and decimal digits -----------------------------------------------------

// The nearest double to d * 10^p as SQLite computes it (sqlite3Fp10Convert2;
// d > 0). 0.0 below the range, infinity above it.
double decimal_to_double(std::uint64_t d, std::int64_t p) noexcept;

// sqlite3FpDecode: the decimal digits of r. iRound <= 0 rounds to -iRound
// digits after the point (at most mx_round digits); iRound > 0 rounds to
// min(iRound, mx_round) significant digits, with SQLite's shortening at 17.
struct FpDecode {
  char sign = '+';       // '+' or '-' ('+' for every zero)
  int special = 0;       // 0, 1 infinity, 2 NaN
  int n = 0;             // number of significant digits in `digits`
  int decimal_point = 0; // position of the decimal point relative to digits
  std::string digits;    // n digits, no trailing zeros
};
FpDecode fp_decode(double r, int i_round, int mx_round) noexcept;

// --- REAL to text ("%!.17g") --------------------------------------------------------

// A REAL as SQLite renders it in text (vdbeMemRenderNum with 17 digits):
// "0.1", "0.33333333333333332" (SQLite's digits for 1/3), "1.0e+20", "100.0", "Inf", "-Inf". NaN is
// never a stored value (it becomes NULL) and renders as "NaN".
std::string real_to_text(double r);

// An INTEGER's decimal text.
std::string int64_to_text(std::int64_t v);

// The tables of powers of ten the conversions use, for the test that checks
// them constant by constant against SQLite's.
struct PowerOfTenTables {
  const std::uint64_t* base;      // 27 entries
  const std::uint64_t* scale;     // 26 entries
  const std::uint32_t* scale_lo;  // 26 entries
};
PowerOfTenTables power_of_ten_tables() noexcept;

}  // namespace sql
}  // namespace sqlite_mt

#endif  // SQLITE_MT_SQL_NUMBER_H
