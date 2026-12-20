// Numbers and text as SQLite converts them (docs/sql/spec.md §3.5-§3.7,
// roadmap M4-2): every conversion compared with the pinned SQLite on many
// random values and on hand-picked edge cases.

#include "sql/number.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace sql {
namespace {

// One prepared "SELECT CAST(?1 AS type)" on an in-memory SQLite database.
class SqliteCast {
 public:
  explicit SqliteCast(const char* type) {
    if (sqlite3_open(":memory:", &db_) != SQLITE_OK) throw std::runtime_error("open");
    const std::string sql = std::string("SELECT CAST(?1 AS ") + type + ")";
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt_, nullptr) != SQLITE_OK) throw std::runtime_error("prepare");
  }
  ~SqliteCast() {
    sqlite3_finalize(stmt_);
    sqlite3_close(db_);
  }
  SqliteCast(const SqliteCast&) = delete;
  SqliteCast& operator=(const SqliteCast&) = delete;

  sqlite3_stmt* run_double(double v) {
    sqlite3_reset(stmt_);
    sqlite3_bind_double(stmt_, 1, v);
    step();
    return stmt_;
  }
  sqlite3_stmt* run_text(const std::string& v) {
    sqlite3_reset(stmt_);
    sqlite3_bind_text(stmt_, 1, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
    step();
    return stmt_;
  }

 private:
  void step() {
    if (sqlite3_step(stmt_) != SQLITE_ROW) throw std::runtime_error("step");
  }
  sqlite3* db_ = nullptr;
  sqlite3_stmt* stmt_ = nullptr;
};

std::string column_text(sqlite3_stmt* stmt) {
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
  return std::string(text != nullptr ? text : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
}

double from_bits(std::uint64_t bits) {
  double d = 0.0;
  std::memcpy(&d, &bits, sizeof d);
  return d;
}

std::uint64_t to_bits(double d) {
  std::uint64_t bits = 0;
  std::memcpy(&bits, &d, sizeof bits);
  return bits;
}

// --- The tables ----------------------------------------------------------------------------

// The hexadecimal constants of `name`'s initializer in SQLite's powerOfTen().
std::vector<std::uint64_t> sqlite_table(const std::string& source, const std::string& name) {
  const std::size_t function = source.find("static u64 powerOfTen(int p, u32 *pLo){");
  if (function == std::string::npos) throw std::runtime_error("powerOfTen not found");
  const std::size_t start = source.find(name, function);
  const std::size_t end = source.find("};", start);
  std::vector<std::uint64_t> values;
  for (std::size_t at = source.find("0x", start); at < end; at = source.find("0x", at + 2)) {
    values.push_back(std::stoull(source.substr(at + 2, 16), nullptr, 16));
  }
  return values;
}

// Some low bits of these constants change no conversion the random tests
// reach, so each constant is checked against SQLite's own, read from the
// pinned amalgamation.
TEST(SqlNumberTest, PowerOfTenTablesEqualSqlites) {
  std::ifstream in(SQLITE_MT_SQLITE_AMALGAMATION, std::ios::binary);
  ASSERT_TRUE(in) << SQLITE_MT_SQLITE_AMALGAMATION;
  const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::vector<std::uint64_t> base = sqlite_table(source, "aBase[]");
  const std::vector<std::uint64_t> scale = sqlite_table(source, "aScale[]");
  const std::vector<std::uint64_t> scale_lo = sqlite_table(source, "aScaleLo[]");
  ASSERT_EQ(base.size(), 27u);
  ASSERT_EQ(scale.size(), 26u);
  ASSERT_EQ(scale_lo.size(), 26u);
  const PowerOfTenTables ours = power_of_ten_tables();
  for (std::size_t i = 0; i < base.size(); ++i) EXPECT_EQ(ours.base[i], base[i]) << "aBase[" << i << "]";
  for (std::size_t i = 0; i < scale.size(); ++i) {
    EXPECT_EQ(ours.scale[i], scale[i]) << "aScale[" << i << "]";
    EXPECT_EQ(ours.scale_lo[i], scale_lo[i]) << "aScaleLo[" << i << "]";
  }
}

// --- REAL to text --------------------------------------------------------------------------

TEST(SqlNumberTest, RealsRenderAsSqliteRendersThem) {
  SqliteCast cast("TEXT");
  std::vector<double> values = {0.0,      -0.0,     1.0,     -1.0,    0.1,       0.5,       1.0 / 3,
                                49.47,    100.0,    1e15,    1e16,    1e17,      1e20,      1e21,
                                123456789012345678.0, 1e-4,  1e-5,    1.5e-7,    2.5,       9.5,
                                0.30000000000000004,  1e308, 1.7976931348623157e308, 5e-324, 2.2250738585072014e-308,
                                std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                                9007199254740993.0, 4503599627370496.5, 1e100, 1e-100, 12345.678, 0.001};
  std::mt19937_64 rng(20261220);
  for (int i = 0; i < 300000; ++i) {
    double v = 0.0;
    switch (i % 3) {
      case 0:  // any bits but NaN
        do {
          v = from_bits(rng());
        } while (std::isnan(v));
        break;
      case 1:  // decimal-looking values: k / 10^m
        {
          const auto mantissa = static_cast<double>(static_cast<std::int64_t>(rng() % 2000000001) - 1000000000);
          v = mantissa / std::pow(10.0, static_cast<double>(rng() % 12));
        }
        break;
      default:  // integers near and beyond 2^53
        v = static_cast<double>(static_cast<std::int64_t>(rng() >> (rng() % 40)));
        break;
    }
    values.push_back(v);
  }
  int mismatches = 0;
  for (const double v : values) {
    const std::string expected = column_text(cast.run_double(v));
    const std::string actual = real_to_text(v);
    if (actual != expected && ++mismatches <= 20) {
      ADD_FAILURE() << "bits 0x" << std::hex << to_bits(v) << std::dec << ": SQLite '" << expected << "', ours '"
                    << actual << "'";
    }
  }
  EXPECT_EQ(mismatches, 0) << "of " << values.size();
}

// --- Text to REAL --------------------------------------------------------------------------

std::string random_number_text(std::mt19937_64& rng) {
  static const char* const pieces[] = {" ", "  ", "-", "+", ".", "e", "E", "e-", "e+", "inf", "Inf", "INF", "x", "\t",
                                       "0", "00", "1", "9", "5", "12345678901234567890", "99999999999999999999"};
  std::string s;
  const int parts = 1 + static_cast<int>(rng() % 6);
  for (int p = 0; p < parts; ++p) {
    if (rng() % 3 == 0) {
      s += pieces[rng() % (sizeof pieces / sizeof pieces[0])];
    } else {
      const int digits = 1 + static_cast<int>(rng() % 25);
      for (int d = 0; d < digits; ++d) s += static_cast<char>('0' + rng() % 10);
    }
  }
  return s;
}

TEST(SqlNumberTest, TextReadsAsTheRealSqliteReads) {
  SqliteCast cast("REAL");
  std::vector<std::string> texts = {"", " ", "0", "-0", "1", "1.5", ".5", "5.", "-.5", "+1e3", "1e", "1e+", "1e-400",
                                    "1e400", "-1e400", "inf", "-inf", "+INF", " inf", "inf ", "infinity", "12abc",
                                    "  42  ", "4503599627370497.5", "3500000000000000.2500001", "0.1",
                                    "2.2250738585072011e-308", "1.7976931348623159e308", "123456789012345678901234567890",
                                    "0.000000000000000000000000000001", "1e99999999999999999999", std::string("12\0" "34", 5),
                                    "9007199254740993", "-0.0", "00001.5", "1_000"};
  std::mt19937_64 rng(42);
  for (int i = 0; i < 200000; ++i) texts.push_back(random_number_text(rng));
  for (int i = 0; i < 100000; ++i) {  // round trips of random doubles in SQLite's own text
    double v = 0.0;
    do {
      v = from_bits(rng());
    } while (std::isnan(v) || std::isinf(v));
    texts.push_back(real_to_text(v));
  }
  int mismatches = 0;
  for (const std::string& text : texts) {
    sqlite3_stmt* stmt = cast.run_text(text);
    const double expected = sqlite3_column_double(stmt, 0);
    const double actual = text_to_real(text).value;
    if (to_bits(actual) != to_bits(expected) && ++mismatches <= 20) {
      ADD_FAILURE() << "'" << text << "': SQLite " << expected << ", ours " << actual;
    }
  }
  EXPECT_EQ(mismatches, 0) << "of " << texts.size();
}

TEST(SqlNumberTest, TheRealParseTellsWholeNumbersFromPrefixes) {
  EXPECT_TRUE(text_to_real("  1.5  ").whole);
  EXPECT_TRUE(text_to_real("1.5").not_integer);
  EXPECT_FALSE(text_to_real("15").not_integer);
  EXPECT_FALSE(text_to_real("1.5x").whole);
  EXPECT_TRUE(text_to_real("1.5x").any_prefix);
  EXPECT_FALSE(text_to_real("x").any_prefix);
  EXPECT_FALSE(text_to_real("x").whole);
  EXPECT_FALSE(text_to_real("1e").whole);
  EXPECT_TRUE(text_to_real("0.0").exact_zero);
  EXPECT_FALSE(text_to_real("1e-400").exact_zero);
  EXPECT_TRUE(text_to_real("123456789012345678901234").many_digits);
  EXPECT_TRUE(text_to_real("-Inf").special);
  EXPECT_TRUE(text_to_real("-Inf").whole);
  EXPECT_FALSE(text_to_real("inf ").whole);
  EXPECT_FALSE(text_to_real("").whole);
}

// --- Text to INTEGER -----------------------------------------------------------------------

TEST(SqlNumberTest, TextReadsAsTheIntegerSqliteReads) {
  SqliteCast cast("INTEGER");
  std::vector<std::string> texts = {"", "0", "-0", "42", " 42 ", "+7", "-7", "12abc", "1.9", "-1.9", "1e3",
                                    "9223372036854775807", "9223372036854775808", "-9223372036854775808",
                                    "-9223372036854775809", "99999999999999999999", "0000000000000000000000042",
                                    std::string("4\0" "2", 3), "abc", "-", " - 1"};
  std::mt19937_64 rng(7);
  for (int i = 0; i < 100000; ++i) texts.push_back(random_number_text(rng));
  int mismatches = 0;
  for (const std::string& text : texts) {
    const std::int64_t expected = sqlite3_column_int64(cast.run_text(text), 0);
    std::int64_t actual = 0;
    text_to_int64(text, &actual);
    if (actual != expected && ++mismatches <= 20) {
      ADD_FAILURE() << "'" << text << "': SQLite " << expected << ", ours " << actual;
    }
  }
  EXPECT_EQ(mismatches, 0) << "of " << texts.size();
}

TEST(SqlNumberTest, IntegerParseCodesAreSqlites) {
  std::int64_t v = 0;
  EXPECT_EQ(text_to_int64("42", &v), IntParse::kOk);
  EXPECT_EQ(v, 42);
  EXPECT_EQ(text_to_int64(" 42 ", &v), IntParse::kOk);
  EXPECT_EQ(text_to_int64("42x", &v), IntParse::kExtraText);
  EXPECT_EQ(v, 42);
  EXPECT_EQ(text_to_int64("x", &v), IntParse::kNoDigits);
  EXPECT_EQ(text_to_int64("", &v), IntParse::kNoDigits);
  EXPECT_EQ(text_to_int64("9223372036854775808", &v), IntParse::kPlus2Pow63);
  EXPECT_EQ(v, std::numeric_limits<std::int64_t>::max());
  EXPECT_EQ(text_to_int64("-9223372036854775808", &v), IntParse::kOk);
  EXPECT_EQ(v, std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(text_to_int64("9223372036854775809", &v), IntParse::kOverflow);
  EXPECT_EQ(text_to_int64("123456789012345678901", &v), IntParse::kOverflow);
  EXPECT_EQ(text_to_int64(std::string("4\0", 2), &v), IntParse::kExtraText);
}

}  // namespace
}  // namespace sql
}  // namespace sqlite_mt
