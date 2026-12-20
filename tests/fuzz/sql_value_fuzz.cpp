// Differential libFuzzer target for SQL values (roadmap M4-2; docs/sql/spec.md
// §3, §4): each input picks an operator, a CAST, a store into a column, a
// built-in function or LIKE, and the values it applies to; sqlite-mt's result
// must equal the pinned SQLite's bit for bit, errors included. SQLite is the
// test oracle only (ADR-0007): it is linked into this target, never into the
// engine. A difference aborts.

#include "sql/functions.h"
#include "sql/value.h"

#include <sqlite3.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using sqlite_mt::Result;
using sqlite_mt::StatusCode;
using namespace sqlite_mt::sql;  // NOLINT(google-build-using-namespace)
using Type = Value::Type;

[[noreturn]] void fail(const char* what) {
  std::fprintf(stderr, "sql_value_fuzz: %s differs from SQLite\n", what);
  std::abort();
}

const Affinity kColumnAffinities[] = {Affinity::kInteger, Affinity::kReal, Affinity::kNumeric, Affinity::kText,
                                      Affinity::kBlob};

// Reads the fuzzer's bytes; past the end everything is zero.
class Input {
 public:
  Input(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}
  std::uint8_t byte() { return at_ < size_ ? data_[at_++] : 0; }
  std::uint64_t u64() {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | byte();
    return v;
  }
  std::string bytes(std::size_t n) {
    std::string s;
    while (n-- > 0 && at_ < size_) s += static_cast<char>(data_[at_++]);
    return s;
  }
  Value value() {
    switch (byte() % 6) {
      case 0: return Value::null();
      case 1: return Value::of_integer(static_cast<std::int64_t>(u64()));
      case 2: return Value::of_integer(static_cast<std::int8_t>(byte()));
      case 3: {
        double d = 0.0;
        const std::uint64_t bits = u64();
        std::memcpy(&d, &bits, sizeof d);
        return std::isnan(d) ? Value::null() : Value::of_real(d);  // SQLite binds NaN as NULL
      }
      case 4: return Value::of_text(bytes(byte() % 40));
      default: return Value::of_blob(bytes(byte() % 40));
    }
  }

 private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t at_ = 0;
};

// The SQL of each operation, with ?1 ?2 ?3 as its operands.
const char* const kSql[] = {
    "SELECT ?1 + ?2", "SELECT ?1 - ?2", "SELECT ?1 * ?2", "SELECT ?1 / ?2", "SELECT ?1 % ?2",
    "SELECT ?1 & ?2", "SELECT ?1 | ?2", "SELECT ?1 << ?2", "SELECT ?1 >> ?2", "SELECT ~?1", "SELECT -?1",
    "SELECT ?1 || ?2", "SELECT ?1 AND ?2", "SELECT ?1 OR ?2", "SELECT NOT ?1", "SELECT ?1 IS TRUE",
    "SELECT ?1 = ?2", "SELECT ?1 < ?2", "SELECT ?1 >= ?2", "SELECT ?1 IS ?2", "SELECT ?1 < ?2 COLLATE NOCASE",
    "SELECT CAST(?1 AS INTEGER)", "SELECT CAST(?1 AS REAL)", "SELECT CAST(?1 AS NUMERIC)",
    "SELECT CAST(?1 AS TEXT)", "SELECT CAST(?1 AS BLOB)",
    "SELECT typeof(?1)", "SELECT length(?1)", "SELECT abs(?1)", "SELECT lower(?1)", "SELECT upper(?1)",
    "SELECT nullif(?1, ?2)", "SELECT substr(?1, ?2)", "SELECT substr(?1, ?2, ?3)", "SELECT round(?1)",
    "SELECT round(?1, ?2)", "SELECT ?1 LIKE ?2", "SELECT ?1 LIKE ?2 ESCAPE ?3",
    "SELECT i = ?1, r < ?1, n >= ?1, x = ?1, b < ?1, x IS ?1, i = ?1 COLLATE NOCASE FROM t",
    "SELECT i, r, n, x, b FROM t",
};
constexpr int kOperations = sizeof kSql / sizeof kSql[0];
constexpr int kStore = kOperations - 1;          // a stored into a column of each affinity
constexpr int kCompareColumns = kOperations - 2;  // stored a compared with b

struct Oracle {
  sqlite3* db = nullptr;
  sqlite3_stmt* statements[kOperations] = {};
  sqlite3_stmt* insert = nullptr;

  Oracle() {
    if (sqlite3_open(":memory:", &db) != SQLITE_OK ||
        sqlite3_exec(db, "CREATE TABLE t(i INTEGER, r REAL, n NUMERIC, x TEXT, b BLOB)", nullptr, nullptr,
                     nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO t(rowid, i, r, n, x, b) VALUES (1, ?1, ?1, ?1, ?1, ?1)", -1,
                           &insert, nullptr) != SQLITE_OK) {
      std::abort();
    }
    for (int i = 0; i < kOperations; ++i) {
      if (sqlite3_prepare_v2(db, kSql[i], -1, &statements[i], nullptr) != SQLITE_OK) std::abort();
    }
  }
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

bool same(const Value& a, const Value& b) {
  if (a.type != b.type) return false;
  switch (a.type) {
    case Type::kNull: return true;
    case Type::kInteger: return a.integer == b.integer;
    case Type::kReal: return std::memcmp(&a.real, &b.real, sizeof a.real) == 0;
    default: return a.bytes == b.bytes;
  }
}

Result<Value> ours(int op, const Value& a, const Value& b, const Value& c) {
  const Collation binary = Collation::kBinary;
  switch (op) {
    case 0: return arithmetic(ArithmeticOp::kAdd, a, b);
    case 1: return arithmetic(ArithmeticOp::kSubtract, a, b);
    case 2: return arithmetic(ArithmeticOp::kMultiply, a, b);
    case 3: return arithmetic(ArithmeticOp::kDivide, a, b);
    case 4: return arithmetic(ArithmeticOp::kRemainder, a, b);
    case 5: return bitwise(BitwiseOp::kAnd, a, b);
    case 6: return bitwise(BitwiseOp::kOr, a, b);
    case 7: return bitwise(BitwiseOp::kShiftLeft, a, b);
    case 8: return bitwise(BitwiseOp::kShiftRight, a, b);
    case 9: return bit_not(a);
    case 10: return negate(a);
    case 11: return concat(a, b);
    case 12: return logical_and(a, b);
    case 13: return logical_or(a, b);
    case 14: return logical_not(a);
    case 15: return Value::of_integer(is_true(a, false) ? 1 : 0);
    case 16: return compare(CompareOp::kEq, a, b, Affinity::kNone, binary);
    case 17: return compare(CompareOp::kLt, a, b, Affinity::kNone, binary);
    case 18: return compare(CompareOp::kGe, a, b, Affinity::kNone, binary);
    case 19: return Value::of_integer(is_same(a, b, Affinity::kNone, binary) ? 1 : 0);
    case 20: return compare(CompareOp::kLt, a, b, Affinity::kNone, Collation::kNocase);
    case 21: return cast(a, Affinity::kInteger);
    case 22: return cast(a, Affinity::kReal);
    case 23: return cast(a, Affinity::kNumeric);
    case 24: return cast(a, Affinity::kText);
    case 25: return cast(a, Affinity::kBlob);
    case 26: return typeof_function(a);
    case 27: return length_function(a);
    case 28: return abs_function(a);
    case 29: return lower_function(a);
    case 30: return upper_function(a);
    case 31: return nullif_function(a, b, binary);
    case 32: return substr_function(a, b);
    case 33: return substr_function(a, b, c);
    case 34: return round_function(a);
    case 35: return round_function(a, b);
    case 36: return like(a, b);
    default: return like(a, b, c);
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static Oracle oracle;
  Input input(data, size);
  const int op = input.byte() % kOperations;
  const Value a = input.value();
  const Value b = input.value();
  const Value c = input.value();

  if (op == kStore || op == kCompareColumns) {
    sqlite3_reset(oracle.insert);
    bind(oracle.insert, 1, a);
    if (sqlite3_step(oracle.insert) != SQLITE_DONE) std::abort();
    sqlite3_stmt* select = oracle.statements[op];
    sqlite3_reset(select);
    if (op == kCompareColumns) bind(select, 1, b);
    if (sqlite3_step(select) != SQLITE_ROW) std::abort();
    Value stored[5];
    for (int i = 0; i < 5; ++i) stored[i] = apply_column_affinity(a, kColumnAffinities[i]);
    if (op == kStore) {
      for (int i = 0; i < 5; ++i) {
        if (!same(stored[i], column(select, i))) fail("a store into a column");
      }
      return 0;
    }
    const auto aff = [](int i) { return comparison_affinity(kColumnAffinities[i], Affinity::kNone); };
    const Collation binary = Collation::kBinary;
    const Value expected[] = {
        compare(CompareOp::kEq, stored[0], b, aff(0), binary),
        compare(CompareOp::kLt, stored[1], b, aff(1), binary),
        compare(CompareOp::kGe, stored[2], b, aff(2), binary),
        compare(CompareOp::kEq, stored[3], b, aff(3), binary),
        compare(CompareOp::kLt, stored[4], b, aff(4), binary),
        Value::of_integer(is_same(stored[3], b, aff(3), binary) ? 1 : 0),
        compare(CompareOp::kEq, stored[0], b, aff(0), Collation::kNocase),
    };
    for (int i = 0; i < 7; ++i) {
      if (!same(expected[i], column(select, i))) fail("a comparison with a column");
    }
    return 0;
  }

  sqlite3_stmt* stmt = oracle.statements[op];
  sqlite3_reset(stmt);
  sqlite3_clear_bindings(stmt);
  const int parameters = sqlite3_bind_parameter_count(stmt);
  const Value* operands[] = {&a, &b, &c};
  for (int i = 0; i < parameters; ++i) bind(stmt, i + 1, *operands[i]);
  const int rc = sqlite3_step(stmt);
  const Result<Value> result = ours(op, a, b, c);
  if (rc == SQLITE_ROW) {
    if (!result.ok() || !same(result.value(), column(stmt, 0))) fail(kSql[op]);
  } else {
    if (result.ok() || result.status().code() != StatusCode::kError ||
        std::strcmp(result.status().message(), sqlite3_errmsg(oracle.db)) != 0) {
      fail(kSql[op]);
    }
  }
  sqlite3_reset(stmt);
  return 0;
}
