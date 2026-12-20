#ifndef SQLITE_MT_TESTS_UNIT_SQL_SQLITE_ORACLE_H
#define SQLITE_MT_TESTS_UNIT_SQL_SQLITE_ORACLE_H

// The pinned SQLite as the oracle of the SQL value tests (roadmap M4-2):
// statements on an in-memory database, values bound and read back, and
// random values of every storage class.

#include "sql/number.h"
#include "sql/value.h"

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
namespace oracle {

using Type = Value::Type;

inline constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
inline constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
inline const double kInf = std::numeric_limits<double>::infinity();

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

inline void bind(sqlite3_stmt* stmt, int index, const Value& v) {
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

inline Value column(sqlite3_stmt* stmt, int i) {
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
inline std::vector<Value> row(sqlite3_stmt* stmt, const std::vector<Value>& args) {
  sqlite3_reset(stmt);
  for (std::size_t i = 0; i < args.size(); ++i) bind(stmt, static_cast<int>(i + 1), args[i]);
  const int rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) throw std::runtime_error("step " + std::to_string(rc));
  std::vector<Value> out;
  for (int i = 0; i < sqlite3_column_count(stmt); ++i) out.push_back(column(stmt, i));
  return out;
}

// As row(), but a failed step gives false and SQLite's error message.
inline bool try_row(sqlite3_stmt* stmt, const std::vector<Value>& args, std::vector<Value>* out, std::string* error) {
  sqlite3_reset(stmt);
  for (std::size_t i = 0; i < args.size(); ++i) bind(stmt, static_cast<int>(i + 1), args[i]);
  const int rc = sqlite3_step(stmt);
  out->clear();
  if (rc != SQLITE_ROW) {
    *error = sqlite3_errmsg(sqlite3_db_handle(stmt));
    sqlite3_reset(stmt);
    return false;
  }
  for (int i = 0; i < sqlite3_column_count(stmt); ++i) out->push_back(column(stmt, i));
  return true;
}

inline void run(sqlite3_stmt* stmt, const std::vector<Value>& args) {
  sqlite3_reset(stmt);
  for (std::size_t i = 0; i < args.size(); ++i) bind(stmt, static_cast<int>(i + 1), args[i]);
  if (sqlite3_step(stmt) != SQLITE_DONE) throw std::runtime_error("step");
}

// The same value: same class, equal integers, REALs equal bit for bit.
inline bool same(const Value& a, const Value& b) {
  if (a.type != b.type) return false;
  switch (a.type) {
    case Type::kNull: return true;
    case Type::kInteger: return a.integer == b.integer;
    case Type::kReal: return std::memcmp(&a.real, &b.real, sizeof a.real) == 0;
    default: return a.bytes == b.bytes;
  }
}

inline std::string describe(const Value& v) {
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
                                           "4503599627370497", "1e18", "abc12", "12 34", "0.0", "1e-5", "TRUE",
                                           "\v12\f", "\r-3.5\r", "12\xC3\xA9", "\xA0" "5", "7\xFF", "\xC2\xA0" "1"};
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
    static const char* const kSpaces[] = {" ", "\t ", "  \n", "\v", "\f", "\r", "\r\n "};
    std::string s;
    const auto digits = [&](unsigned max) {
      const unsigned n = static_cast<unsigned>(rng_() % (max + 1));
      for (unsigned i = 0; i < n; ++i) s += static_cast<char>('0' + rng_() % 10);
    };
    if (rng_() % 4 == 0) s += kSpaces[rng_() % (sizeof kSpaces / sizeof kSpaces[0])];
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
    if (rng_() % 4 == 0) s += kSpaces[rng_() % (sizeof kSpaces / sizeof kSpaces[0])];
    if (rng_() % 6 == 0) s += rng_() % 2 ? "x" : (rng_() % 2 ? " 7" : "\x85");
    return s;
  }

  std::mt19937_64 rng_;
};

}  // namespace oracle
}  // namespace sql
}  // namespace sqlite_mt

#define EXPECT_SAME(ours, theirs, what)                                                                   \
  EXPECT_TRUE(same(ours, theirs)) << (what) << ": ours " << describe(ours) << ", SQLite " << describe(theirs)

#endif  // SQLITE_MT_TESTS_UNIT_SQL_SQLITE_ORACLE_H
