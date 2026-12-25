#include "exec/evaluator.h"

#include "sql/functions.h"
#include "sql/number.h"
#include "sql/value.h"

#include <cstddef>
#include <limits>
#include <utility>

namespace sqlio {
namespace exec {
namespace {

using sql::Expr;
using sql::ExprId;
using sql::ExprKind;
using sql::Tk;
using sql::Affinity;
using sql::Collation;

constexpr Status kNotEvaluated(StatusCode::kUnsupported, "the expression is not evaluated in M4");

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// sqlite3DecOrHexToI64: 0 an integer that fits, 2 too large, 3 exactly
// 2^63 (decimal); hexadecimal as two's complement (the binder refused more
// than 16 digits, and -0x8000000000000000).
int dec_or_hex(const std::string& text, std::int64_t* value) {
  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    std::uint64_t u = 0;
    for (std::size_t i = 2; i < text.size(); ++i) u = u * 16 + static_cast<std::uint64_t>(hex_digit(text[i]));
    *value = static_cast<std::int64_t>(u);
    return 0;
  }
  switch (sql::text_to_int64(text, value)) {
    case sql::IntParse::kOk: return 0;
    case sql::IntParse::kPlus2Pow63: return 3;
    default: return 2;
  }
}

sql::CompareOp compare_op(Tk op) {
  switch (op) {
    case Tk::kEq: return sql::CompareOp::kEq;
    case Tk::kNe: return sql::CompareOp::kNe;
    case Tk::kLt: return sql::CompareOp::kLt;
    case Tk::kLe: return sql::CompareOp::kLe;
    case Tk::kGt: return sql::CompareOp::kGt;
    default: return sql::CompareOp::kGe;
  }
}

}  // namespace

Value literal_value(const Expr& e, bool negate) {
  switch (e.kind) {
    case ExprKind::kInteger: {
      // codeInteger: too large is REAL, except -2^63.
      std::int64_t v = 0;
      const int c = dec_or_hex(e.text, &v);
      if ((c == 3 && !negate) || c == 2) {
        const double r = sql::text_to_real(e.text).value;
        return Value::of_real(negate ? -r : r);
      }
      if (negate) {
        if (c == 3 || v == std::numeric_limits<std::int64_t>::min()) return Value::of_integer(std::numeric_limits<std::int64_t>::min());
        return Value::of_integer(-v);
      }
      return Value::of_integer(v);
    }
    case ExprKind::kFloat: {
      const double r = sql::text_to_real(e.text).value;
      return Value::of_real(negate ? -r : r);
    }
    case ExprKind::kString: return Value::of_text(e.text);
    case ExprKind::kBlob: {
      std::string bytes;
      for (std::size_t i = 0; i + 1 < e.text.size(); i += 2) {
        bytes.push_back(static_cast<char>(hex_digit(e.text[i]) * 16 + hex_digit(e.text[i + 1])));
      }
      return Value::of_blob(std::move(bytes));
    }
    default: return Value::null();
  }
}

std::uint64_t record_size(const std::vector<Value>& values) noexcept {
  std::uint64_t header = 0;
  std::uint64_t content = 0;
  for (const Value& v : values) {
    std::uint64_t serial = 0;
    switch (v.type) {
      case Value::Type::kNull: break;
      case Value::Type::kInteger: {
        const std::int64_t i = v.integer;
        if (i == 0 || i == 1) {
          serial = 8;
        } else {
          const std::uint64_t u = i < 0 ? ~static_cast<std::uint64_t>(i) : static_cast<std::uint64_t>(i);
          serial = u <= 127 ? 1 : u <= 32767 ? 2 : u <= 8388607 ? 3 : u <= 2147483647 ? 4 : u <= 0x7fffffffffffULL ? 5 : 6;
          static const std::uint64_t kBytes[] = {0, 1, 2, 3, 4, 6, 8};
          content += kBytes[serial];
        }
        break;
      }
      case Value::Type::kReal:
        serial = 7;
        content += 8;
        break;
      case Value::Type::kText:
      case Value::Type::kBlob:
        serial = v.bytes.size() * 2 + (v.type == Value::Type::kText ? 13 : 12);
        content += v.bytes.size();
        break;
    }
    header += sqlite_format::varint_size(serial);
  }
  // The header's own size: one byte up to 126, else its varint (sqlite3VdbeMakeRecord).
  header += header + 1 <= 127 ? 1 : sqlite_format::varint_size(header + sqlite_format::varint_size(header));
  return header + content;
}

Evaluator::Evaluator(const sql::Statement& statement, const sql::BoundStatement& bound,
                     const std::vector<Value>& parameters, const std::vector<sql::ResultItem>* results)
    : statement_(statement), bound_(bound), parameters_(parameters), results_(results) {
  // Children come before their parents in the node array, so one pass in
  // order sees each operand's simplification first.
  simplified_.resize(statement.exprs.size());
  for (std::size_t i = 0; i < statement.exprs.size(); ++i) {
    const ExprId id = static_cast<ExprId>(i);
    simplified_[i] = id;
    const Expr& e = statement.exprs[i];
    if (e.kind != ExprKind::kBinary || (e.op != Tk::kAnd && e.op != Tk::kOr)) continue;
    if (e.left > id || e.right > id) continue;  // not built bottom-up: left as it is
    const ExprId l = simplified_[static_cast<std::size_t>(e.left)];
    const ExprId r = simplified_[static_cast<std::size_t>(e.right)];
    const bool is_and = e.op == Tk::kAnd;
    if (always(l, true) || always(r, false)) {
      simplified_[i] = is_and ? r : l;
    } else if (always(r, true) || always(l, false)) {
      simplified_[i] = is_and ? l : r;
    }
  }
}

// ExprAlwaysTrue / ExprAlwaysFalse: an integer literal of 32 bits other than
// 0 / equal to 0 (EP_IsTrue, EP_IsFalse), or a TRUE / FALSE.
bool Evaluator::always(ExprId id, bool truth) const {
  const sql::BoundExpr& b = bound(id);
  if (b.ref == sql::Ref::kAlias) {
    if (results_ == nullptr) return false;
    id = (*results_)[static_cast<std::size_t>(b.result)].expr;  // resolveAlias' copy keeps the flags
  }
  const sql::BoundExpr& t = bound(id);
  if (t.ref == sql::Ref::kTrue) return truth;
  if (t.ref == sql::Ref::kFalse) return !truth;
  return truth ? node(id).is_true : node(id).is_false;
}

Value Evaluator::column(const sql::BoundExpr& b, const Row* row) const {
  if (b.ref == sql::Ref::kRowid) return Value::of_integer(row->rowid);
  return row->columns[static_cast<std::size_t>(b.column)];
}

// Whether the column read by the frame on top, `id`, is used only where
// SQLite's OP_Column does not load a value on overflow pages (OPFLAG_TYPEOFARG,
// OPFLAG_LENGTHARG; sqlite3VdbeTypeofColumn): the argument of typeof(), of
// length() when it is a blob, or the operand of IS [NOT] NULL in a
// condition. A value over SQLITE_LIMIT_LENGTH is always on overflow pages
// once the limit is above a page's local payload.
bool Evaluator::content_unread(sql::ExprId id, const Value& v) const {
  if (stack_.size() < 2) return false;
  const Frame& parent = stack_[stack_.size() - 2];
  const Expr& p = node(parent.id);
  const sql::BoundExpr& pb = bound(parent.id);
  if (p.kind == ExprKind::kFunction && p.list.size() == 1 && p.list[0] == id) {
    return pb.function == sql::Function::kTypeof ||
           (pb.function == sql::Function::kLength && v.type == Value::Type::kBlob);
  }
  const bool null_test = p.kind == ExprKind::kIsNull || p.kind == ExprKind::kNotNull ||
                         ((p.kind == ExprKind::kIs || p.kind == ExprKind::kIsNot) && p.right != sql::kNoExpr &&
                          node(p.right).kind == ExprKind::kNull);
  return null_test && p.left == id && parent.use != Use::kValue;
}

Result<Value> Evaluator::result(const sql::ResultItem& item, const Row* row) {
  if (item.expr != sql::kNoExpr) return evaluate(item.expr, row);
  const Value& v = row->columns[static_cast<std::size_t>(item.column)];
  if (too_big(v, max_value_size_)) return kValueTooBig;  // OP_Column
  return v;
}

// sqlite3InRhsIsConstant: every element constant (no column; parameters
// count as constants), aliases standing for their expressions.
bool Evaluator::constant_list(ExprId in) const {
  std::vector<ExprId> todo(node(in).list.begin(), node(in).list.end());
  while (!todo.empty()) {
    const ExprId id = todo.back();
    todo.pop_back();
    const sql::BoundExpr& b = bound(id);
    if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return false;
    if (b.ref == sql::Ref::kAlias) {
      todo.push_back((*results_)[static_cast<std::size_t>(b.result)].expr);
      continue;
    }
    // A function the connection registered without SQLITE_DETERMINISTIC is
    // not constant (sqlite3ExprIsConstant): the list is then compared
    // element by element, each evaluated as it is reached.
    if (b.function == sql::Function::kUser && !b.user->deterministic) return false;
    const Expr& e = node(id);
    if (e.kind == ExprKind::kDot) return false;
    for (const ExprId item : e.list) todo.push_back(item);
    if (e.left != sql::kNoExpr) todo.push_back(e.left);
    if (e.right != sql::kNoExpr) todo.push_back(e.right);
  }
  return true;
}

Result<Value> Evaluator::evaluate(ExprId root, const Row* row) { return run(root, row, Use::kValue, false); }

// A WHERE or a CASE WHEN: sqlite3ExprIfFalse(..., SQLITE_JUMPIFNULL).
Result<bool> Evaluator::test(ExprId root, const Row* row) {
  Result<Value> v = run(root, row, Use::kIfFalse, true);
  if (!v.ok()) return v.status();
  return sql::is_true(v.value(), false);
}

Result<Value> Evaluator::run(ExprId root, const Row* row, Use use, bool null_jumps) {
  stack_.clear();
  oversized_ = false;
  Frame first{root};
  first.use = use;
  first.null_jumps = null_jumps;
  stack_.push_back(std::move(first));
  Value ret;  // the value of the frame that finished last
  const auto truth = [](const Value& v) { return sql::is_true(v, false); };
  const auto falsity = [](const Value& v) { return v.type != Value::Type::kNull && !sql::is_true(v, false); };
  const auto null = [](const Value& v) { return v.type == Value::Type::kNull; };
  while (!stack_.empty()) {
    if (oversized_) return kValueTooBig;
    Frame& f = stack_.back();
    const Expr& e = node(f.id);
    const sql::BoundExpr& b = bound(f.id);
    // Moves on to `child`; `f` must not be used after it.
    const auto call = [this](ExprId child, Use child_use = Use::kValue, bool child_null_jumps = false) {
      Frame next{child};
      next.use = child_use;
      next.null_jumps = child_null_jumps;
      stack_.push_back(std::move(next));
    };
    // Replaces the frame by `next`, used the same way.
    const auto become = [&f](ExprId next) {
      const Use u = f.use;
      const bool nj = f.null_jumps;
      f = Frame{next};
      f.use = u;
      f.null_jumps = nj;
    };
    // A blob literal over the limit is NULL: OP_Blob ignores the TOOBIG of
    // sqlite3VdbeMemSetStr, which left the register NULL (OP_String8
    // checks first and fails).
    const auto finish = [this, &ret, &e](Value v) {
      if (too_big(v, max_value_size_)) {
        if (e.kind == ExprKind::kBlob) {
          v = Value::null();
        } else {
          oversized_ = true;
        }
      }
      ret = std::move(v);
      stack_.pop_back();
    };
    switch (e.kind) {
      case ExprKind::kInteger:
      case ExprKind::kFloat:
      case ExprKind::kString:
      case ExprKind::kBlob:
      case ExprKind::kNull:
        finish(literal_value(e, false));
        continue;
      case ExprKind::kVariable: {
        const std::size_t n = static_cast<std::size_t>(e.number);
        finish(n >= 1 && n <= parameters_.size() ? parameters_[n - 1] : Value::null());
        continue;
      }
      case ExprKind::kId:
      case ExprKind::kDot:
        switch (b.ref) {
          case sql::Ref::kColumn:
          case sql::Ref::kRowid: {
            Value v = column(b, row);
            if (content_unread(f.id, v)) {  // no limit: SQLite does not load the content
              ret = std::move(v);
              stack_.pop_back();
              continue;
            }
            finish(std::move(v));
            continue;
          }
          case sql::Ref::kTrue: finish(Value::of_integer(1)); continue;
          case sql::Ref::kFalse: finish(Value::of_integer(0)); continue;
          case sql::Ref::kAlias: become((*results_)[static_cast<std::size_t>(b.result)].expr); continue;
          default: return kNotEvaluated;
        }
      case ExprKind::kCollate:
        become(e.left);
        continue;
      case ExprKind::kCast:
        if (f.step == 0) {
          f.step = 1;
          call(e.left);
          continue;
        }
        finish(sql::cast(ret, sql::affinity_of_type(e.text)));
        continue;
      case ExprKind::kUnary: {
        const Expr& operand = node(e.left);
        if (e.op == Tk::kMinus && (operand.kind == ExprKind::kInteger || operand.kind == ExprKind::kFloat)) {
          finish(literal_value(operand, true));  // TK_UMINUS of a literal
          continue;
        }
        if (f.step == 0) {
          f.step = 1;
          if (e.op == Tk::kNot && f.use != Use::kValue) {
            // IfFalse(NOT x) is IfTrue(x), and the reverse.
            call(e.left, f.use == Use::kIfFalse ? Use::kIfTrue : Use::kIfFalse, f.null_jumps);
          } else {
            call(e.left);
          }
          continue;
        }
        switch (e.op) {
          case Tk::kMinus: finish(sql::negate(ret)); break;
          case Tk::kNot: finish(sql::logical_not(ret)); break;
          case Tk::kBitnot: finish(sql::bit_not(ret)); break;
          default: finish(std::move(ret)); break;  // unary +
        }
        continue;
      }
      case ExprKind::kBinary: {
        const bool logical = e.op == Tk::kAnd || e.op == Tk::kOr;
        if (logical && f.step == 0 && simplified(f.id) != f.id) {
          if (f.use != Use::kValue) {
            become(simplified(f.id));
            continue;
          }
          f.step = 10;  // the simplified operand as a value, then OP_And with itself
          call(simplified(f.id));
          continue;
        }
        if (f.step == 10) {
          finish(sql::logical_and(ret, ret));
          continue;
        }
        if (logical && f.use != Use::kValue) {
          // The jumps of sqlite3ExprIfFalse / sqlite3ExprIfTrue: the first
          // operand decides alone when it can; the operand that decided is
          // the value the parent decides on.
          const bool is_and = e.op == Tk::kAnd;
          const bool if_false = f.use == Use::kIfFalse;
          const bool nj = f.null_jumps;
          if (f.step == 0) {
            f.step = 1;
            if (is_and == if_false) {  // IfFalse(AND), IfTrue(OR): the same jump on the first
              call(e.left, f.use, nj);
            } else {  // IfTrue(AND): IfFalse(first, !nj); IfFalse(OR): IfTrue(first, !nj)
              call(e.left, if_false ? Use::kIfTrue : Use::kIfFalse, !nj);
            }
            continue;
          }
          if (f.step == 1) {
            const bool decides = is_and ? (falsity(ret) || (null(ret) && (if_false ? nj : !nj)))
                                        : (truth(ret) || (null(ret) && (if_false ? !nj : nj)));
            if (decides) {
              finish(std::move(ret));
              continue;
            }
            f.step = 2;
            call(e.right, f.use, nj);
            continue;
          }
          finish(std::move(ret));
          continue;
        }
        if (f.step == 0) {
          f.step = 1;
          call(e.left);
          continue;
        }
        if (f.step == 1) {
          f.a = std::move(ret);
          f.step = 2;
          call(e.right);
          continue;
        }
        const Value& l = f.a;
        const Value& r = ret;
        switch (e.op) {
          case Tk::kAnd: finish(sql::logical_and(l, r)); break;
          case Tk::kOr: finish(sql::logical_or(l, r)); break;
          case Tk::kPlus: finish(sql::arithmetic(sql::ArithmeticOp::kAdd, l, r)); break;
          case Tk::kMinus: finish(sql::arithmetic(sql::ArithmeticOp::kSubtract, l, r)); break;
          case Tk::kStar: finish(sql::arithmetic(sql::ArithmeticOp::kMultiply, l, r)); break;
          case Tk::kSlash: finish(sql::arithmetic(sql::ArithmeticOp::kDivide, l, r)); break;
          case Tk::kRem: finish(sql::arithmetic(sql::ArithmeticOp::kRemainder, l, r)); break;
          case Tk::kConcat: finish(sql::concat(l, r)); break;
          case Tk::kBitand: finish(sql::bitwise(sql::BitwiseOp::kAnd, l, r)); break;
          case Tk::kBitor: finish(sql::bitwise(sql::BitwiseOp::kOr, l, r)); break;
          case Tk::kLshift: finish(sql::bitwise(sql::BitwiseOp::kShiftLeft, l, r)); break;
          case Tk::kRshift: finish(sql::bitwise(sql::BitwiseOp::kShiftRight, l, r)); break;
          case Tk::kEq: case Tk::kNe: case Tk::kLt: case Tk::kLe: case Tk::kGt: case Tk::kGe:
            finish(sql::compare(compare_op(e.op), l, r, b.comparison.affinity, b.comparison.collation));
            break;
          default: return kNotEvaluated;
        }
        continue;
      }
      case ExprKind::kIs:
      case ExprKind::kIsNot: {
        if (b.truth) {  // TK_TRUTH: NULL is neither TRUE nor FALSE
          const bool is_not = e.kind == ExprKind::kIsNot;
          if (f.step == 0) {
            f.step = 1;
            if (f.use == Use::kValue) {
              call(e.left);
            } else {
              // sqlite3ExprIfFalse / IfTrue of TK_TRUTH: x tested by jumps.
              const bool positive = b.truth_value != is_not;  // IS TRUE, IS NOT FALSE
              const bool if_false = f.use == Use::kIfFalse;
              const Use u = positive == if_false ? Use::kIfFalse : Use::kIfTrue;
              call(e.left, u, if_false ? !is_not : is_not);
            }
            continue;
          }
          const bool truth_of = !null(ret) && truth(ret);
          const bool is = b.truth_value ? truth_of : (!null(ret) && !truth_of);
          finish(Value::of_integer(is != is_not ? 1 : 0));
          continue;
        }
        if (f.step == 0) {
          f.step = 1;
          call(e.left);
          continue;
        }
        if (f.step == 1) {
          f.a = std::move(ret);
          f.step = 2;
          call(e.right);
          continue;
        }
        const bool is = sql::is_same(f.a, ret, b.comparison.affinity, b.comparison.collation);
        finish(Value::of_integer(is == (e.kind == ExprKind::kIs) ? 1 : 0));
        continue;
      }
      case ExprKind::kIsNull:
      case ExprKind::kNotNull: {
        if (f.step == 0) {
          f.step = 1;
          call(e.left);
          continue;
        }
        finish(Value::of_integer(null(ret) == (e.kind == ExprKind::kIsNull) ? 1 : 0));
        continue;
      }
      case ExprKind::kBetween: {
        // exprCodeBetween: x >= low AND x <= high, x evaluated once; as a
        // value both comparisons, as jumps the AND's.
        if (f.step == 0) {
          f.step = 1;
          call(e.left);
          continue;
        }
        if (f.step == 1) {
          f.a = std::move(ret);
          f.step = 2;
          call(e.list[0]);
          continue;
        }
        if (f.step == 2) {
          f.b = sql::compare(sql::CompareOp::kGe, f.a, ret, b.elements[0].affinity, b.elements[0].collation);
          if (f.use != Use::kValue) {
            const bool if_false = f.use == Use::kIfFalse;
            if (falsity(f.b) || (null(f.b) && (if_false ? f.null_jumps : !f.null_jumps))) {
              finish(std::move(f.b));
              continue;
            }
          }
          f.step = 3;
          call(e.list[1]);
          continue;
        }
        const Value high = sql::compare(sql::CompareOp::kLe, f.a, ret, b.elements[1].affinity, b.elements[1].collation);
        finish(f.use == Use::kValue ? sql::logical_and(f.b, high) : high);
        continue;
      }
      case ExprKind::kIn: {
        if (e.list.empty()) {
          finish(Value::of_integer(0));
          continue;
        }
        const Collation coll = b.comparison.collation;
        if (f.step == 0) {
          if (e.list.size() > 2 && constant_list(f.id)) {
            // A lookup (sqlite3FindInIndex): its values first, each with the
            // left operand's affinity, REAL as NUMERIC (sqlite3CodeRhsOfIN).
            f.step = 20;
            call(e.list[0]);
            continue;
          }
          f.step = 1;  // element by element: the left operand first
          call(e.left);
          continue;
        }
        if (f.step == 20) {
          const Affinity set = b.comparison.affinity == Affinity::kReal ? Affinity::kNumeric : b.comparison.affinity;
          f.set.push_back(sql::apply_column_affinity(std::move(ret), set));
          // Each value goes into the lookup as a record (sqlite3CodeRhsOfIN).
          if (record_size({f.set.back()}) > max_value_size_) return kValueTooBig;
          if (++f.index < e.list.size()) {
            call(e.list[f.index]);
            continue;
          }
          f.step = 21;
          call(e.left);
          continue;
        }
        if (f.step == 21) {
          if (null(ret)) {
            finish(Value::null());
            continue;
          }
          const Value lhs = sql::apply_column_affinity(std::move(ret), b.comparison.affinity);
          bool found = false;
          for (const Value& v : f.set) {
            if (null(v)) {
              f.null_seen = true;
            } else if (truth(sql::compare(sql::CompareOp::kEq, lhs, v, Affinity::kNone, coll))) {
              found = true;
              break;
            }
          }
          if (found) {
            finish(Value::of_integer(1));
          } else {
            finish(f.null_seen ? Value::null() : Value::of_integer(0));
          }
          continue;
        }
        if (f.step == 1) {
          f.a = std::move(ret);
          f.step = 2;
          call(e.list[0]);
          continue;
        }
        // Each element in turn, until one matches; a NULL left operand
        // matches none, but every element is still evaluated.
        const Value eq = sql::compare(sql::CompareOp::kEq, f.a, ret, b.comparison.affinity, coll);
        if (null(eq)) {
          f.null_seen = true;
        } else if (truth(eq)) {
          finish(Value::of_integer(1));
          continue;
        }
        if (++f.index < e.list.size()) {
          call(e.list[f.index]);
          continue;
        }
        finish(f.null_seen ? Value::null() : Value::of_integer(0));
        continue;
      }
      case ExprKind::kCase: {
        const bool has_base = e.left != sql::kNoExpr;
        const std::size_t pairs = e.list.size() / 2;
        if (f.step == 0) {
          f.step = 1;
          if (has_base) {
            call(e.left);
            continue;
          }
        }
        if (f.step == 1) {
          if (has_base) f.a = std::move(ret);
          f.step = 2;
          f.index = 0;
        } else if (f.step == 3) {
          // A WHEN's outcome: does it match?
          const bool match = has_base ? truth(sql::compare(sql::CompareOp::kEq, f.a, ret, b.elements[f.index].affinity,
                                                           b.elements[f.index].collation))
                                      : truth(ret);
          if (match) {
            f = Frame{e.list[2 * f.index + 1]};  // its THEN, as a value
            continue;
          }
          ++f.index;
          f.step = 2;
        }
        if (f.index < pairs) {
          f.step = 3;
          if (has_base) {
            call(e.list[2 * f.index]);
          } else {
            call(e.list[2 * f.index], Use::kIfFalse, true);  // a searched WHEN: IfFalse(..., JUMPIFNULL)
          }
          continue;
        }
        if (e.list.size() % 2 == 1) {
          f = Frame{e.list.back()};  // ELSE, as a value
          continue;
        }
        finish(Value::null());
        continue;
      }
      case ExprKind::kFunction:
      case ExprKind::kLike: {
        const std::size_t n = e.list.size();
        if (b.function == sql::Function::kCoalesce || b.function == sql::Function::kIfnull) {
          if (f.step == 1) {
            if (!null(ret) || f.index + 1 >= n) {
              finish(std::move(ret));
              continue;
            }
            ++f.index;
          }
          f.step = 1;
          call(e.list[f.index]);
          continue;
        }
        if (b.function == sql::Function::kUser) {
          // A registered function: every argument, left to right, then the
          // call (the application's code: no engine lock is held here).
          if (f.step > 0) f.args.push_back(std::move(ret));
          if (static_cast<std::size_t>(f.step) < n) {
            const ExprId next = e.list[static_cast<std::size_t>(f.step)];
            ++f.step;
            call(next);
            continue;
          }
          if (nondeterministic_ != nullptr && !b.user->keeps_retry) *nondeterministic_ = true;
          Result<Value> v = b.user->impl->call(f.args);
          if (!v.ok()) return v.status();
          finish(std::move(v).value());
          continue;
        }
        // Every argument, left to right.
        if (f.step > 0) {
          Value* slot = f.step == 1 ? &f.a : (f.step == 2 ? &f.b : &f.c);
          *slot = std::move(ret);
        }
        if (static_cast<std::size_t>(f.step) < n) {
          const ExprId next = e.list[static_cast<std::size_t>(f.step)];
          ++f.step;
          call(next);
          continue;
        }
        Result<Value> v = Value::null();
        switch (b.function) {
          case sql::Function::kAbs: v = sql::abs_function(f.a); break;
          case sql::Function::kLength: v = sql::length_function(f.a); break;
          case sql::Function::kLower: v = sql::lower_function(f.a); break;
          case sql::Function::kUpper: v = sql::upper_function(f.a); break;
          case sql::Function::kTypeof: v = sql::typeof_function(f.a); break;
          case sql::Function::kQuote: v = sql::quote_function(f.a); break;
          case sql::Function::kCompileoptionUsed: v = sql::compileoption_used_function(f.a); break;
          case sql::Function::kNullif: v = sql::nullif_function(f.a, f.b, b.comparison.collation); break;
          case sql::Function::kSubstr: v = n == 2 ? sql::substr_function(f.a, f.b) : sql::substr_function(f.a, f.b, f.c); break;
          case sql::Function::kRound: v = n == 1 ? sql::round_function(f.a) : sql::round_function(f.a, f.b); break;
          case sql::Function::kLike: v = n == 2 ? sql::like(f.b, f.a) : sql::like(f.b, f.a, f.c); break;  // like(pattern, string)
          default: return kNotEvaluated;
        }
        if (!v.ok()) return v.status();
        finish(std::move(v).value());
        continue;
      }
      default:
        return kNotEvaluated;
    }
  }
  if (oversized_) return kValueTooBig;
  return ret;
}

}  // namespace exec
}  // namespace sqlio
