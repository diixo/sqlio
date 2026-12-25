#include "sql/functions.h"

#include "sql/number.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

namespace sqlio {
namespace sql {
namespace {

using Type = Value::Type;
using Byte = unsigned char;

constexpr std::int64_t kLargest = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kSmallest = std::numeric_limits<std::int64_t>::min();

const Status kIntegerOverflow(StatusCode::kError, "integer overflow");
const Status kPatternTooComplex(StatusCode::kError, "LIKE or GLOB pattern too complex");
const Status kBadEscape(StatusCode::kError, "ESCAPE expression must be a single character");

const Byte* bytes_of(const std::string& s) { return reinterpret_cast<const Byte*>(s.c_str()); }

// SQLITE_SKIP_UTF8: past one character; only a lead byte of 0xc0 or more
// takes the continuation bytes after it.
void skip_utf8(const Byte*& z) {
  if (*(z++) >= 0xc0) {
    while ((*z & 0xc0) == 0x80) ++z;
  }
}

// The character step of length() and substr(): ASCII alone, NUL stops,
// any other byte takes the continuation bytes after it.
// Returns false at the NUL.
bool step_character(const Byte*& z) {
  if (static_cast<Byte>(z[0] - 1) < 0x80 - 1) {
    ++z;
    return true;
  }
  if (z[0] == 0) return false;
  do {
    ++z;
  } while ((z[0] & 0xc0) == 0x80);
  return true;
}

// sqlite3Utf8Read on a NUL-terminated string.
std::uint32_t utf8_read(const Byte*& z) {
  static const Byte kTrans1[] = {
      0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
      0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
      0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
      0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x00, 0x00,
  };
  std::uint32_t c = *(z++);
  if (c >= 0xc0) {
    c = kTrans1[c - 0xc0];
    while ((*z & 0xc0) == 0x80) c = (c << 6) + (0x3f & *(z++));
    if (c < 0x80 || (c & 0xFFFFF800u) == 0xD800u) c = 0xFFFD;
  }
  return c;
}

// The Utf8Read macro: ASCII inline, else sqlite3Utf8Read.
std::uint32_t utf8_read_fast(const Byte*& z) { return z[0] < 0x80 ? *(z++) : utf8_read(z); }

Byte to_upper(Byte c) { return c >= 'a' && c <= 'z' ? static_cast<Byte>(c - 'a' + 'A') : c; }
Byte to_lower(Byte c) { return c >= 'A' && c <= 'Z' ? static_cast<Byte>(c - 'A' + 'a') : c; }

// --- LIKE (patternCompare) --------------------------------------------------------------

struct CompareInfo {
  std::uint32_t match_all;  // '%', or 0 when it is the escape
  std::uint32_t match_one;  // '_', or 0 when it is the escape
};

// patternCompare without its recursion. SQLite recurses at each '%' into
// every candidate position, but a call that reaches a further '%' returns
// only SQLITE_MATCH or SQLITE_NOWILDCARDMATCH, and both end every call
// above it. So only the latest '%' ever tries another candidate: keeping
// its search state replaces the recursion, with the same result and
// without one stack frame per '%' (a pattern of "%a" to the length limit
// overflows a 1 MiB stack in SQLite's recursive form).
bool pattern_matches(const Byte* pattern, const Byte* string, const CompareInfo& info, std::uint32_t match_other) {
  const std::uint32_t match_one = info.match_one;
  const std::uint32_t match_all = info.match_all;
  // The candidate search of the latest '%'.
  bool searching = false;
  std::uint32_t first = 0;         // the pattern character after the '%'s
  const Byte* after = nullptr;     // the pattern after `first`
  const Byte* resume = nullptr;    // where the search for `first` goes on
  char stop[3] = {0, 0, 0};        // `first` in both cases, when it is ASCII
  Byte nx = 0;                     // the next pattern byte in both cases, or 0
  Byte ny = 0;
  const Byte* p = pattern;
  const Byte* s = string;
  for (;;) {
    // Match from p and s until the pattern ends, it fails, or a '%' starts
    // a new search.
    const Byte* escaped = nullptr;  // one past the last escaped pattern character
    for (;;) {
      std::uint32_t c = utf8_read_fast(p);
      if (c == 0) {
        if (*s == 0) return true;
        break;  // SQLITE_NOMATCH
      }
      if (c == match_all) {
        // Skip further '%', and one input character for each '_' among them.
        while ((c = utf8_read_fast(p)) == match_all || (c == match_one && match_one != 0)) {
          if (c == match_one && utf8_read(s) == 0) return false;  // SQLITE_NOWILDCARDMATCH
        }
        if (c == 0) return true;
        if (c == match_other) {
          c = utf8_read(p);
          if (c == 0) return false;
        }
        searching = true;
        first = c;
        after = p;
        resume = s;
        if (c < 0x80) {
          // Candidates start with c in either case; the character after
          // them is checked inline when it is ordinary.
          stop[0] = static_cast<char>(to_upper(static_cast<Byte>(c)));
          stop[1] = static_cast<char>(to_lower(static_cast<Byte>(c)));
          nx = after[0];
          ny = nx;
          if (nx >= 0x80 || nx == match_all || nx == match_one || nx == match_other) nx = 0;
          nx = to_upper(nx);
          ny = to_lower(ny);
        }
        break;
      }
      if (c == match_other) {
        c = utf8_read(p);
        if (c == 0) break;  // SQLITE_NOMATCH
        escaped = p;
      }
      const std::uint32_t c2 = utf8_read_fast(s);
      if (c == c2) continue;
      if (c < 0x80 && c2 < 0x80 && to_lower(static_cast<Byte>(c)) == to_lower(static_cast<Byte>(c2))) continue;
      if (c == match_one && p != escaped && c2 != 0) continue;
      break;  // SQLITE_NOMATCH
    }
    // SQLITE_NOMATCH, or a new search: the next candidate of the latest '%'.
    if (!searching) return false;
    if (first < 0x80) {
      for (;;) {
        resume += std::strcspn(reinterpret_cast<const char*>(resume), stop);
        if (resume[0] == 0) return false;  // SQLITE_NOWILDCARDMATCH
        ++resume;
        if (nx != 0 && resume[0] != nx && resume[0] != ny) continue;
        break;
      }
    } else {
      for (;;) {
        const std::uint32_t c2 = utf8_read_fast(resume);
        if (c2 == 0) return false;  // SQLITE_NOWILDCARDMATCH
        if (c2 == first) break;
      }
    }
    p = after;
    s = resume;
  }
}

// The byte count sqlite3_value_bytes gives: a number's text, 0 for NULL.
std::size_t value_bytes(const Value& v) {
  switch (v.type) {
    case Type::kText:
    case Type::kBlob: return v.bytes.size();
    case Type::kInteger:
    case Type::kReal: return to_text(v).size();
    case Type::kNull: break;
  }
  return 0;
}

Result<Value> like_impl(const Value& string, const Value& pattern, const Value* escape, std::size_t max_pattern_bytes) {
  if (value_bytes(pattern) > max_pattern_bytes) return kPatternTooComplex;
  CompareInfo info{'%', '_'};
  std::uint32_t escape_char = 0;
  if (escape != nullptr) {
    if (escape->type == Type::kNull) return Value::null();
    const std::string text = to_text(*escape);
    const Byte* z = bytes_of(text);
    int characters = 0;
    for (const Byte* p = z; *p != 0; ++characters) skip_utf8(p);
    if (characters != 1) return kBadEscape;
    escape_char = utf8_read(z);
    if (escape_char == info.match_all) info.match_all = 0;
    if (escape_char == info.match_one) info.match_one = 0;
  }
  if (pattern.type == Type::kNull || string.type == Type::kNull) return Value::null();
  const std::string p = to_text(pattern);
  const std::string s = to_text(string);
  return Value::of_integer(pattern_matches(bytes_of(p), bytes_of(s), info, escape_char) ? 1 : 0);
}

// "%#!.*f" (etFLOAT with the '#' and '!' flags) for a finite r and
// 0 <= precision <= 30.
std::string format_fixed(double r, int precision) {
  const int i_round = -precision;
  const FpDecode s = fp_decode(r, i_round, 20);
  std::string out;
  // '#' with %f drops the sign of a value displayed as zero.
  if (s.sign == '-' && s.decimal_point > i_round) out += '-';
  int e2 = s.decimal_point - 1;
  int j = 0;
  if (e2 < 0) {
    out += '0';
  } else {
    j = e2 + 1 < s.n ? e2 + 1 : s.n;
    out.append(s.digits, 0, static_cast<std::size_t>(j));
    e2 -= j;
    if (e2 >= 0) {
      out.append(static_cast<std::size_t>(e2 + 1), '0');
      e2 = -1;
    }
  }
  out += '.';
  if (e2 < -1 && precision > 0) {
    const int nn = -1 - e2 < precision ? -1 - e2 : precision;
    out.append(static_cast<std::size_t>(nn), '0');
    precision -= nn;
  }
  if (precision > 0) {
    int nn = s.n - j;
    if (nn > precision) nn = precision;
    if (nn > 0) out.append(s.digits, static_cast<std::size_t>(j), static_cast<std::size_t>(nn));
  }
  // '!' removes trailing zeros but keeps one digit after the point.
  while (out.back() == '0') out.pop_back();
  if (out.back() == '.') out += '0';
  return out;
}

Value substr_impl(const Value& x, const Value& start, const Value* length) {
  const bool blob = x.type == Type::kBlob;
  std::int64_t p1 = to_int64(start);
  std::int64_t len = 0;
  std::string text;
  if (blob) {
    len = static_cast<std::int64_t>(x.bytes.size());
  } else {
    if (x.type == Type::kNull) return Value::null();
    text = to_text(x);
    if (p1 < 0) {
      for (const Byte* z = bytes_of(text); *z != 0; ++len) skip_utf8(z);
    }
  }
  std::int64_t p2 = kLargest;
  if (length != nullptr) {
    p2 = to_int64(*length);
    if (p2 == 0 && length->type == Type::kNull) return Value::null();
  }
  if (p1 == 0 && start.type == Type::kNull) return Value::null();
  if (p1 < 0) {
    p1 += len;
    if (p1 < 0) {
      if (p2 < 0) {
        p2 = 0;
      } else if (length != nullptr) {
        p2 += p1;
      }
      p1 = 0;
    }
  } else if (p1 > 0) {
    --p1;
  } else if (p2 > 0) {
    --p2;
  }
  if (p2 < 0) {
    if (p2 < -p1) {
      p2 = p1;
    } else {
      p2 = -p2;
    }
    p1 -= p2;
  }
  if (blob) {
    if (p1 >= len) {
      p1 = 0;
      p2 = 0;
    } else if (p2 > len - p1) {
      p2 = len - p1;
    }
    return Value::of_blob(x.bytes.substr(static_cast<std::size_t>(p1), static_cast<std::size_t>(p2)));
  }
  const Byte* z = bytes_of(text);
  for (; p1 > 0; --p1) {
    if (!step_character(z)) break;
  }
  const Byte* z2 = z;
  for (; p2 > 0; --p2) {
    if (!step_character(z2)) break;
  }
  return Value::of_text(std::string(reinterpret_cast<const char*>(z), static_cast<std::size_t>(z2 - z)));
}

Value round_impl(const Value& x, std::int64_t digits) {
  if (x.type == Type::kNull) return Value::null();
  double r = to_double(x);
  if (r >= -4503599627370496.0 && r <= +4503599627370496.0) {
    r = text_to_real(format_fixed(r, static_cast<int>(digits))).value;
  }
  return Value::of_real(r);
}

Value case_fold(const Value& x, Byte (*fold)(Byte)) {
  if (x.type == Type::kNull) return Value::null();
  std::string text = to_text(x);
  for (char& c : text) c = static_cast<char>(fold(static_cast<Byte>(c)));
  return Value::of_text(std::move(text));
}

}  // namespace

Value quote_function(const Value& x) {
  static const char kHex[] = "0123456789ABCDEF";
  switch (x.type) {
    case Type::kNull: return Value::of_text("NULL");
    case Type::kInteger: return Value::of_text(int64_to_text(x.integer));
    case Type::kReal: {
      // "%!0.17g": the '0' flag shows an infinity as 9.0e+999 (a NaN is
      // never stored: it is NULL).
      if (std::isinf(x.real)) return Value::of_text(x.real < 0 ? "-9.0e+999" : "9.0e+999");
      return Value::of_text(real_to_text(x.real));
    }
    case Type::kText: {
      // %Q of the text as a C string: it ends at the first NUL.
      const std::size_t end = x.bytes.find('\0');
      const std::string_view text(x.bytes.data(), end == std::string::npos ? x.bytes.size() : end);
      std::string out;
      out.reserve(text.size() + 2);
      out += '\'';
      for (const char c : text) {
        out += c;
        if (c == '\'') out += '\'';
      }
      out += '\'';
      return Value::of_text(std::move(out));
    }
    case Type::kBlob: {
      std::string out;
      out.reserve(x.bytes.size() * 2 + 3);
      out += "X'";
      for (const char c : x.bytes) {
        const auto b = static_cast<unsigned char>(c);
        out += kHex[b >> 4];
        out += kHex[b & 0x0F];
      }
      out += '\'';
      return Value::of_text(std::move(out));
    }
  }
  return Value::of_text("NULL");
}

Value compileoption_used_function(const Value& name) {
  // sqlite3_compileoption_used: no option is compiled in. Its argument is
  // read as text (sqlite3_value_text), so only NULL gives NULL.
  if (name.type == Type::kNull) return Value::null();
  return Value::of_integer(0);
}

Value typeof_function(const Value& x) {
  switch (x.type) {
    case Type::kInteger: return Value::of_text("integer");
    case Type::kReal: return Value::of_text("real");
    case Type::kText: return Value::of_text("text");
    case Type::kBlob: return Value::of_text("blob");
    case Type::kNull: break;
  }
  return Value::of_text("null");
}

Value length_function(const Value& x) {
  switch (x.type) {
    case Type::kBlob:
    case Type::kInteger:
    case Type::kReal: return Value::of_integer(static_cast<std::int64_t>(value_bytes(x)));
    case Type::kText: {
      const Byte* z = bytes_of(x.bytes);
      std::int64_t characters = 0;
      while (step_character(z)) ++characters;
      return Value::of_integer(characters);
    }
    case Type::kNull: break;
  }
  return Value::null();
}

Result<Value> abs_function(const Value& x) {
  switch (x.type) {
    case Type::kInteger:
      if (x.integer == kSmallest) return kIntegerOverflow;
      return Value::of_integer(x.integer < 0 ? -x.integer : x.integer);
    case Type::kNull: return Value::null();
    default: break;
  }
  const double r = to_double(x);
  return Value::of_real(std::signbit(r) ? -r : r);
}

Value lower_function(const Value& x) { return case_fold(x, to_lower); }
Value upper_function(const Value& x) { return case_fold(x, to_upper); }

Value nullif_function(const Value& x, const Value& y, Collation collation) {
  return sqlite_format::compare_values(x, y, collation) != 0 ? x : Value::null();
}

Value substr_function(const Value& x, const Value& start) { return substr_impl(x, start, nullptr); }

Value substr_function(const Value& x, const Value& start, const Value& length) {
  return substr_impl(x, start, &length);
}

Value round_function(const Value& x) { return round_impl(x, 0); }

Value round_function(const Value& x, const Value& digits) {
  if (digits.type == Type::kNull) return Value::null();
  std::int64_t n = to_int64(digits);
  if (n > 30) n = 30;
  if (n < 0) n = 0;
  return round_impl(x, n);
}

Result<Value> like(const Value& string, const Value& pattern, std::size_t max_pattern_bytes) {
  return like_impl(string, pattern, nullptr, max_pattern_bytes);
}

Result<Value> like(const Value& string, const Value& pattern, const Value& escape, std::size_t max_pattern_bytes) {
  return like_impl(string, pattern, &escape, max_pattern_bytes);
}

}  // namespace sql
}  // namespace sqlio
