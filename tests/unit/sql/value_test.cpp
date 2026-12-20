// SQL values and operators as SQLite computes them (docs/sql/spec.md §3,
// roadmap M4-2): affinity, the conversion on store, comparison, arithmetic,
// bitwise and logical operators, concatenation and CAST, each compared with
// the pinned SQLite on random values of every storage class, and a table of
// the spec's own examples.

#include "sql/value.h"

#include "sql/number.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace sql {
namespace {

using Type = Value::Type;

constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
const double kInf = std::numeric_limits<double>::infinity();

// --- SQLite as the oracle ------------------------------------------------------------------

class Sqlite {
 public:
  Sqlite() {
    if (sqlite3_open(":memory:", &db_) != SQLITE_OK) throw std::runtime_error("open");
  }
  ~Sqlite() {
    for (sqlite3_stmt* stmt : statements_) sqlite3_finalize(stmt);
    sqlite3_close(db_);
  }
  Sqlite(const Sqlite&) = delete;
  Sqlite& operator=(const Sqlite&) = delete;

  void exec(const std::string& sql) {
    if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
      throw std::runtime_error(sqlite3_errmsg(db_));
    }
  }
  sqlite3_stmt* prepare(const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
      throw std::runtime_error(sql + ": " + sqlite3_errmsg(db_));
    }
    statements_.push_back(stmt);
    return stmt;
  }

 private:
  sqlite3* db_ = nullptr;
  std::vector<sqlite3_stmt*> statements_;
};

void bind(sqlite3_stmt* stmt, int index, const Value& v) {
  switch (v.type) {
    case Type::kNull: sqlite3_bind_null(stmt, index); break;
    case Type::kInteger: sqlite3_bind_int64(stmt, index, v.integer); break;
    case Type::kReal: sqlite3_bind_double(stmt, index, v.real); break;
    case Type::kText:
      sqlite3_bind_text(stmt, index, v.bytes.data(), static_cast<int>(v.bytes.size()), SQLITE_TRANSIENT);
      break;
    case Type::kBlob:
      sqlite3_bind_blob(stmt, index, v.bytes.data(), static_cast<int>(v.bytes.size()), SQLITE_TRANSIENT);
      break;
  }
}

Value column(sqlite3_stmt* stmt, int i) {
  switch (sqlite3_column_type(stmt, i)) {
    case SQLITE_INTEGER: return Value::of_integer(sqlite3_column_int64(stmt, i));
    case SQLITE_FLOAT: return Value::of_real(sqlite3_column_double(stmt, i));
    case SQLITE_TEXT: {
      const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, i));
      return Value::of_text(std::string(p != nullptr ? p : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, i))));
    }
    case SQLITE_BLOB: {
      const auto* p = static_cast<const char*>(sqlite3_column_blob(stmt, i));
      return Value::of_blob(std::string(p != nullptr ? p : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, i))));
    }
    default: return Value::null();
  }
}

// Runs `stmt` with the values bound to ?1, ?2, … and returns its one row.
std::vector<Value> row(sqlite3_stmt* stmt, const std::vector<Value>& args) {
  sqlite3_reset(stmt);
  for (std::size_t i = 0; i < args.size(); ++i) bind(stmt, static_cast<int>(i + 1), args[i]);
  const int rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) throw std::runtime_error("step " + std::to_string(rc));
  std::vector<Value> out;
  for (int i = 0; i < sqlite3_column_count(stmt); ++i) out.push_back(column(stmt, i));
  return out;
}

void run(sqlite3_stmt* stmt, const std::vector<Value>& args) {
  sqlite3_reset(stmt);
  for (std::size_t i = 0; i < args.size(); ++i) bind(stmt, static_cast<int>(i + 1), args[i]);
  if (sqlite3_step(stmt) != SQLITE_DONE) throw std::runtime_error("step");
}

// The same value: same class, equal integers, REALs equal bit for bit.
bool same(const Value& a, const Value& b) {
  if (a.type != b.type) return false;
  switch (a.type) {
    case Type::kNull: return true;
    case Type::kInteger: return a.integer == b.integer;
    case Type::kReal: return std::memcmp(&a.real, &b.real, sizeof a.real) == 0;
    default: return a.bytes == b.bytes;
  }
}

std::string describe(const Value& v) {
  std::ostringstream out;
  switch (v.type) {
    case Type::kNull: return "NULL";
    case Type::kInteger: out << v.integer; break;
    case Type::kReal: out.precision(17); out << v.real << "r"; break;
    case Type::kText: out << "'"; break;
    case Type::kBlob: out << "x'"; break;
  }
  if (v.type == Type::kText || v.type == Type::kBlob) {
    for (const char c : v.bytes) {
      if (static_cast<unsigned char>(c) < 0x20 || c == '\'') {
        out << "\\x" << std::hex << (static_cast<unsigned>(static_cast<unsigned char>(c))) << std::dec;
      } else {
        out << c;
      }
    }
    out << "'";
  }
  return out.str();
}

// --- Random values of every class -----------------------------------------------------------

class RandomValues {
 public:
  explicit RandomValues(std::uint64_t seed) : rng_(seed) {}

  Value next() {
    switch (rng_() % 8) {
      case 0: return Value::null();
      case 1:
      case 2: return Value::of_integer(integer());
      case 3:
      case 4: return Value::of_real(real());
      case 5:
      case 6: return Value::of_text(text());
      default: return Value::of_blob(text());
    }
  }

  std::int64_t integer() {
    static const std::int64_t kSpecial[] = {0,          1,          -1,         2,           3,
                                            7,          -7,         10,         63,          64,
                                            65,         -63,        -64,        -65,         kMax,
                                            kMin,       kMax - 1,   kMin + 1,   2147483648LL, 2251799813685248LL,
                                            -2251799813685248LL,    2251799813685247LL,       9007199254740993LL,
                                            140737488355327LL,      -140737488355328LL,       1000000000000000000LL};
    switch (rng_() % 4) {
      case 0: return kSpecial[rng_() % (sizeof kSpecial / sizeof kSpecial[0])];
      case 1: return static_cast<std::int64_t>(rng_() % 141) - 70;
      case 2: return static_cast<std::int64_t>(rng_());
      default: return static_cast<std::int64_t>(rng_()) >> (rng_() % 64);
    }
  }

  double real() {
    static const double kSpecial[] = {0.0,     -0.0,   0.5,     -2.5,   1.0,     3.0,     -3.0,    0.1,
                                      1e18,    1e19,   -1e19,   kInf,   -kInf,   1e308,   5e-324,  2.5e-7,
                                      9223372036854775808.0,    -9223372036854775808.0,   9223372036854774784.0,
                                      2251799813685248.0,       -2251799813685248.0,      2251799813685247.0,
                                      4503599627370497.0,       9007199254740992.0,       1.0 / 3};
    switch (rng_() % 5) {
      case 0: return kSpecial[rng_() % (sizeof kSpecial / sizeof kSpecial[0])];
      case 1: return static_cast<double>(static_cast<std::int64_t>(rng_() % 2001) - 1000) / 8;
      case 2: {
        double d = 0.0;
        do {
          const std::uint64_t bits = rng_();
          std::memcpy(&d, &bits, sizeof d);
        } while (std::isnan(d));
        return d;
      }
      case 3: return static_cast<double>(integer());
      default: return static_cast<double>(static_cast<std::int64_t>(rng_() % 2000001) - 1000000) / 1000;
    }
  }

  std::string text() {
    static const char* const kSpecial[] = {"",        " ",        "abc",      "12abc",    "1e3",      "1E3x",
                                           "inf",     "-Inf",     " +INF",    "infinity", "inf ",     "0x10",
                                           "1.0",     "-0",       "-0.0",     " 12 ",     "\t3\n",    "1.",
                                           ".5",      ".",        "-",        "+",        "e5",       "1e",
                                           "1e+",     "3.0e0",    "1e400",    "-1e400",   "1e-400",   "00012",
                                           "9223372036854775807",   "9223372036854775808",  "-9223372036854775808",
                                           "-9223372036854775809",  "18446744073709551616", "9223372036854775807.0",
                                           "-9223372036854775808.0", "-9223372036854775900.0", "2251799813685248.0",
                                           "4503599627370497", "1e18", "abc12", "12 34", "0.0", "1e-5", "TRUE"};
    switch (rng_() % 6) {
      case 0: return kSpecial[rng_() % (sizeof kSpecial / sizeof kSpecial[0])];
      case 1: return int64_to_text(integer());
      case 2: return real_to_text(real());
      case 3: {
        std::string s = kSpecial[rng_() % (sizeof kSpecial / sizeof kSpecial[0])];
        s.insert(s.begin() + static_cast<std::ptrdiff_t>(rng_() % (s.size() + 1)), '\0');
        return s;
      }
      default: return composed();
    }
  }

 private:
  // [spaces][sign][digits][.digits][e[sign]digits][spaces][junk]
  std::string composed() {
    std::string s;
    const auto digits = [&](unsigned max) {
      const unsigned n = static_cast<unsigned>(rng_() % (max + 1));
      for (unsigned i = 0; i < n; ++i) s += static_cast<char>('0' + rng_() % 10);
    };
    if (rng_() % 4 == 0) s += rng_() % 2 ? " " : "\t ";
    if (rng_() % 3 == 0) s += rng_() % 2 ? '-' : '+';
    digits(rng_() % 3 == 0 ? 25 : 6);
    if (rng_() % 2 == 0) {
      s += '.';
      digits(rng_() % 3 == 0 ? 25 : 4);
    }
    if (rng_() % 4 == 0) {
      s += rng_() % 2 ? 'e' : 'E';
      if (rng_() % 2) s += rng_() % 2 ? '-' : '+';
      digits(3);
    }
    if (rng_() % 4 == 0) s += rng_() % 2 ? " " : "  \n";
    if (rng_() % 6 == 0) s += rng_() % 2 ? "x" : " 7";
    return s;
  }

  std::mt19937_64 rng_;
};

constexpr int kRounds = 60000;

#define EXPECT_SAME(ours, theirs, what)                                                                   \
  EXPECT_TRUE(same(ours, theirs)) << (what) << ": ours " << describe(ours) << ", SQLite " << describe(theirs)

// --- Affinity of type names ----------------------------------------------------------------

// The affinity SQLite gives a CAST to `type`, found from two probes.
Affinity sqlite_affinity(Sqlite& db, const std::string& type) {
  sqlite3_stmt* stmt = db.prepare("SELECT typeof(CAST('2' AS " + type + ")), typeof(CAST('1.5' AS " + type + "))");
  const std::vector<Value> r = row(stmt, {});
  const std::string two = r[0].bytes;
  const std::string half = r[1].bytes;
  if (two == "blob") return Affinity::kBlob;
  if (two == "text") return Affinity::kText;
  if (two == "real") return Affinity::kReal;
  return half == "integer" ? Affinity::kInteger : Affinity::kNumeric;
}

TEST(SqlValueTest, TypeNamesGiveSqlitesAffinity) {
  Sqlite db;
  std::vector<std::string> names = {"INT",     "INTEGER", "BIGINT", "TEXT",          "VARCHAR(10)", "CLOB",
                                    "BLOB",    "REAL",    "FLOAT",  "DOUBLE",        "DOUBLE PRECISION",
                                    "NUMERIC", "DECIMAL(10, 5)",    "FLOATING POINT", "BOOLEAN", "DATE",
                                    "CHARINT", "BLOBINT", "REALBLOB", "BLOBREAL",    "TEXTBLOB", "IN T",
                                    "char",    "Doub",    "x",      "POINTER",       "ntext",    "blobchar"};
  static const char* const kWords[] = {"INT", "CHAR", "CLOB", "TEXT", "BLOB", "REAL", "FLOA", "DOUB",
                                       "IN",  "T",    "CH",   "AR",   "BL",   "OB",   "x",    "POINT",
                                       "var", "dOuBle", "ing", "e"};
  std::mt19937_64 rng(20261221);
  for (int i = 0; i < 3000; ++i) {
    std::string name;
    const int words = 1 + static_cast<int>(rng() % 4);
    for (int w = 0; w < words; ++w) {
      if (w > 0 && rng() % 2) name += ' ';
      name += kWords[rng() % (sizeof kWords / sizeof kWords[0])];
    }
    if (rng() % 4 == 0) name += "(" + std::to_string(rng() % 100) + ")";
    names.push_back(name);
  }
  for (const std::string& name : names) {
    // Words run together form one identifier; a name SQLite cannot parse
    // as a type is skipped.
    Affinity theirs = Affinity::kNone;
    try {
      theirs = sqlite_affinity(db, name);
    } catch (const std::runtime_error&) {
      continue;
    }
    EXPECT_EQ(affinity_of_type(name), theirs) << name;
  }
}

// --- Conversion on store -------------------------------------------------------------------

struct ColumnKind {
  const char* name;
  Affinity affinity;
};
const ColumnKind kColumns[] = {{"i", Affinity::kInteger},
                               {"r", Affinity::kReal},
                               {"n", Affinity::kNumeric},
                               {"x", Affinity::kText},
                               {"b", Affinity::kBlob}};

TEST(SqlValueTest, ColumnsStoreValuesAsSqliteStoresThem) {
  Sqlite db;
  db.exec("CREATE TABLE t(i INTEGER, r REAL, n NUMERIC, x TEXT, b BLOB)");
  sqlite3_stmt* insert = db.prepare("INSERT OR REPLACE INTO t(rowid, i, r, n, x, b) VALUES (1, ?1, ?1, ?1, ?1, ?1)");
  sqlite3_stmt* select = db.prepare("SELECT i, r, n, x, b FROM t");
  RandomValues values(1);
  for (int round = 0; round < kRounds; ++round) {
    const Value v = values.next();
    run(insert, {v});
    const std::vector<Value> stored = row(select, {});
    for (int c = 0; c < 5; ++c) {
      EXPECT_SAME(apply_column_affinity(v, kColumns[c].affinity), stored[c],
                  describe(v) + " into " + kColumns[c].name);
    }
  }
}

// --- Comparison ----------------------------------------------------------------------------

struct OpName {
  CompareOp op;
  const char* sql;
};
const OpName kCompareOps[] = {{CompareOp::kEq, "="}, {CompareOp::kNe, "<>"}, {CompareOp::kLt, "<"},
                              {CompareOp::kLe, "<="}, {CompareOp::kGt, ">"}, {CompareOp::kGe, ">="}};

TEST(SqlValueTest, ComparisonsWithoutAffinityAreSqlites) {
  Sqlite db;
  std::string sql = "SELECT ";
  for (const OpName& op : kCompareOps) sql += std::string("?1 ") + op.sql + " ?2, ";
  sql += "?1 IS ?2, ?1 IS NOT ?2, ?1 = ?2 COLLATE NOCASE, ?1 < ?2 COLLATE NOCASE, ?1 = ?2 COLLATE RTRIM, ?1 > ?2 COLLATE RTRIM";
  sqlite3_stmt* stmt = db.prepare(sql);
  RandomValues values(2);
  for (int round = 0; round < kRounds; ++round) {
    Value a = values.next();
    Value b = round % 4 == 0 ? a : values.next();
    if (round % 8 == 1 && a.type == Type::kText) b = Value::of_text(a.bytes + "  ");
    const std::vector<Value> r = row(stmt, {a, b});
    const std::string what = describe(a) + " vs " + describe(b);
    for (int i = 0; i < 6; ++i) {
      EXPECT_SAME(compare(kCompareOps[i].op, a, b, Affinity::kNone, Collation::kBinary), r[i],
                  what + " " + kCompareOps[i].sql);
    }
    EXPECT_SAME(Value::of_integer(is_same(a, b, Affinity::kNone, Collation::kBinary)), r[6], what + " IS");
    EXPECT_SAME(Value::of_integer(!is_same(a, b, Affinity::kNone, Collation::kBinary)), r[7], what + " IS NOT");
    EXPECT_SAME(compare(CompareOp::kEq, a, b, Affinity::kNone, Collation::kNocase), r[8], what + " = NOCASE");
    EXPECT_SAME(compare(CompareOp::kLt, a, b, Affinity::kNone, Collation::kNocase), r[9], what + " < NOCASE");
    EXPECT_SAME(compare(CompareOp::kEq, a, b, Affinity::kNone, Collation::kRtrim), r[10], what + " = RTRIM");
    EXPECT_SAME(compare(CompareOp::kGt, a, b, Affinity::kNone, Collation::kRtrim), r[11], what + " > RTRIM");
  }
}

// A column against a parameter (the column's affinity), and a column
// against a column (both affinities), for every pair of affinities.
TEST(SqlValueTest, ComparisonsWithColumnAffinityAreSqlites) {
  Sqlite db;
  db.exec("CREATE TABLE t(i INTEGER, r REAL, n NUMERIC, x TEXT, b BLOB)");
  db.exec("CREATE TABLE u(i INTEGER, r REAL, n NUMERIC, x TEXT, b BLOB)");
  sqlite3_stmt* put_t = db.prepare("INSERT OR REPLACE INTO t(rowid, i, r, n, x, b) VALUES (1, ?1, ?1, ?1, ?1, ?1)");
  sqlite3_stmt* put_u = db.prepare("INSERT OR REPLACE INTO u(rowid, i, r, n, x, b) VALUES (1, ?1, ?1, ?1, ?1, ?1)");
  std::string sql = "SELECT ";
  for (const ColumnKind& c : kColumns) {
    sql += std::string("t.") + c.name + " = ?1, t." + c.name + " < ?1, ?1 <= t." + c.name + ", ";
  }
  for (const ColumnKind& c : kColumns) {
    for (const ColumnKind& d : kColumns) sql += std::string("t.") + c.name + " = u." + d.name + ", t." + c.name + " > u." + d.name + ", ";
  }
  sql += "1 FROM t, u";
  sqlite3_stmt* stmt = db.prepare(sql);
  RandomValues values(3);
  for (int round = 0; round < kRounds / 2; ++round) {
    const Value a = values.next();
    const Value b = round % 4 == 0 ? a : values.next();
    run(put_t, {a});
    run(put_u, {b});
    const std::vector<Value> r = row(stmt, {b});
    const std::string what = describe(a) + " vs " + describe(b);
    std::size_t k = 0;
    for (const ColumnKind& c : kColumns) {
      const Value ca = apply_column_affinity(a, c.affinity);
      const Affinity aff = comparison_affinity(c.affinity, Affinity::kNone);
      EXPECT_SAME(compare(CompareOp::kEq, ca, b, aff, Collation::kBinary), r[k], what + " t." + c.name + " = ?");
      ++k;
      EXPECT_SAME(compare(CompareOp::kLt, ca, b, aff, Collation::kBinary), r[k], what + " t." + c.name + " < ?");
      ++k;
      EXPECT_SAME(compare(CompareOp::kLe, b, ca, comparison_affinity(Affinity::kNone, c.affinity), Collation::kBinary),
                  r[k], what + " ? <= t." + c.name);
      ++k;
    }
    for (const ColumnKind& c : kColumns) {
      for (const ColumnKind& d : kColumns) {
        const Value ca = apply_column_affinity(a, c.affinity);
        const Value db_ = apply_column_affinity(b, d.affinity);
        const Affinity aff = comparison_affinity(c.affinity, d.affinity);
        const std::string pair = what + " t." + c.name + " u." + d.name;
        EXPECT_SAME(compare(CompareOp::kEq, ca, db_, aff, Collation::kBinary), r[k], pair + " =");
        ++k;
        EXPECT_SAME(compare(CompareOp::kGt, ca, db_, aff, Collation::kBinary), r[k], pair + " >");
        ++k;
      }
    }
  }
}

// --- Operators -----------------------------------------------------------------------------

TEST(SqlValueTest, OperatorsAreSqlites) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare(
      "SELECT ?1 + ?2, ?1 - ?2, ?1 * ?2, ?1 / ?2, ?1 % ?2, ?1 & ?2, ?1 | ?2, ?1 << ?2, ?1 >> ?2, ~?1, -?1, +?1, "
      "?1 || ?2, ?1 AND ?2, ?1 OR ?2, NOT ?1, ?1 IS TRUE, ?1 IS FALSE, ?1 IS NOT TRUE, ?1 IS NOT FALSE");
  RandomValues values(4);
  for (int round = 0; round < kRounds; ++round) {
    const Value a = values.next();
    const Value b = values.next();
    const std::vector<Value> r = row(stmt, {a, b});
    const std::string what = describe(a) + ", " + describe(b);
    EXPECT_SAME(arithmetic(ArithmeticOp::kAdd, a, b), r[0], what + " +");
    EXPECT_SAME(arithmetic(ArithmeticOp::kSubtract, a, b), r[1], what + " -");
    EXPECT_SAME(arithmetic(ArithmeticOp::kMultiply, a, b), r[2], what + " *");
    EXPECT_SAME(arithmetic(ArithmeticOp::kDivide, a, b), r[3], what + " /");
    EXPECT_SAME(arithmetic(ArithmeticOp::kRemainder, a, b), r[4], what + " %");
    EXPECT_SAME(bitwise(BitwiseOp::kAnd, a, b), r[5], what + " &");
    EXPECT_SAME(bitwise(BitwiseOp::kOr, a, b), r[6], what + " |");
    EXPECT_SAME(bitwise(BitwiseOp::kShiftLeft, a, b), r[7], what + " <<");
    EXPECT_SAME(bitwise(BitwiseOp::kShiftRight, a, b), r[8], what + " >>");
    EXPECT_SAME(bit_not(a), r[9], what + " ~");
    EXPECT_SAME(negate(a), r[10], what + " unary -");
    EXPECT_SAME(a, r[11], what + " unary +");
    EXPECT_SAME(concat(a, b), r[12], what + " ||");
    EXPECT_SAME(logical_and(a, b), r[13], what + " AND");
    EXPECT_SAME(logical_or(a, b), r[14], what + " OR");
    EXPECT_SAME(logical_not(a), r[15], what + " NOT");
    EXPECT_SAME(Value::of_integer(is_true(a, false)), r[16], what + " IS TRUE");
    EXPECT_SAME(Value::of_integer(!is_true(a, true)), r[17], what + " IS FALSE");
    EXPECT_SAME(Value::of_integer(!is_true(a, false)), r[18], what + " IS NOT TRUE");
    EXPECT_SAME(Value::of_integer(is_true(a, true)), r[19], what + " IS NOT FALSE");
  }
}

TEST(SqlValueTest, CastsAreSqlites) {
  Sqlite db;
  sqlite3_stmt* stmt = db.prepare(
      "SELECT CAST(?1 AS INTEGER), CAST(?1 AS REAL), CAST(?1 AS NUMERIC), CAST(?1 AS TEXT), CAST(?1 AS BLOB)");
  const Affinity kTargets[] = {Affinity::kInteger, Affinity::kReal, Affinity::kNumeric, Affinity::kText,
                               Affinity::kBlob};
  RandomValues values(5);
  for (int round = 0; round < kRounds; ++round) {
    const Value a = values.next();
    const std::vector<Value> r = row(stmt, {a});
    for (int i = 0; i < 5; ++i) EXPECT_SAME(cast(a, kTargets[i]), r[i], describe(a) + " cast " + std::to_string(i));
  }
}

// --- The spec's examples -------------------------------------------------------------------

TEST(SqlValueTest, SpecExamplesHold) {
  const Value text_12abc = Value::of_text("12abc");
  const Value text_1e3 = Value::of_text("1e3");
  const Value zero = Value::of_integer(0);
  EXPECT_SAME(arithmetic(ArithmeticOp::kAdd, text_12abc, zero), Value::of_integer(12), "'12abc' + 0");
  EXPECT_SAME(arithmetic(ArithmeticOp::kAdd, text_1e3, zero), Value::of_real(1000.0), "'1e3' + 0");
  EXPECT_SAME(bitwise(BitwiseOp::kOr, text_1e3, zero), Value::of_integer(1), "'1e3' | 0");
  EXPECT_SAME(arithmetic(ArithmeticOp::kAdd, Value::of_text("abc"), zero), Value::of_integer(0), "'abc' + 0");
  EXPECT_SAME(arithmetic(ArithmeticOp::kAdd, Value::of_text(" -inf"), zero), Value::of_real(-kInf), "' -inf' + 0");
  EXPECT_SAME(arithmetic(ArithmeticOp::kAdd, Value::of_text("infinity"), zero), Value::of_integer(0), "'infinity' + 0");
  EXPECT_SAME(arithmetic(ArithmeticOp::kAdd, Value::of_integer(kMax), Value::of_integer(1)),
              Value::of_real(9223372036854775808.0), "INT64_MAX + 1");
  EXPECT_SAME(arithmetic(ArithmeticOp::kDivide, Value::of_integer(kMin), Value::of_integer(-1)),
              Value::of_real(9223372036854775808.0), "INT64_MIN / -1");
  EXPECT_SAME(arithmetic(ArithmeticOp::kDivide, Value::of_integer(-7), Value::of_integer(2)), Value::of_integer(-3), "-7 / 2");
  EXPECT_SAME(arithmetic(ArithmeticOp::kRemainder, Value::of_integer(kMin), Value::of_integer(-1)), zero, "INT64_MIN % -1");
  EXPECT_SAME(arithmetic(ArithmeticOp::kDivide, Value::of_integer(1), zero), Value::null(), "1 / 0");
  EXPECT_SAME(arithmetic(ArithmeticOp::kRemainder, Value::of_real(7.5), Value::of_integer(2)), Value::of_real(1.0), "7.5 % 2");
  EXPECT_SAME(arithmetic(ArithmeticOp::kSubtract, Value::of_real(kInf), Value::of_real(kInf)), Value::null(), "Inf - Inf");
  EXPECT_SAME(negate(Value::of_integer(kMin)), Value::of_real(9223372036854775808.0), "-INT64_MIN");
  EXPECT_SAME(bitwise(BitwiseOp::kShiftLeft, Value::of_integer(1), Value::of_integer(64)), zero, "1 << 64");
  EXPECT_SAME(bitwise(BitwiseOp::kShiftRight, Value::of_integer(-8), Value::of_integer(100)), Value::of_integer(-1), "-8 >> 100");
  EXPECT_SAME(bitwise(BitwiseOp::kShiftLeft, Value::of_integer(8), Value::of_integer(-2)), Value::of_integer(2), "8 << -2");
  EXPECT_TRUE(is_true(Value::of_integer(2), false)) << "2 IS TRUE";
  EXPECT_SAME(compare(CompareOp::kEq, Value::of_integer(2), Value::of_integer(1), Affinity::kNone, Collation::kBinary), zero,
              "2 IS 1");
  EXPECT_FALSE(!is_true(Value::null(), true)) << "NULL IS FALSE";
  EXPECT_SAME(compare(CompareOp::kEq, Value::of_integer(1), Value::of_text("1"), Affinity::kNone, Collation::kBinary), zero,
              "1 = '1'");
  EXPECT_SAME(logical_and(Value::null(), zero), zero, "NULL AND 0");
  EXPECT_SAME(logical_or(Value::null(), zero), Value::null(), "NULL OR 0");
  EXPECT_SAME(concat(Value::of_real(1.0), Value::of_integer(2)), Value::of_text("1.02"), "1.0 || 2");

  EXPECT_SAME(cast(Value::of_text("3.0"), Affinity::kNumeric), Value::of_integer(3), "CAST('3.0' AS NUMERIC)");
  EXPECT_SAME(cast(Value::of_real(3.0), Affinity::kNumeric), Value::of_real(3.0), "CAST(3.0 AS NUMERIC)");
  EXPECT_SAME(cast(text_12abc, Affinity::kNumeric), Value::of_integer(12), "CAST('12abc' AS NUMERIC)");
  EXPECT_SAME(cast(text_1e3, Affinity::kNumeric), Value::of_integer(1000), "CAST('1e3' AS NUMERIC)");
  EXPECT_SAME(cast(Value::of_text("4503599627370497.0"), Affinity::kNumeric), Value::of_real(4503599627370497.0),
              "CAST('4503599627370497.0' AS NUMERIC): beyond 2^51");
  EXPECT_SAME(cast(Value::of_real(1e30), Affinity::kInteger), Value::of_integer(kMax), "CAST(1e30 AS INTEGER)");
  // SQLite's 18 approximate digits of 1/3 end in ...15 and round up: its
  // text is not the correctly rounded 0.33333333333333331.
  EXPECT_SAME(cast(Value::of_real(1.0 / 3), Affinity::kText), Value::of_text("0.33333333333333332"), "CAST(1.0/3 AS TEXT)");
  {
    Sqlite db;
    const std::vector<Value> r = row(db.prepare("SELECT CAST(1.0/3 AS TEXT), 1.0 || 2"), {});
    EXPECT_SAME(Value::of_text("0.33333333333333332"), r[0], "SQLite's CAST(1.0/3 AS TEXT)");
    EXPECT_SAME(Value::of_text("1.02"), r[1], "SQLite's 1.0 || 2");
  }
  EXPECT_SAME(cast(Value::of_integer(12), Affinity::kBlob), Value::of_blob("12"), "CAST(12 AS BLOB)");

  EXPECT_SAME(apply_column_affinity(Value::of_text("1.0"), Affinity::kInteger), Value::of_integer(1), "'1.0' into INTEGER");
  EXPECT_SAME(apply_column_affinity(Value::of_real(3.0), Affinity::kNumeric), Value::of_integer(3), "3.0 into NUMERIC");
  EXPECT_SAME(apply_column_affinity(Value::of_integer(3), Affinity::kReal), Value::of_real(3.0), "3 into REAL");
  EXPECT_SAME(apply_column_affinity(Value::of_text("inf"), Affinity::kNumeric), Value::of_text("inf"), "'inf' into NUMERIC");
  EXPECT_SAME(apply_column_affinity(Value::of_text("12abc"), Affinity::kNumeric), text_12abc, "'12abc' into NUMERIC");
  EXPECT_SAME(apply_column_affinity(Value::of_text("-0.0"), Affinity::kReal), Value::of_real(-0.0), "'-0.0' into REAL");
  EXPECT_SAME(apply_column_affinity(Value::of_blob("12"), Affinity::kInteger), Value::of_blob("12"), "x'3132' into INTEGER");
  EXPECT_SAME(apply_column_affinity(Value::of_integer(12), Affinity::kText), Value::of_text("12"), "12 into TEXT");

  EXPECT_EQ(affinity_of_type("FLOATING POINT"), Affinity::kInteger);
  EXPECT_EQ(affinity_of_type("VARCHAR(255)"), Affinity::kText);
  EXPECT_EQ(affinity_of_type("DOUBLE PRECISION"), Affinity::kReal);
  EXPECT_EQ(affinity_of_type(""), Affinity::kNumeric);
  EXPECT_EQ(comparison_affinity(Affinity::kText, Affinity::kNone), Affinity::kText);
  EXPECT_EQ(comparison_affinity(Affinity::kText, Affinity::kInteger), Affinity::kNumeric);
  EXPECT_EQ(comparison_affinity(Affinity::kText, Affinity::kBlob), Affinity::kBlob);
  EXPECT_EQ(comparison_affinity(Affinity::kNone, Affinity::kNone), Affinity::kNone);
}

}  // namespace
}  // namespace sql
}  // namespace sqlite_mt
