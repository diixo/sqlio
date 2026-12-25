#ifndef SQLIO_EXEC_EVALUATOR_H
#define SQLIO_EXEC_EVALUATOR_H

// Evaluation of bound expressions (roadmap M4-7; docs/sql/spec.md §3, §4;
// ADR-0003): a node's value as SQLite's VDBE computes it, with the
// affinities and collations the binder gave (M4-6) and M4-2's operations.
//
// - Literals as SQLite codes them (codeInteger, codeReal): an integer that
//   does not fit 64 bits is REAL, -9223372036854775808 is an INTEGER.
// - As SQLite codes them: in a value (a result, a SET, an argument) AND, OR
//   and BETWEEN evaluate all their operands (OP_And); in a condition (WHERE,
//   CASE WHEN) they are jumps (sqlite3ExprIfFalse / IfTrue with jumpIfNull),
//   NOT turning one into the other. An AND or OR with an operand always
//   true or false stands for one operand (sqlite3ExprSimplifiedAndOr).
//   CASE, coalesce, ifnull and IN evaluate only what they need, so a branch
//   not taken raises no error. A constant with a function runs once, where
//   it is first reached (OP_Once): the same errors as here.
// - IN (sqlite3ExprCodeIN): a list of more than two constants is a lookup,
//   whose values take the left operand's affinity (REAL as NUMERIC, none
//   as BLOB); a shorter or non-constant list compares element by element.
//   A NULL left operand, or a NULL in the list without a match, gives NULL;
//   a lookup evaluates its values before the left operand, a comparison of
//   elements every element until one matches.
//
// The tree is walked with a stack of its own, so a tree as tall as SQLite
// allows (1000) needs no deep recursion.

#include "core/result.h"
#include "format/sqlite_codec.h"
#include "sql/ast.h"
#include "sql/binder.h"

#include <cstdint>
#include <vector>

namespace sqlio {
namespace exec {

using sqlite_format::Value;

// A row of the statement's table: its rowid and its columns' values (the
// INTEGER PRIMARY KEY's being the rowid).
struct Row {
  std::int64_t rowid = 0;
  std::vector<Value> columns;
};

// A TEXT or BLOB over SQLITE_LIMIT_LENGTH (sqlite3VdbeMemTooBig).
inline constexpr Status kValueTooBig(StatusCode::kLimitExceeded, StatusDetail::kTooBig, "string or blob too big");

// Whether `v` is a TEXT or BLOB longer than `limit` bytes.
inline bool too_big(const Value& v, std::uint64_t limit) noexcept {
  return (v.type == Value::Type::kText || v.type == Value::Type::kBlob) && v.bytes.size() > limit;
}

// The size of the record SQLite's OP_MakeRecord would make of `values`
// (schema format 4: 0 and 1 without content bytes), header included; for
// the limit checks on the records SQLite makes as it runs (sorter rows, IN
// lookups, an INSERT ... SELECT's temporary rows).
std::uint64_t record_size(const std::vector<Value>& values) noexcept;

class Evaluator {
 public:
  // `results`: the SELECT's result columns, which aliases stand for.
  // `parameters`: the values of ?1, ?2, ... (NULL beyond them).
  Evaluator(const sql::Statement& statement, const sql::BoundStatement& bound, const std::vector<Value>& parameters,
            const std::vector<sql::ResultItem>* results = nullptr);

  // The value of `id` for `row` (nullptr where no table is in scope).
  // Errors: a function's (abs overflow, LIKE pattern too complex),
  // kUnsupported for what M4 does not evaluate.
  Result<Value> evaluate(sql::ExprId id, const Row* row);

  // Whether `id`, a condition (WHERE, CASE WHEN), is true for `row`.
  Result<bool> test(sql::ExprId id, const Row* row);

  // The value of a result column (an expression, or a column `*` gave).
  Result<Value> result(const sql::ResultItem& item, const Row* row);

  // SQLITE_LIMIT_LENGTH: a TEXT or BLOB longer than this, as any node's
  // value (a string literal, a column, a parameter, ||, a function's
  // result), fails the evaluation with kValueTooBig (SQLITE_TOOBIG), as
  // SQLite's VDBE checks each string it makes; a blob literal over it is
  // NULL instead (OP_Blob). No limit by default.
  void set_max_value_size(std::uint64_t bytes) noexcept { max_value_size_ = bytes; }

  // Set to true when a function the connection registered without
  // SQLITE_DETERMINISTIC is called: such a call stops an autocommit
  // statement from being retried (ADR-0001, ADR-0008). Null: not tracked.
  void set_nondeterministic_flag(bool* flag) noexcept { nondeterministic_ = flag; }

 private:
  // How a frame's value is used: as a value, or as SQLite's jumps
  // (sqlite3ExprIfFalse / sqlite3ExprIfTrue, with `null_jumps` as their
  // jumpIfNull). A condition frame may stop early and return the operand
  // that decided: the parent's decision on it is the same.
  enum class Use : std::uint8_t { kValue, kIfFalse, kIfTrue };

  struct Frame {
    explicit Frame(sql::ExprId node) : id(node) {}
    sql::ExprId id;
    Use use = Use::kValue;
    bool null_jumps = false;
    int step = 0;
    std::size_t index = 0;
    Value a;
    Value b;
    Value c;
    bool null_seen = false;
    std::vector<Value> set;  // an IN lookup's values
    std::vector<Value> args;  // a registered function's arguments
  };

  Result<Value> run(sql::ExprId id, const Row* row, Use use, bool null_jumps);
  // sqlite3ExprSimplifiedAndOr: an AND or OR with an operand that is always
  // true or always false stands for one of its operands.
  sql::ExprId simplified(sql::ExprId id) const { return simplified_[static_cast<std::size_t>(id)]; }
  bool always(sql::ExprId id, bool truth) const;

  const sql::Expr& node(sql::ExprId id) const { return statement_.exprs[static_cast<std::size_t>(id)]; }
  const sql::BoundExpr& bound(sql::ExprId id) const { return bound_.exprs[static_cast<std::size_t>(id)]; }
  Value column(const sql::BoundExpr& b, const Row* row) const;
  bool constant_list(sql::ExprId in) const;

  const sql::Statement& statement_;
  const sql::BoundStatement& bound_;
  const std::vector<Value>& parameters_;
  bool content_unread(sql::ExprId id, const Value& v) const;

  const std::vector<sql::ResultItem>* results_;
  std::uint64_t max_value_size_ = ~std::uint64_t{0};
  bool oversized_ = false;  // a frame finished with a value over max_value_size_
  bool* nondeterministic_ = nullptr;
  std::vector<Frame> stack_;
  std::vector<sql::ExprId> simplified_;
};

// A literal's value (kInteger, kFloat, kString, kBlob, kNull), negated as
// SQLite's TK_UMINUS of a literal codes it when `negate`.
Value literal_value(const sql::Expr& e, bool negate);

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_EVALUATOR_H
