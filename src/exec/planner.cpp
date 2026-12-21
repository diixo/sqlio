#include "exec/planner.h"

#include "sql/value.h"

#include <cmath>
#include <vector>

namespace sqlite_mt {
namespace exec {
namespace {

using sql::Expr;
using sql::ExprId;
using sql::ExprKind;
using sql::Tk;

constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr double kTwo63 = 9223372036854775808.0;

class Planner {
 public:
  Planner(const sql::Statement& st, const sql::BoundStatement& b, const std::vector<sql::ResultItem>* results,
          Evaluator& evaluator)
      : st_(st), b_(b), results_(results), evaluator_(evaluator) {}

  Result<Access> run(ExprId where) {
    Access access;
    if (where == sql::kNoExpr) return access;
    // The terms joined by AND, left to right.
    std::vector<ExprId> terms;
    std::vector<ExprId> todo{where};
    while (!todo.empty()) {
      const ExprId id = todo.back();
      todo.pop_back();
      const Expr& e = node(id);
      if (e.kind == ExprKind::kBinary && e.op == Tk::kAnd) {
        todo.push_back(e.right);
        todo.push_back(e.left);
        continue;
      }
      terms.push_back(id);
    }
    // Constant terms, once, before the loop (whereCodeConstantTerms).
    for (const ExprId id : terms) {
      if (!is_constant(id)) continue;
      Result<bool> holds = evaluator_.test(id, nullptr);
      if (!holds.ok()) return holds.status();
      if (!holds.value()) {
        access.empty = true;
        return access;
      }
    }
    // Every rowid bound is evaluated before the first row (SQLite raises a
    // bound's error even when its seek finds no row), BETWEEN's two
    // virtual terms after all the others (exprAnalyze appends them).
    std::vector<Bound> chosen;
    std::vector<Bound> between;
    for (const ExprId id : terms) {
      std::vector<Bound> plain;
      collect(id, &plain, &plain, &plain, &between, &between);
      chosen.insert(chosen.end(), plain.begin(), plain.end());
    }
    chosen.insert(chosen.end(), between.begin(), between.end());
    for (const Bound& bound : chosen) {
      Result<Value> v = evaluator_.evaluate(bound.value, nullptr);
      if (!v.ok()) return v.status();
      if (!access.empty) narrow(bound.op, std::move(v).value(), &access);
    }
    return access;
  }

 private:
  const Expr& node(ExprId id) const { return st_.exprs[static_cast<std::size_t>(id)]; }
  const sql::BoundExpr& bound(ExprId id) const { return b_.exprs[static_cast<std::size_t>(id)]; }

  bool is_rowid(ExprId id) const { return bound(id).ref == sql::Ref::kRowid; }

  // No column of the row: a constant or a parameter (sqlite3ExprIsConstant).
  bool is_constant(ExprId root) const {
    std::vector<ExprId> todo{root};
    while (!todo.empty()) {
      const ExprId id = todo.back();
      todo.pop_back();
      const sql::BoundExpr& b = bound(id);
      if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return false;
      if (b.ref == sql::Ref::kAlias) {
        if (results_ == nullptr) return false;
        todo.push_back((*results_)[static_cast<std::size_t>(b.result)].expr);
        continue;
      }
      const Expr& e = node(id);
      if (e.kind == ExprKind::kDot) return false;
      for (const ExprId item : e.list) todo.push_back(item);
      if (e.left != sql::kNoExpr) todo.push_back(e.left);
      if (e.right != sql::kNoExpr) todo.push_back(e.right);
    }
    return true;
  }

  // `rowid op value` narrows the range.
  static void narrow(Tk op, Value v, Access* a) {
    v = sql::apply_column_affinity(std::move(v), sql::Affinity::kNumeric);
    std::int64_t low = kMin;
    std::int64_t high = kMax;
    switch (v.type) {
      case Value::Type::kNull:
        a->empty = true;  // the comparison is never true
        return;
      case Value::Type::kInteger: {
        const std::int64_t n = v.integer;
        switch (op) {
          case Tk::kEq: low = high = n; break;
          case Tk::kLt: if (n == kMin) { a->empty = true; return; } high = n - 1; break;
          case Tk::kLe: high = n; break;
          case Tk::kGt: if (n == kMax) { a->empty = true; return; } low = n + 1; break;
          case Tk::kGe: low = n; break;
          default: return;
        }
        break;
      }
      case Value::Type::kReal: {
        const double r = v.real;
        if (std::isnan(r)) return;  // no narrowing
        // The integers on r's side: floor and ceiling, clamped to 64 bits.
        const auto clamp = [](double x, bool* below, bool* above) {
          *below = x < -kTwo63;
          *above = x >= kTwo63;
          return *below ? kMin : (*above ? kMax : static_cast<std::int64_t>(x));
        };
        bool below = false;
        bool above = false;
        switch (op) {
          case Tk::kEq: {
            if (std::floor(r) != r) { a->empty = true; return; }
            const std::int64_t n = clamp(r, &below, &above);
            if (below || above) { a->empty = true; return; }
            low = high = n;
            break;
          }
          case Tk::kLt: {  // rowid < r: rowid <= ceil(r) - 1
            const std::int64_t n = clamp(std::ceil(r), &below, &above);
            if (below) { a->empty = true; return; }
            if (above) return;
            if (n == kMin) { a->empty = true; return; }
            high = n - 1;
            break;
          }
          case Tk::kLe: {
            const std::int64_t n = clamp(std::floor(r), &below, &above);
            if (below) { a->empty = true; return; }
            if (above) return;
            high = n;
            break;
          }
          case Tk::kGt: {  // rowid > r: rowid >= floor(r) + 1
            const std::int64_t n = clamp(std::floor(r), &below, &above);
            if (above) { a->empty = true; return; }
            if (below) return;
            if (n == kMax) { a->empty = true; return; }
            low = n + 1;
            break;
          }
          case Tk::kGe: {
            const std::int64_t n = clamp(std::ceil(r), &below, &above);
            if (above) { a->empty = true; return; }
            if (below) return;
            low = n;
            break;
          }
          default: return;
        }
        break;
      }
      default:  // TEXT or BLOB: above every integer
        if (op == Tk::kEq || op == Tk::kGt || op == Tk::kGe) a->empty = true;
        return;
    }
    if (low > a->low) a->low = low;
    if (high < a->high) a->high = high;
    if (a->low > a->high) a->empty = true;
  }

  static Tk mirrored(Tk op) {
    switch (op) {
      case Tk::kLt: return Tk::kGt;
      case Tk::kLe: return Tk::kGe;
      case Tk::kGt: return Tk::kLt;
      case Tk::kGe: return Tk::kLe;
      default: return op;
    }
  }

  struct Bound {
    Tk op;          // rowid op value
    ExprId value;
  };

  // The rowid bounds term `id` gives.
  void collect(ExprId id, std::vector<Bound>* eq, std::vector<Bound>* lower, std::vector<Bound>* upper,
               std::vector<Bound>* between_lower, std::vector<Bound>* between_upper) const {
    const Expr& e = node(id);
    if (e.kind == ExprKind::kBinary &&
        (e.op == Tk::kEq || e.op == Tk::kLt || e.op == Tk::kLe || e.op == Tk::kGt || e.op == Tk::kGe)) {
      Bound b{e.op, sql::kNoExpr};
      if (is_rowid(e.left) && is_constant(e.right)) {
        b.value = e.right;
      } else if (is_rowid(e.right) && is_constant(e.left)) {
        b.value = e.left;
        b.op = mirrored(e.op);
      } else {
        return;
      }
      if (b.op == Tk::kEq) {
        eq->push_back(b);
      } else if (b.op == Tk::kGt || b.op == Tk::kGe) {
        lower->push_back(b);
      } else {
        upper->push_back(b);
      }
      return;
    }
    if (e.kind == ExprKind::kBetween && is_rowid(e.left)) {
      if (is_constant(e.list[0])) between_lower->push_back(Bound{Tk::kGe, e.list[0]});
      if (is_constant(e.list[1])) between_upper->push_back(Bound{Tk::kLe, e.list[1]});
    }
  }

  const sql::Statement& st_;
  const sql::BoundStatement& b_;
  const std::vector<sql::ResultItem>* results_;
  Evaluator& evaluator_;
};

}  // namespace

Result<Access> plan_access(const sql::Statement& statement, const sql::BoundStatement& bound,
                           const std::vector<sql::ResultItem>* results, sql::ExprId where, Evaluator& evaluator) {
  return Planner(statement, bound, results, evaluator).run(where);
}

}  // namespace exec
}  // namespace sqlite_mt
