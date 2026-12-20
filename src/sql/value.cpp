#include "sql/value.h"

#include "sql/number.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace sqlite_mt {
namespace sql {
namespace {

using Type = Value::Type;

constexpr std::int64_t kLargest = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kSmallest = std::numeric_limits<std::int64_t>::min();

bool is_text_or_blob(const Value& v) noexcept { return v.type == Type::kText || v.type == Type::kBlob; }

// sqlite3RealToI64: the nearest integer, saturated, without undefined
// conversions.
std::int64_t real_to_i64(double r) noexcept {
  if (r < -9223372036854774784.0) return kSmallest;
  if (r > +9223372036854774784.0) return kLargest;
  return static_cast<std::int64_t>(r);
}

// sqlite3RealSameAsInt: r is i (i obtained from r) and |i| < 2^51, or r is
// a zero of either sign.
bool real_same_as_int(double r, std::int64_t i) noexcept {
  const double back = static_cast<double>(i);
  return r == 0.0 || (std::memcmp(&r, &back, sizeof r) == 0 && i >= -2251799813685248LL && i < 2251799813685248LL);
}

// sqlite3AddInt64, sqlite3SubInt64, sqlite3MulInt64: *a op b, or false
// (with *a unchanged) on overflow.
bool add_int64(std::int64_t* a, std::int64_t b) noexcept {
  const std::int64_t x = *a;
  if (b >= 0) {
    if (x > 0 && kLargest - x < b) return false;
  } else {
    if (x < 0 && -(x + kLargest) > b + 1) return false;
  }
  *a = x + b;
  return true;
}

bool subtract_int64(std::int64_t* a, std::int64_t b) noexcept {
  if (b == kSmallest) {
    if (*a >= 0) return false;
    *a -= b;
    return true;
  }
  return add_int64(a, -b);
}

bool multiply_int64(std::int64_t* a, std::int64_t b) noexcept {
  const std::int64_t x = *a;
  if (b > 0) {
    if (x > kLargest / b) return false;
    if (x < kSmallest / b) return false;
  } else if (b < 0) {
    if (x > 0) {
      if (b < kSmallest / x) return false;
    } else if (x < 0) {
      if (b == kSmallest) return false;
      if (x == kSmallest) return false;
      if (-x > kLargest / -b) return false;
    }
  }
  *a = x * b;
  return true;
}

// sqlite3VdbeIntegerAffinity on a REAL: an INTEGER if the REAL is exactly
// one, other than the largest and (from text) the smallest, and not -0.0.
void integer_affinity(Value* v, bool from_text) noexcept {
  const double r = v->real;
  const std::int64_t ix = real_to_i64(r);
  if (r == static_cast<double>(ix) && ix < kLargest && (!from_text || ix > kSmallest) &&
      (ix != 0 || !std::signbit(r))) {
    *v = Value::of_integer(ix);
  }
}

// alsoAnInt: the INTEGER the text of a REAL r also is, if any.
bool also_an_int(const std::string& text, double r, std::int64_t* out) noexcept {
  const std::int64_t ix = real_to_i64(r);
  if (real_same_as_int(r, ix)) {
    *out = ix;
    return true;
  }
  return text_to_int64(text, out) == IntParse::kOk;
}

// applyNumericAffinity on a TEXT: a number if the whole text is a
// well-formed finite number, else unchanged.
void apply_numeric_affinity(Value* v, bool try_for_int) {
  const RealParse parse = text_to_real(v->bytes);
  if (!parse.whole || parse.special) return;
  std::int64_t ix = 0;
  if (!parse.not_integer && also_an_int(v->bytes, parse.value, &ix)) {
    *v = Value::of_integer(ix);
  } else {
    *v = Value::of_real(parse.value);
    if (try_for_int) integer_affinity(v, true);
  }
}

// A number's text (sqlite3VdbeMemStringify).
std::string number_text(const Value& v) {
  return v.type == Type::kInteger ? int64_to_text(v.integer) : real_to_text(v.real);
}

// numericType on a TEXT or BLOB (computeNumericType): true and *out set if
// it counts as an INTEGER, false if as a REAL.
bool text_is_integer(const std::string& text, std::int64_t* out) {
  const RealParse parse = text_to_real(text);
  if (parse.not_integer) return false;
  const IntParse code = text_to_int64(text, out);
  return parse.whole ? code == IntParse::kOk : static_cast<int>(code) <= static_cast<int>(IntParse::kExtraText);
}

// sqlite3VdbeBooleanValue: 0 false, 1 true, if_null for NULL.
int boolean_value(const Value& v, int if_null) {
  if (v.type == Type::kInteger) return v.integer != 0;
  if (v.type == Type::kNull) return if_null;
  return to_double(v) != 0.0;
}

Value from_logic(int v) { return v == 2 ? Value::null() : Value::of_integer(v); }

}  // namespace

bool is_numeric(Affinity affinity) noexcept {
  return affinity == Affinity::kNumeric || affinity == Affinity::kInteger || affinity == Affinity::kReal;
}

Affinity affinity_of_type(std::string_view type_name) noexcept {
  constexpr auto word = [](char a, char b, char c, char d) {
    return (static_cast<std::uint32_t>(a) << 24) + (static_cast<std::uint32_t>(b) << 16) +
           (static_cast<std::uint32_t>(c) << 8) + static_cast<std::uint32_t>(d);
  };
  std::uint32_t h = 0;
  Affinity affinity = Affinity::kNumeric;
  for (const char ch : type_name) {
    if (ch == '\0') break;  // SQLite reads the name as a C string
    auto x = static_cast<unsigned char>(ch);
    if (x >= 'A' && x <= 'Z') x = static_cast<unsigned char>(x - 'A' + 'a');
    h = (h << 8) + x;
    if (h == word('c', 'h', 'a', 'r') || h == word('c', 'l', 'o', 'b') || h == word('t', 'e', 'x', 't')) {
      affinity = Affinity::kText;
    } else if (h == word('b', 'l', 'o', 'b') && (affinity == Affinity::kNumeric || affinity == Affinity::kReal)) {
      affinity = Affinity::kBlob;
    } else if ((h == word('r', 'e', 'a', 'l') || h == word('f', 'l', 'o', 'a') || h == word('d', 'o', 'u', 'b')) &&
               affinity == Affinity::kNumeric) {
      affinity = Affinity::kReal;
    } else if ((h & 0x00FFFFFFu) == ((static_cast<std::uint32_t>('i') << 16) + ('n' << 8) + 't')) {
      return Affinity::kInteger;
    }
  }
  return affinity;
}

Value apply_column_affinity(Value value, Affinity affinity) {
  if (is_numeric(affinity)) {
    if (value.type == Type::kReal) {
      integer_affinity(&value, false);
    } else if (value.type == Type::kText) {
      apply_numeric_affinity(&value, true);
    }
    if (affinity == Affinity::kReal && value.type == Type::kInteger) {
      value = Value::of_real(static_cast<double>(value.integer));
    }
  } else if (affinity == Affinity::kText) {
    if (value.type == Type::kInteger || value.type == Type::kReal) value = Value::of_text(number_text(value));
  }
  return value;
}

Affinity comparison_affinity(Affinity left, Affinity right) noexcept {
  if (left != Affinity::kNone && right != Affinity::kNone) {
    return is_numeric(left) || is_numeric(right) ? Affinity::kNumeric : Affinity::kBlob;
  }
  return left == Affinity::kNone ? right : left;
}

Value compare(CompareOp op, const Value& left, const Value& right, Affinity affinity, Collation collation) {
  if (left.type == Type::kNull || right.type == Type::kNull) return Value::null();
  Value a = left;
  Value b = right;
  if (a.type == Type::kText || b.type == Type::kText) {
    if (is_numeric(affinity)) {
      if (a.type == Type::kText) apply_numeric_affinity(&a, false);
      if (b.type == Type::kText) apply_numeric_affinity(&b, false);
    } else if (affinity == Affinity::kText) {
      if (a.type == Type::kInteger || a.type == Type::kReal) a = Value::of_text(number_text(a));
      if (b.type == Type::kInteger || b.type == Type::kReal) b = Value::of_text(number_text(b));
    }
  }
  const int res = sqlite_format::compare_values(a, b, collation);
  bool result = false;
  switch (op) {
    case CompareOp::kEq: result = res == 0; break;
    case CompareOp::kNe: result = res != 0; break;
    case CompareOp::kLt: result = res < 0; break;
    case CompareOp::kLe: result = res <= 0; break;
    case CompareOp::kGt: result = res > 0; break;
    case CompareOp::kGe: result = res >= 0; break;
  }
  return Value::of_integer(result ? 1 : 0);
}

bool is_same(const Value& left, const Value& right, Affinity affinity, Collation collation) {
  if (left.type == Type::kNull || right.type == Type::kNull) {
    return left.type == Type::kNull && right.type == Type::kNull;
  }
  return compare(CompareOp::kEq, left, right, affinity, collation).integer != 0;
}

Value arithmetic(ArithmeticOp op, const Value& left, const Value& right) {
  if (left.type == Type::kNull || right.type == Type::kNull) return Value::null();
  std::int64_t a = left.integer;  // valid when the operand counts as an INTEGER
  std::int64_t b = right.integer;
  bool a_int = left.type == Type::kInteger;
  bool b_int = right.type == Type::kInteger;
  if (is_text_or_blob(left)) a_int = text_is_integer(left.bytes, &a);
  if (is_text_or_blob(right)) b_int = text_is_integer(right.bytes, &b);

  if (a_int && b_int) {  // int_math: a op b, or on to fp_math
    bool done = true;
    switch (op) {
      case ArithmeticOp::kAdd: done = add_int64(&a, b); break;
      case ArithmeticOp::kSubtract: done = subtract_int64(&a, b); break;
      case ArithmeticOp::kMultiply: done = multiply_int64(&a, b); break;
      case ArithmeticOp::kDivide:
        if (b == 0) return Value::null();
        if (b == -1 && a == kSmallest) {
          done = false;
        } else {
          a /= b;
        }
        break;
      case ArithmeticOp::kRemainder:
        if (b == 0) return Value::null();
        if (b == -1) b = 1;
        a %= b;
        break;
    }
    if (done) return Value::of_integer(a);
  }

  // fp_math
  double r = to_double(left);
  const double s = to_double(right);
  switch (op) {
    case ArithmeticOp::kAdd: r += s; break;
    case ArithmeticOp::kSubtract: r -= s; break;
    case ArithmeticOp::kMultiply: r *= s; break;
    case ArithmeticOp::kDivide:
      if (s == 0.0) return Value::null();
      r /= s;
      break;
    case ArithmeticOp::kRemainder: {
      const std::int64_t x = to_int64(left);
      std::int64_t y = to_int64(right);
      if (y == 0) return Value::null();
      if (y == -1) y = 1;
      r = static_cast<double>(x % y);
      break;
    }
  }
  if (std::isnan(r)) return Value::null();
  return Value::of_real(r);
}

Value negate(const Value& value) { return arithmetic(ArithmeticOp::kSubtract, Value::of_integer(0), value); }

Value bitwise(BitwiseOp op, const Value& left, const Value& right) {
  if (left.type == Type::kNull || right.type == Type::kNull) return Value::null();
  std::int64_t a = to_int64(left);
  std::int64_t b = to_int64(right);
  if (op == BitwiseOp::kAnd) {
    a &= b;
  } else if (op == BitwiseOp::kOr) {
    a |= b;
  } else if (b != 0) {
    bool shift_left = op == BitwiseOp::kShiftLeft;
    if (b < 0) {  // a negative count shifts the other way
      shift_left = !shift_left;
      b = b > -64 ? -b : 64;
    }
    if (b >= 64) {
      a = (a >= 0 || shift_left) ? 0 : -1;
    } else {
      std::uint64_t u = 0;
      std::memcpy(&u, &a, sizeof u);
      if (shift_left) {
        u <<= b;
      } else {
        u >>= b;
        if (a < 0) u |= ~std::uint64_t{0} << (64 - b);  // sign extension
      }
      std::memcpy(&a, &u, sizeof a);
    }
  }
  return Value::of_integer(a);
}

Value bit_not(const Value& value) {
  if (value.type == Type::kNull) return Value::null();
  return Value::of_integer(~to_int64(value));
}

Value logical_and(const Value& left, const Value& right) {
  static const int kAnd[] = {0, 0, 0, 0, 1, 2, 0, 2, 2};
  return from_logic(kAnd[boolean_value(left, 2) * 3 + boolean_value(right, 2)]);
}

Value logical_or(const Value& left, const Value& right) {
  static const int kOr[] = {0, 1, 2, 1, 1, 1, 2, 1, 2};
  return from_logic(kOr[boolean_value(left, 2) * 3 + boolean_value(right, 2)]);
}

Value logical_not(const Value& value) {
  if (value.type == Type::kNull) return Value::null();
  return Value::of_integer(boolean_value(value, 0) == 0 ? 1 : 0);
}

bool is_true(const Value& value, bool if_null) { return boolean_value(value, if_null ? 1 : 0) != 0; }

Value concat(const Value& left, const Value& right) {
  if (left.type == Type::kNull || right.type == Type::kNull) return Value::null();
  return Value::of_text(to_text(left) + to_text(right));
}

Value cast(const Value& value, Affinity affinity) {
  if (value.type == Type::kNull) return value;
  switch (affinity) {
    case Affinity::kBlob:
      return value.type == Type::kBlob ? value : Value::of_blob(to_text(value));
    case Affinity::kText:
      return value.type == Type::kText ? value : Value::of_text(to_text(value));
    case Affinity::kInteger:
      return Value::of_integer(to_int64(value));
    case Affinity::kReal:
      return Value::of_real(to_double(value));
    case Affinity::kNumeric: {  // sqlite3VdbeMemNumerify
      if (!is_text_or_blob(value)) return value;
      const RealParse parse = text_to_real(value.bytes);
      std::int64_t ix = 0;
      if (!parse.not_integer &&
          static_cast<int>(text_to_int64(value.bytes, &ix)) < static_cast<int>(IntParse::kOverflow)) {
        return Value::of_integer(ix);
      }
      ix = real_to_i64(parse.value);
      if (real_same_as_int(parse.value, ix)) return Value::of_integer(ix);
      return Value::of_real(parse.value);
    }
    case Affinity::kNone:
      break;
  }
  return value;  // no CAST type name has no affinity
}

std::int64_t to_int64(const Value& value) noexcept {
  switch (value.type) {
    case Type::kInteger: return value.integer;
    case Type::kReal: return real_to_i64(value.real);
    case Type::kText:
    case Type::kBlob: {
      std::int64_t v = 0;
      text_to_int64(value.bytes, &v);
      return v;
    }
    case Type::kNull: break;
  }
  return 0;
}

double to_double(const Value& value) {
  switch (value.type) {
    case Type::kReal: return value.real;
    case Type::kInteger: return static_cast<double>(value.integer);
    case Type::kText:
    case Type::kBlob: return text_to_real(value.bytes).value;
    case Type::kNull: break;
  }
  return 0.0;
}

std::string to_text(const Value& value) {
  switch (value.type) {
    case Type::kInteger:
    case Type::kReal: return number_text(value);
    case Type::kText:
    case Type::kBlob: return value.bytes;
    case Type::kNull: break;
  }
  return std::string();
}

}  // namespace sql
}  // namespace sqlite_mt
