#include "sql/number.h"

#include <cstring>
#include <limits>

namespace sqlite_mt {
namespace sql {
namespace {

// --- Tables of powers of ten ----------------------------------------------------------

// Derived by exact arithmetic (scratch script derive_pow10.py) and checked
// equal to SQLite 3.55.0's powerOfTen() tables: kBase[k] = 10^k scaled to
// 64 bits (exact); kScale[g + 13] = 10^(27 g) scaled to 96 bits and rounded
// to nearest, high 64 bits in kScale and low 32 in kScaleLo, except entry
// 13, which is 10^-1 truncated (SQLite's special case).
constexpr std::uint64_t kBase[27] = {
    0x8000000000000000ull,  // 1e0
    0xa000000000000000ull,  // 1e1
    0xc800000000000000ull,  // 1e2
    0xfa00000000000000ull,  // 1e3
    0x9c40000000000000ull,  // 1e4
    0xc350000000000000ull,  // 1e5
    0xf424000000000000ull,  // 1e6
    0x9896800000000000ull,  // 1e7
    0xbebc200000000000ull,  // 1e8
    0xee6b280000000000ull,  // 1e9
    0x9502f90000000000ull,  // 1e10
    0xba43b74000000000ull,  // 1e11
    0xe8d4a51000000000ull,  // 1e12
    0x9184e72a00000000ull,  // 1e13
    0xb5e620f480000000ull,  // 1e14
    0xe35fa931a0000000ull,  // 1e15
    0x8e1bc9bf04000000ull,  // 1e16
    0xb1a2bc2ec5000000ull,  // 1e17
    0xde0b6b3a76400000ull,  // 1e18
    0x8ac7230489e80000ull,  // 1e19
    0xad78ebc5ac620000ull,  // 1e20
    0xd8d726b7177a8000ull,  // 1e21
    0x878678326eac9000ull,  // 1e22
    0xa968163f0a57b400ull,  // 1e23
    0xd3c21bcecceda100ull,  // 1e24
    0x84595161401484a0ull,  // 1e25
    0xa56fa5b99019a5c8ull,  // 1e26
};
constexpr std::uint64_t kScale[26] = {
    0x8049a4ac0c5811aeull,  // 1e-351
    0xcf42894a5dce35eaull,  // 1e-324
    0xa76c582338ed2621ull,  // 1e-297
    0x873e4f75e2224e68ull,  // 1e-270
    0xda7f5bf590966848ull,  // 1e-243
    0xb080392cc4349decull,  // 1e-216
    0x8e938662882af53eull,  // 1e-189
    0xe65829b3046b0afaull,  // 1e-162
    0xba121a4650e4ddebull,  // 1e-135
    0x964e858c91ba2655ull,  // 1e-108
    0xf2d56790ab41c2a2ull,  // 1e-81
    0xc428d05aa4751e4cull,  // 1e-54
    0x9e74d1b791e07e48ull,  // 1e-27
    0xccccccccccccccccull,  // 1e-1
    0xcecb8f27f4200f3aull,  // 1e27
    0xa70c3c40a64e6c51ull,  // 1e54
    0x86f0ac99b4e8dafdull,  // 1e81
    0xda01ee641a708de9ull,  // 1e108
    0xb01ae745b101e9e4ull,  // 1e135
    0x8e41ade9fbebc27dull,  // 1e162
    0xe5d3ef282a242e81ull,  // 1e189
    0xb9a74a0637ce2ee1ull,  // 1e216
    0x95f83d0a1fb69cd9ull,  // 1e243
    0xf24a01a73cf2dccfull,  // 1e270
    0xc3b8358109e84f07ull,  // 1e297
    0x9e19db92b4e31ba9ull,  // 1e324
};
constexpr std::uint32_t kScaleLo[26] = {
    0x205b896du,  // 1e-351
    0x52064cadu,  // 1e-324
    0xaf2af2b8u,  // 1e-297
    0x5a7744a7u,  // 1e-270
    0xaf39a475u,  // 1e-243
    0xbd8d794eu,  // 1e-216
    0x547eb47bu,  // 1e-189
    0x0cb4a5a3u,  // 1e-162
    0x92f34d62u,  // 1e-135
    0x3a6a07f9u,  // 1e-108
    0xfae27299u,  // 1e-81
    0xaa97e14cu,  // 1e-54
    0x775ea265u,  // 1e-27
    0xccccccccu,  // 1e-1
    0x00000000u,  // 1e27
    0x999090b6u,  // 1e54
    0x69a028bbu,  // 1e81
    0xe80e6f48u,  // 1e108
    0x5ec05dd0u,  // 1e135
    0x14588f14u,  // 1e162
    0x8f1668c9u,  // 1e189
    0x6d953e2cu,  // 1e216
    0x4abdaf10u,  // 1e243
    0xbc633b39u,  // 1e270
    0x0a862f81u,  // 1e297
    0x6c07a2c2u,  // 1e324
};

constexpr int kPow10First = -348;  // the range SQLite's conversions need
constexpr int kPow10Last = 347;
constexpr std::uint64_t kLargestU64 = ~std::uint64_t{0};

constexpr std::uint64_t bit(int n) { return std::uint64_t{1} << n; }

// --- 64 x 64 -> 128 bit multiplication, portable ---------------------------------------

// The high 64 bits of a * b; the low 64 bits in *lo.
std::uint64_t mul128(std::uint64_t a, std::uint64_t b, std::uint64_t* lo) noexcept {
  const std::uint64_t a1 = a >> 32, a0 = a & 0xffffffffu;
  const std::uint64_t b1 = b >> 32, b0 = b & 0xffffffffu;
  const std::uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
  const std::uint64_t middle = (p00 >> 32) + (p01 & 0xffffffffu) + (p10 & 0xffffffffu);
  *lo = (middle << 32) | (p00 & 0xffffffffu);
  return p11 + (p01 >> 32) + (p10 >> 32) + (middle >> 32);
}

// SQLite's sqlite3Multiply160: r = a * b + ((a_lo * b) >> 32) as a 128-bit
// sum; returns r >> 64 and stores (r >> 32) & 0xffffffff in *lo.
std::uint64_t mul160(std::uint64_t a, std::uint32_t a_lo, std::uint64_t b, std::uint32_t* lo) noexcept {
  std::uint64_t r_lo = 0;
  std::uint64_t r_hi = mul128(a, b, &r_lo);
  std::uint64_t t_lo = 0;
  const std::uint64_t t_hi = mul128(a_lo, b, &t_lo);  // a_lo * b < 2^96
  const std::uint64_t shifted = (t_hi << 32) | (t_lo >> 32);  // (a_lo * b) >> 32
  const std::uint64_t sum = r_lo + shifted;
  if (sum < r_lo) ++r_hi;
  *lo = static_cast<std::uint32_t>(sum >> 32);
  return r_hi;
}

int count_leading_zeros(std::uint64_t m) noexcept {
  int n = 0;
  if (m <= 0x00000000ffffffffull) { n += 32; m <<= 32; }
  if (m <= 0x0000ffffffffffffull) { n += 16; m <<= 16; }
  if (m <= 0x00ffffffffffffffull) { n += 8; m <<= 8; }
  if (m <= 0x0fffffffffffffffull) { n += 4; m <<= 4; }
  if (m <= 0x3fffffffffffffffull) { n += 2; m <<= 2; }
  if (m <= 0x7fffffffffffffffull) { n += 1; }
  return n;
}

// floor(v / 2^s) for any sign (SQLite relies on an arithmetic right shift).
std::int64_t floor_shift(std::int64_t v, int s) noexcept {
  return v >= 0 ? (v >> s) : -((-v + (std::int64_t{1} << s) - 1) >> s);
}
// floor(log2(10^p)) and floor(log10(2^p)), SQLite's approximations.
int pow10_to_2(int p) noexcept { return static_cast<int>(floor_shift(std::int64_t{p} * 108853, 15)); }
int pow2_to_10(int p) noexcept { return static_cast<int>(floor_shift(std::int64_t{p} * 78913, 18)); }

// The most significant 64 bits of 10^p (the next 32 in *lo), SQLite's
// powerOfTen() for p in [kPow10First, kPow10Last].
std::uint64_t power_of_ten(int p, std::uint32_t* lo) noexcept {
  int g = 0;
  int n = 0;
  if (p < 0) {
    if (p == -1) {
      *lo = kScaleLo[13];
      return kScale[13];
    }
    g = p / 27;
    n = p % 27;
    if (n != 0) {
      --g;
      n += 27;
    }
  } else if (p < 27) {
    *lo = 0;
    return kBase[p];
  } else {
    g = p / 27;
    n = p % 27;
  }
  const std::uint64_t s = kScale[g + 13];
  if (n == 0) {
    *lo = kScaleLo[g + 13];
    return s;
  }
  std::uint32_t l = 0;
  std::uint64_t x = mul160(s, kScaleLo[g + 13], kBase[n], &l);
  if ((bit(63) & x) == 0) {
    x = (x << 1) | ((l >> 31) & 1u);
    l = (l << 1) | 1u;
  }
  *lo = l;
  return x;
}

// m * 2^e (top bit of m set) as about n significant decimal digits:
// *d * 10^*p, SQLite's sqlite3Fp2Convert10.
void binary_to_decimal(std::uint64_t m, int e, int n, std::uint64_t* d, int* p) noexcept {
  const int q = n - 1 - pow2_to_10(e + 63);
  std::uint32_t unused = 0;
  std::uint64_t low = 0;
  std::uint64_t h = mul128(m, power_of_ten(q, &unused), &low);
  if (n == 18) {
    h >>= -(e + pow10_to_2(q) + 2);
    *d = (h + ((h << 1) & 2u)) >> 1;
  } else {
    *d = h >> -(e + pow10_to_2(q) + 1);
  }
  *p = -q;
}

bool is_digit(unsigned char c) noexcept { return c >= '0' && c <= '9'; }

bool equals_inf_ignoring_case(const unsigned char* z) noexcept {
  const char* inf = "inf";
  for (int i = 0; i < 3; ++i) {
    unsigned char c = z[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
    if (c != static_cast<unsigned char>(inf[i])) return false;
  }
  return z[3] == 0;
}

}  // namespace

bool is_space(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

double decimal_to_double(std::uint64_t d, std::int64_t p) noexcept {
  if (p < kPow10First) return 0.0;
  if (p > kPow10Last) return std::numeric_limits<double>::infinity();
  const int b = 64 - count_leading_zeros(d);
  const int lp = pow10_to_2(static_cast<int>(p));
  int e = 53 - b - lp;
  if (e > 1074) {
    if (e >= 1130) return 0.0;
    e = 1074;
  }
  const int s = -(e - (64 - b) + lp + 3);  // 8..63
  std::uint32_t pwr10_lo = 0;
  std::uint64_t pwr10_hi = power_of_ten(static_cast<int>(p), &pwr10_lo);
  if (pwr10_lo != 0) {
    ++pwr10_hi;
    pwr10_lo = ~pwr10_lo;
  }
  const std::uint64_t x = d << (64 - b);
  std::uint64_t lo = 0;
  std::uint64_t hi = mul128(x, pwr10_hi, &lo);
  const std::uint32_t mid1 = static_cast<std::uint32_t>(lo >> 32);
  std::uint64_t sticky = 1;
  if ((hi & (bit(s) - 1)) == 0) {
    std::uint64_t lo2 = 0;
    const std::uint32_t mid2 = static_cast<std::uint32_t>(mul128(x, std::uint64_t{pwr10_lo} << 32, &lo2) >> 32);
    sticky = static_cast<std::uint32_t>(mid1 - mid2) > 1u ? 1 : 0;
    if (mid1 < mid2) --hi;
  }
  std::uint64_t u = (hi >> s) | sticky;
  const int adj = u >= bit(55) - 2 ? 1 : 0;
  if (adj != 0) {
    u = (u >> adj) | (u & 1u);
    e -= adj;
  }
  std::uint64_t m = (u + 1 + ((u >> 2) & 1u)) >> 2;
  if (e <= -972) return std::numeric_limits<double>::infinity();
  if ((m & bit(52)) != 0) m = (m & ~bit(52)) | (static_cast<std::uint64_t>(1075 - e) << 52);
  double r = 0.0;
  std::memcpy(&r, &m, sizeof r);
  return r;
}

RealParse text_to_real(std::string_view text) noexcept {
  // SQLite reads a NUL-terminated string: the text ends at its first NUL.
  std::string buffer(text.substr(0, text.find('\0')));
  const unsigned char* z = reinterpret_cast<const unsigned char*>(buffer.c_str());
  bool negative = false;
  std::uint64_t s = 0;     // mantissa
  std::int64_t d = 0;      // value is s * 10^d
  unsigned state = 0;      // SQLite's mState bits
  RealParse result;
  unsigned v = 0;
  const auto finish = [&](double value, unsigned bits, bool whole) {
    result.value = value;
    result.any_prefix = (bits & 1u) != 0;
    result.not_integer = (bits & 2u) != 0;
    result.exact_zero = (bits & 4u) != 0;
    result.many_digits = (bits & 8u) != 0;
    result.special = (bits & 16u) != 0;
    result.whole = whole;
    return result;
  };

  for (;;) {  // leading spaces, then a sign or digits
    v = static_cast<unsigned>(z[0]) - '0';
    if (v < 10) break;
    if (z[0] == '-' || z[0] == '+') {
      negative = z[0] == '-';
      ++z;
      v = static_cast<unsigned>(z[0]) - '0';
      break;
    }
    if (is_space(static_cast<char>(z[0]))) {
      while (is_space(static_cast<char>(z[0]))) ++z;
      continue;
    }
    v = 10;  // no digit
    break;
  }
  if (v < 10) {
    state = 1;
    s = v;
    ++z;
    while ((v = static_cast<unsigned>(z[0]) - '0') < 10) {
      s = s * 10 + v;
      ++z;
      if (s >= (kLargestU64 - 9) / 10) {
        state = 9;
        while (is_digit(z[0])) {
          ++z;
          ++d;
        }
        break;
      }
    }
  }

  if (z[0] == '.') {
    ++z;
    if (is_digit(z[0])) {
      state |= 1;
      do {
        if (s < (kLargestU64 - 9) / 10) {
          s = s * 10 + (z[0] - '0');
          --d;
        } else {
          state = 11;
        }
      } while (is_digit(*++z));
    } else if (state == 0) {
      return finish(0.0, 0, false);
    }
    state |= 2;
  } else if (state == 0) {
    if (equals_inf_ignoring_case(z)) {
      const double inf = std::numeric_limits<double>::infinity();
      return finish(negative ? -inf : inf, 0x13, true);
    }
    return finish(0.0, 0, false);
  }

  if (z[0] == 'e' || z[0] == 'E') {
    ++z;
    int exponent_sign = 1;
    if (z[0] == '-') {
      exponent_sign = -1;
      ++z;
    } else if (z[0] == '+') {
      ++z;
    }
    if ((v = static_cast<unsigned>(z[0]) - '0') < 10) {
      std::uint64_t exponent = v;
      ++z;
      state |= 2;
      while ((v = static_cast<unsigned>(z[0]) - '0') < 10) {
        exponent = exponent * 10 + v + (exponent & (std::uint64_t{0xff} << 32));
        ++z;
      }
      const auto magnitude = static_cast<std::int64_t>(exponent & ((std::uint64_t{1} << 48) - 1));
      d += exponent_sign < 0 ? -magnitude : magnitude;
    } else {
      --z;  // back to the 'e' or the exponent's sign: not a whole number
    }
  }

  double value = 0.0;
  if (s == 0) {
    state |= 4;
  } else {
    value = decimal_to_double(s, d);
  }
  if (negative) value = -value;
  while (is_space(static_cast<char>(z[0]))) ++z;
  return finish(value, state, z[0] == 0);
}

IntParse text_to_int64(std::string_view text, std::int64_t* value) noexcept {
  const char* z = text.data();
  const char* end = text.data() + text.size();
  bool negative = false;
  while (z < end && is_space(*z)) ++z;
  if (z < end) {
    if (*z == '-') {
      negative = true;
      ++z;
    } else if (*z == '+') {
      ++z;
    }
  }
  const char* start = z;
  while (z < end && *z == '0') ++z;  // leading zeros
  std::uint64_t u = 0;
  std::size_t i = 0;
  for (; z + i < end; ++i) {
    const unsigned c = static_cast<unsigned>(static_cast<unsigned char>(z[i])) - '0';
    if (c > 9) break;
    u = u * 10 + c;
  }
  constexpr std::uint64_t kLargestI64 = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  if (u > kLargestI64) {
    *value = negative ? std::numeric_limits<std::int64_t>::min() : std::numeric_limits<std::int64_t>::max();
  } else {
    *value = negative ? -static_cast<std::int64_t>(u) : static_cast<std::int64_t>(u);
  }
  IntParse rc = IntParse::kOk;
  if (i == 0 && start == z) {
    rc = IntParse::kNoDigits;
  } else if (z + i < end) {
    for (std::size_t j = i; z + j < end; ++j) {
      if (!is_space(z[j])) {
        rc = IntParse::kExtraText;
        break;
      }
    }
  }
  if (i < 19) return rc;
  // 19 or more digits: compare with 9223372036854775808.
  int c = 1;
  if (i == 19) {
    const char* pow63 = "922337203685477580";
    c = 0;
    for (int k = 0; c == 0 && k < 18; ++k) c = (z[k] - pow63[k]) * 10;
    if (c == 0) c = z[18] - '8';
  }
  if (c < 0) return rc;
  *value = negative ? std::numeric_limits<std::int64_t>::min() : std::numeric_limits<std::int64_t>::max();
  if (c > 0) return IntParse::kOverflow;
  return negative ? rc : IntParse::kPlus2Pow63;
}

FpDecode fp_decode(double r, int i_round, int mx_round) noexcept {
  FpDecode out;
  if (r < 0.0) {
    out.sign = '-';
    r = -r;
  } else if (r == 0.0) {
    out.sign = '+';
    out.n = 1;
    out.decimal_point = 1;
    out.digits = "0";
    return out;
  }
  std::uint64_t v = 0;
  std::memcpy(&v, &r, sizeof v);
  int e = static_cast<int>((v >> 52) & 0x7ff);
  if (e == 0x7ff) {
    out.special = 1 + (v != 0x7ff0000000000000ull ? 1 : 0);
    return out;
  }
  v &= 0x000fffffffffffffull;
  if (e == 0) {
    const int nn = count_leading_zeros(v);
    v <<= nn;
    e = -1074 - nn;
  } else {
    v = (v << 11) | bit(63);
    e -= 1086;
  }
  int exp = 0;
  binary_to_decimal(v, e, (i_round <= 0 || i_round >= 16) ? 18 : i_round + 3, &v, &exp);

  // The digits of v, at the end of a buffer with room for a carry in front.
  char buffer[32];
  int i = static_cast<int>(sizeof buffer);
  while (v >= 10) {
    buffer[--i] = static_cast<char>('0' + v % 10);
    v /= 10;
  }
  if (v != 0) buffer[--i] = static_cast<char>('0' + v);
  int n = static_cast<int>(sizeof buffer) - i;
  out.decimal_point = n + exp;
  if (i_round <= 0) {
    i_round = out.decimal_point - i_round;
    if (i_round == 0 && buffer[i] >= '5') {
      i_round = 1;
      buffer[--i] = '0';
      ++n;
      ++out.decimal_point;
    }
  }
  char* z = &buffer[i];
  if (i_round > 0 && (i_round < n || n > mx_round)) {
    if (i_round > mx_round) i_round = mx_round;
    if (i_round == 17) {
      // SQLite's shortening at 17 digits: try fewer digits when that text
      // converts back to the same double (49.47, not 49.469999999999999).
      if (z[15] == '9' && z[14] == '9') {
        int jj = 14;
        while (jj > 0 && z[jj - 1] == '9') --jj;
        std::uint64_t v2 = 1;
        if (jj != 0) {
          v2 = static_cast<std::uint64_t>(z[0] - '0');
          for (int kk = 1; kk < jj; ++kk) v2 = v2 * 10 + static_cast<std::uint64_t>(z[kk] - '0');
          ++v2;
        }
        if (r == decimal_to_double(v2, exp + n - jj)) i_round = jj + 1;
      } else if (out.decimal_point >= n || (z[15] == '0' && z[14] == '0' && z[13] == '0')) {
        int jj = 13;
        while (z[jj - 1] == '0') --jj;
        std::uint64_t v2 = static_cast<std::uint64_t>(z[0] - '0');
        for (int kk = 1; kk < jj; ++kk) v2 = v2 * 10 + static_cast<std::uint64_t>(z[kk] - '0');
        if (r == decimal_to_double(v2, exp + n - jj)) i_round = jj + 1;
      }
    }
    n = i_round;
    if (z[i_round] >= '5') {
      int j = i_round - 1;
      for (;;) {
        ++z[j];
        if (z[j] <= '9') break;
        z[j] = '0';
        if (j == 0) {
          --z;
          z[0] = '1';
          ++n;
          ++out.decimal_point;
          break;
        }
        --j;
      }
    }
  }
  while (z[n - 1] == '0') --n;
  out.n = n;
  out.digits.assign(z, static_cast<std::size_t>(n));
  return out;
}

std::string real_to_text(double r) {
  // sqlite3_str_appendf("%!.*g", 17, r): etGENERIC with the '!' flag.
  int precision = 17;
  const FpDecode s = fp_decode(r, precision, 20);
  if (s.special == 2) return "NaN";
  if (s.special == 1) return s.sign == '-' ? "-Inf" : "Inf";
  std::string out;
  if (s.sign == '-') out += '-';
  int exp = s.decimal_point - 1;
  --precision;  // etGENERIC counts significant digits
  const bool exponent_form = exp < -4 || exp > precision;
  if (!exponent_form) precision -= exp;
  int e2 = exponent_form ? 0 : s.decimal_point - 1;
  // Digits before the decimal point.
  int j = 0;
  if (e2 < 0) {
    out += '0';
  } else {
    j = e2 + 1;
    if (j > s.n) j = s.n;
    out.append(s.digits, 0, static_cast<std::size_t>(j));
    e2 -= j;
    if (e2 >= 0) {
      out.append(static_cast<std::size_t>(e2 + 1), '0');
      e2 = -1;
    }
  }
  out += '.';  // the '!' flag always gives a decimal point
  if (e2 < -1 && precision > 0) {
    int nn = -1 - e2;
    if (nn > precision) nn = precision;
    out.append(static_cast<std::size_t>(nn), '0');
    precision -= nn;
  }
  if (precision > 0) {
    int nn = s.n - j;
    if (nn > precision) nn = precision;
    if (nn > 0) out.append(s.digits, static_cast<std::size_t>(j), static_cast<std::size_t>(nn));
  }
  // Trailing zeros go; a bare point keeps one zero ('!').
  while (out.back() == '0') out.pop_back();
  if (out.back() == '.') out += '0';
  if (exponent_form) {
    exp = s.decimal_point - 1;
    out += 'e';
    if (exp < 0) {
      out += '-';
      exp = -exp;
    } else {
      out += '+';
    }
    if (exp >= 100) {
      out += static_cast<char>('0' + exp / 100);
      exp %= 100;
    }
    out += static_cast<char>('0' + exp / 10);
    out += static_cast<char>('0' + exp % 10);
  }
  return out;
}

std::string int64_to_text(std::int64_t v) { return std::to_string(v); }

PowerOfTenTables power_of_ten_tables() noexcept { return PowerOfTenTables{kBase, kScale, kScaleLo}; }

}  // namespace sql
}  // namespace sqlite_mt
