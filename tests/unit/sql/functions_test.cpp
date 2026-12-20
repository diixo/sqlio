// The built-in functions of M4 and LIKE as SQLite computes them
// (docs/sql/spec.md §3.5, §4; roadmap M4-2), compared with the pinned SQLite
// on random arguments of every storage class, and the spec's examples.

#include "sql/functions.h"

#include "sqlite_oracle.h"

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace sql {
namespace {

using namespace oracle;  // NOLINT(google-build-using-namespace): test helpers

constexpr int kRounds = 60000;

// Our result or error against SQLite's.
void expect_same_outcome(const Result<Value>& ours, bool sqlite_ok, const Value& theirs, const std::string& error,
                         const std::string& what) {
  if (sqlite_ok) {
    ASSERT_TRUE(ours.ok()) << what << ": ours " << ours.status().to_string() << ", SQLite " << describe(theirs);
    EXPECT_SAME(ours.value(), theirs, what);
  } else {
    ASSERT_FALSE(ours.ok()) << what << ": ours " << describe(ours.value()) << ", SQLite error " << error;
    EXPECT_EQ(ours.status().code(), StatusCode::kError) << what;
    EXPECT_EQ(std::string(ours.status().message()), error) << what;
  }
}

// A start or length for substr(), or a digit count for round(): mostly
// small integers, sometimes any value.
Value small_or_any(std::mt19937_64& rng, RandomValues& values) {
  if (rng() % 4 == 0) return values.next();
  return Value::of_integer(static_cast<std::int64_t>(rng() % 41) - 20);
}

TEST(SqlFunctionTest, ScalarFunctionsAreSqlites) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare(
      "SELECT typeof(?1), length(?1), lower(?1), upper(?1), nullif(?1, ?2), nullif(?1 COLLATE NOCASE, ?2), "
      "nullif(?1, ?2 COLLATE RTRIM)");
  sqlite3_stmt* abs = db.prepare("SELECT abs(?1)");
  RandomValues values(11);
  std::mt19937_64 rng(12);
  for (int round = 0; round < kRounds; ++round) {
    const Value a = values.next();
    Value b = rng() % 4 == 0 ? a : values.next();
    if (rng() % 8 == 0 && a.type == Type::kText) b = Value::of_text(upper_function(a).bytes + (rng() % 2 ? " " : ""));
    const std::vector<Value> r = row(stmt, {a, b});
    const std::string what = describe(a) + ", " + describe(b);
    EXPECT_SAME(typeof_function(a), r[0], what + " typeof");
    EXPECT_SAME(length_function(a), r[1], what + " length");
    EXPECT_SAME(lower_function(a), r[2], what + " lower");
    EXPECT_SAME(upper_function(a), r[3], what + " upper");
    EXPECT_SAME(nullif_function(a, b, Collation::kBinary), r[4], what + " nullif");
    EXPECT_SAME(nullif_function(a, b, Collation::kNocase), r[5], what + " nullif NOCASE");
    EXPECT_SAME(nullif_function(a, b, Collation::kRtrim), r[6], what + " nullif RTRIM");

    std::vector<Value> out;
    std::string error;
    const bool ok = try_row(abs, {a}, &out, &error);
    expect_same_outcome(abs_function(a), ok, ok ? out[0] : Value::null(), error, describe(a) + " abs");
  }
}

TEST(SqlFunctionTest, SubstrIsSqlites) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare("SELECT substr(?1, ?2), substr(?1, ?2, ?3), length(?1)");
  RandomValues values(13);
  std::mt19937_64 rng(14);
  for (int round = 0; round < kRounds; ++round) {
    Value x = values.next();
    if (rng() % 3 == 0) {
      static const char* const kTexts[] = {"h\xC3\xA9llo w\xE2\x82\xACrld", "\x80\xC3\xA9\xBF" "ab\xF0\x9F\x98\x80",
                                           "a\x80\x80" "b\xBF\xBF\xBF" "c"};
      x = Value::of_text(kTexts[rng() % 3]);
    }
    const Value start = small_or_any(rng, values);
    const Value length = small_or_any(rng, values);
    const std::vector<Value> r = row(stmt, {x, start, length});
    const std::string what = describe(x) + ", " + describe(start) + ", " + describe(length);
    EXPECT_SAME(substr_function(x, start), r[0], what + " substr/2");
    EXPECT_SAME(substr_function(x, start, length), r[1], what + " substr/3");
    EXPECT_SAME(length_function(x), r[2], what + " length");
  }
}

TEST(SqlFunctionTest, RoundIsSqlites) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare("SELECT round(?1), round(?1, ?2)");
  RandomValues values(15);
  std::mt19937_64 rng(16);
  for (int round = 0; round < kRounds; ++round) {
    Value x = values.next();
    if (rng() % 2 == 0) {  // decimal values near ties
      const auto mantissa = static_cast<double>(static_cast<std::int64_t>(rng() % 2000001) - 1000000);
      const double scale = std::pow(10.0, static_cast<double>(rng() % 8));
      const double half = rng() % 2 ? 0.0 : 0.5;
      x = Value::of_real(mantissa / scale + half);
    }
    const Value digits = rng() % 4 == 0 ? values.next() : Value::of_integer(static_cast<std::int64_t>(rng() % 36) - 2);
    const std::vector<Value> r = row(stmt, {x, digits});
    const std::string what = describe(x) + ", " + describe(digits);
    EXPECT_SAME(round_function(x), r[0], what + " round/1");
    EXPECT_SAME(round_function(x, digits), r[1], what + " round/2");
  }
}

// Short strings over an alphabet of LIKE's special characters, letters in
// both cases, multi-byte and malformed UTF-8 and a NUL.
std::string like_text(std::mt19937_64& rng) {
  static const char* const kPieces[] = {"a", "A", "b", "B", "%", "_", "\\", "x", "\xC3\xA9", "\xC3\x89",
                                        "\x80", "\xF0\x9F\x98\x80", "1", "" /* a NUL, below */, "z", "%%",
                                        // malformed UTF-8: overlong NUL and 'A', a surrogate, U+FFFD, stray
                                        // continuation bytes
                                        "\xC0\x80", "\xC1\x81", "\xED\xA0\x80", "\xEF\xBF\xBD", "\x80\x80"};
  std::string s;
  const int n = static_cast<int>(rng() % 9);
  for (int i = 0; i < n; ++i) {
    const std::size_t k = rng() % (sizeof kPieces / sizeof kPieces[0]);
    if (k == 13) {
      s += '\0';
    } else {
      s += kPieces[k];
    }
  }
  return s;
}

Value like_operand(std::mt19937_64& rng, RandomValues& values) {
  switch (rng() % 8) {
    case 0: return values.next();
    case 1: return Value::of_blob(like_text(rng));
    default: return Value::of_text(like_text(rng));
  }
}

TEST(SqlFunctionTest, LikeIsSqlites) {
  Sqlite db;
  sqlite3_stmt* plain = db.prepare("SELECT ?1 LIKE ?2, ?1 NOT LIKE ?2");
  sqlite3_stmt* escaped = db.prepare("SELECT ?1 LIKE ?2 ESCAPE ?3");
  static const char* const kEscapes[] = {"\\", "%", "_", "a", "A", "", "ab", "\xC3\xA9", "\x80", "x", "\x80\x80"};
  RandomValues values(17);
  std::mt19937_64 rng(18);
  for (int round = 0; round < 4 * kRounds; ++round) {
    const Value s = like_operand(rng, values);
    const Value p = like_operand(rng, values);
    const std::string what = describe(s) + " LIKE " + describe(p);
    const std::vector<Value> r = row(plain, {s, p});
    const Result<Value> ours = like(s, p);
    ASSERT_TRUE(ours.ok()) << what;
    EXPECT_SAME(ours.value(), r[0], what);
    EXPECT_SAME(logical_not(ours.value()), r[1], what + " NOT");

    Value e = Value::of_text(kEscapes[rng() % (sizeof kEscapes / sizeof kEscapes[0])]);
    if (rng() % 10 == 0) e = values.next();
    std::vector<Value> out;
    std::string error;
    const bool ok = try_row(escaped, {s, p, e}, &out, &error);
    expect_same_outcome(like(s, p, e), ok, ok ? out[0] : Value::null(), error, what + " ESCAPE " + describe(e));
  }
}

// lower() and upper() on every byte value, as one text and as a BLOB.
TEST(SqlFunctionTest, CaseFoldingOfEveryByteIsSqlites) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare("SELECT lower(?1), upper(?1)");
  std::string all;
  for (int c = 1; c < 256; ++c) all += static_cast<char>(c);
  for (const Value& v : {Value::of_text(all), Value::of_blob(all)}) {
    const std::vector<Value> r = row(stmt, {v});
    EXPECT_SAME(lower_function(v), r[0], describe(v) + " lower");
    EXPECT_SAME(upper_function(v), r[1], describe(v) + " upper");
  }
}

TEST(SqlFunctionTest, LongLikePatternsAreSqlitesError) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare("SELECT ?1 LIKE ?2");
  for (const std::size_t size : {std::size_t{50000}, std::size_t{50001}}) {
    const Value pattern = Value::of_text(std::string(size, 'a'));
    std::vector<Value> out;
    std::string error;
    const bool ok = try_row(stmt, {Value::of_text("a"), pattern}, &out, &error);
    expect_same_outcome(like(Value::of_text("a"), pattern), ok, ok ? out[0] : Value::null(), error,
                        "pattern of " + std::to_string(size));
    EXPECT_EQ(ok, size == 50000);
  }
}

// SQLite's patternCompare recurses once per '%' that reaches a candidate;
// ours does not recurse. "%a" repeated, against 'a's (a match) and against
// 'a's ending in 'b' (no match, every '%' searched): compared with SQLite
// at a depth its recursion survives, and alone at the pattern limit, where
// SQLite's recursion overflows a 1 MiB stack.
TEST(SqlFunctionTest, DeepLikePatternsAreSqlitesWithoutRecursion) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare("SELECT ?1 LIKE ?2");
  for (const std::size_t pairs : {std::size_t{1000}, kDefaultLikePatternLength / 2}) {
    std::string pattern;
    for (std::size_t i = 0; i < pairs; ++i) pattern += "%a";
    const Value p = Value::of_text(pattern);
    const Value match = Value::of_text(std::string(pairs, 'a'));
    const Value miss = Value::of_text(std::string(pairs, 'a') + "b");
    const Result<Value> ours_match = like(match, p);
    const Result<Value> ours_miss = like(miss, p);
    ASSERT_TRUE(ours_match.ok());
    ASSERT_TRUE(ours_miss.ok());
    EXPECT_SAME(ours_match.value(), Value::of_integer(1), std::to_string(pairs) + " pairs, match");
    EXPECT_SAME(ours_miss.value(), Value::of_integer(0), std::to_string(pairs) + " pairs, miss");
    if (pairs <= 1000) {
      EXPECT_SAME(ours_match.value(), row(stmt, {match, p})[0], "SQLite, match");
      EXPECT_SAME(ours_miss.value(), row(stmt, {miss, p})[0], "SQLite, miss");
    }
  }
}

TEST(SqlFunctionTest, SpecExamplesHold) {
  EXPECT_SAME(abs_function(Value::of_text("-5")).value(), Value::of_real(5.0), "abs('-5')");
  EXPECT_SAME(abs_function(Value::of_text("abc")).value(), Value::of_real(0.0), "abs('abc')");
  EXPECT_EQ(abs_function(Value::of_integer(kMin)).status().code(), StatusCode::kError);
  EXPECT_SAME(length_function(Value::of_text(std::string("ab\0cd", 5))), Value::of_integer(2), "length up to NUL");
  EXPECT_SAME(length_function(Value::of_real(1.0)), Value::of_integer(3), "length(1.0)");
  EXPECT_SAME(length_function(Value::of_text("h\xC3\xA9")), Value::of_integer(2), "length('hé')");
  EXPECT_SAME(upper_function(Value::of_text("ab\xC3\xA9")), Value::of_text("AB\xC3\xA9"), "upper is ASCII only");
  EXPECT_SAME(nullif_function(Value::of_integer(1), Value::of_text("1"), Collation::kBinary), Value::of_integer(1),
              "nullif(1, '1')");
  EXPECT_SAME(substr_function(Value::of_text("hello"), Value::of_integer(0), Value::of_integer(2)), Value::of_text("h"),
              "substr('hello', 0, 2)");
  EXPECT_SAME(substr_function(Value::of_text("hello"), Value::of_integer(-3)), Value::of_text("llo"), "substr('hello', -3)");
  EXPECT_SAME(substr_function(Value::of_text("hello"), Value::of_integer(3), Value::of_integer(-2)), Value::of_text("he"),
              "substr('hello', 3, -2)");
  EXPECT_SAME(substr_function(Value::of_blob("hello"), Value::of_integer(2), Value::of_integer(2)), Value::of_blob("el"),
              "substr(x'68656c6c6f', 2, 2)");
  EXPECT_SAME(round_function(Value::of_real(0.25), Value::of_integer(1)), Value::of_real(0.3), "round(0.25, 1)");
  EXPECT_SAME(round_function(Value::of_real(-2.5)), Value::of_real(-3.0), "round(-2.5)");
  EXPECT_SAME(round_function(Value::of_integer(3)), Value::of_real(3.0), "round(3)");
  EXPECT_SAME(round_function(Value::of_real(1.5), Value::null()), Value::null(), "round(1.5, NULL)");
  EXPECT_SAME(like(Value::of_text("Abc"), Value::of_text("a%")).value(), Value::of_integer(1), "'Abc' LIKE 'a%'");
  EXPECT_SAME(like(Value::of_text("\xC3\xA9"), Value::of_text("\xC3\x89")).value(), Value::of_integer(0),
              "'é' LIKE 'É': only ASCII folds");
  EXPECT_SAME(like(Value::of_text("10%"), Value::of_text("10\\%"), Value::of_text("\\")).value(), Value::of_integer(1),
              "'10%' LIKE '10\\%' ESCAPE '\\'");
  EXPECT_SAME(like(Value::of_text("a"), Value::of_text("a"), Value::null()).value(), Value::null(), "ESCAPE NULL");
  EXPECT_EQ(like(Value::of_text("a"), Value::of_text("a"), Value::of_text("ab")).status().code(), StatusCode::kError);
}

}  // namespace
}  // namespace sql
}  // namespace sqlite_mt
