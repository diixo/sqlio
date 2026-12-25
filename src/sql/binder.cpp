#include "sql/binder.h"

#include <cstddef>
#include <utility>

namespace sqlio {
namespace sql {
namespace {

constexpr Status kNoSuchTable(StatusCode::kError, "no such table");
constexpr Status kNoSuchColumn(StatusCode::kError, "no such column");
constexpr Status kNoTables(StatusCode::kError, "no tables specified");
constexpr Status kUnknownDatabase(StatusCode::kError, "unknown database");
constexpr Status kTempSchema(StatusCode::kUnsupported, "the temp schema is not supported");
constexpr Status kWrongArguments(StatusCode::kError, "wrong number of arguments to function");
constexpr Status kUnknownFunction(StatusCode::kUnsupported, "the function is not supported");
// M6-8b evaluates aggregates; until then a registered one is refused.
constexpr Status kAggregateFunction(StatusCode::kUnsupported, "aggregate functions are not supported");
constexpr Status kOrderOutOfRange(StatusCode::kError, "ORDER BY term out of range");
constexpr Status kTooManyOrderTerms(StatusCode::kError, "too many terms in ORDER BY clause");
constexpr Status kTooManyResults(StatusCode::kError, "too many columns in result set");
constexpr Status kSchemaReadOnly(StatusCode::kError, "table sqlite_master may not be modified");
constexpr Status kNoColumnNamed(StatusCode::kError, "table has no column of that name");
constexpr Status kValuesForTable(StatusCode::kError, "the number of values differs from the number of columns");
constexpr Status kValuesForList(StatusCode::kError, "the number of values differs from the column list");
constexpr Status kDefault(StatusCode::kUnsupported, "an INSERT leaving out a column with a DEFAULT is not supported");
constexpr Status kCollation(StatusCode::kUnsupported, "collations other than BINARY, NOCASE and RTRIM are not supported");
constexpr Status kHexTooBig(StatusCode::kError, "hex literal too big");

bool is_hex(const std::string& text) { return text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'); }

// codeInteger: a hexadecimal literal of more than 16 significant digits,
// or -0x8000000000000000, is an error when SQLite prepares the statement.
bool hex_too_big(const std::string& text, bool negated) {
  if (!is_hex(text)) return false;
  std::size_t i = 2;
  while (i < text.size() && text[i] == '0') ++i;
  const std::size_t digits = text.size() - i;
  if (digits > 16) return true;
  return negated && digits == 16 && (text[i] == '8') &&
         text.find_first_not_of('0', i + 1) == std::string::npos;
}

char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// sqlite3StrICmp: ASCII letters fold, other bytes compare as they are.
bool same_name(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
  }
  return true;
}

// sqlite3IsRowid.
bool is_rowid_name(std::string_view name) {
  return same_name(name, "rowid") || same_name(name, "oid") || same_name(name, "_rowid_");
}

std::optional<Collation> collation_named(std::string_view name) {
  if (same_name(name, "BINARY")) return Collation::kBinary;
  if (same_name(name, "NOCASE")) return Collation::kNocase;
  if (same_name(name, "RTRIM")) return Collation::kRtrim;
  return std::nullopt;
}

// sqlite3GetInt32 on a literal's text: decimal up to 2147483647, or
// hexadecimal up to 0x7fffffff.
bool int32_literal(const std::string& text, std::int64_t* value) {
  std::size_t i = 0;
  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    i = 2;
    while (i < text.size() && text[i] == '0') ++i;
    std::uint64_t u = 0;
    std::size_t digits = 0;
    for (; i < text.size() && digits < 8; ++i, ++digits) {
      const char c = text[i];
      const int d = c >= '0' && c <= '9' ? c - '0' : (lower_ascii(c) >= 'a' && lower_ascii(c) <= 'f' ? lower_ascii(c) - 'a' + 10 : -1);
      if (d < 0) break;
      u = u * 16 + static_cast<std::uint64_t>(d);
    }
    if (i < text.size() || (u & 0x80000000u) != 0) return false;
    *value = static_cast<std::int64_t>(u);
    return true;
  }
  while (i < text.size() && text[i] == '0') ++i;
  std::int64_t v = 0;
  std::size_t digits = 0;
  for (; i < text.size() && digits < 11; ++i, ++digits) {
    if (text[i] < '0' || text[i] > '9') return false;
    v = v * 10 + (text[i] - '0');
  }
  if (digits > 10 || i < text.size() || v > 2147483647) return false;
  *value = v;
  return true;
}

Function function_named(std::string_view name) {
  if (same_name(name, "abs")) return Function::kAbs;
  if (same_name(name, "coalesce")) return Function::kCoalesce;
  if (same_name(name, "ifnull")) return Function::kIfnull;
  if (same_name(name, "length")) return Function::kLength;
  if (same_name(name, "lower")) return Function::kLower;
  if (same_name(name, "nullif")) return Function::kNullif;
  if (same_name(name, "round")) return Function::kRound;
  if (same_name(name, "substr") || same_name(name, "substring")) return Function::kSubstr;
  if (same_name(name, "typeof")) return Function::kTypeof;
  if (same_name(name, "upper")) return Function::kUpper;
  if (same_name(name, "quote")) return Function::kQuote;
  if (same_name(name, "sqlite_compileoption_used")) return Function::kCompileoptionUsed;
  return Function::kNone;
}

bool takes(Function f, std::size_t n) {
  switch (f) {
    case Function::kCoalesce: return n >= 2;
    case Function::kIfnull: case Function::kNullif: return n == 2;
    case Function::kSubstr: case Function::kLike: return n == 2 || n == 3;
    case Function::kRound: return n == 1 || n == 2;
    default: return n == 1;
  }
}

bool builtin_takes_exactly(Function f, int n) {
  if (f == Function::kNone || f == Function::kCoalesce || f == Function::kLike) return false;
  return n >= 0 && takes(f, static_cast<std::size_t>(n));
}

bool is_comparison(const Expr& e) {
  if (e.kind == ExprKind::kIs || e.kind == ExprKind::kIsNot) return true;
  if (e.kind != ExprKind::kBinary) return false;
  switch (e.op) {
    case Tk::kEq: case Tk::kNe: case Tk::kLt: case Tk::kLe: case Tk::kGt: case Tk::kGe: return true;
    default: return false;
  }
}

// The names an expression may see (SQLite's NameContext).
struct Scope {
  const BindTable* table = nullptr;
  std::string_view qualifier;  // the alias, or the table's name
  bool has_alias = false;
  // Result aliases (NC_UEList): each alias and its result column.
  const std::vector<std::pair<std::string, std::int32_t>>* aliases = nullptr;
};

class Binder {
 public:
  Binder(const Statement& statement, std::string_view sql, const TableLookup& lookup, const BindLimits& limits,
         const FunctionRegistry* functions)
      : st_(statement), sql_(sql), lookup_(lookup), limits_(limits), functions_(functions) {
    out_.kind = statement.kind;
    out_.parameter_count = statement.parameter_count;
    out_.exprs.resize(statement.exprs.size());
  }

  Result<BoundStatement> run() {
    Status status = Status::Ok();
    switch (st_.kind) {
      case StatementKind::kSelect: status = bind_select(st_.select, &out_.select); break;
      case StatementKind::kInsert: status = bind_insert(); break;
      case StatementKind::kUpdate: status = bind_update(); break;
      case StatementKind::kDelete: status = bind_delete(); break;
      default: break;  // nothing to bind
    }
    if (!status.ok()) return status;
    return std::move(out_);
  }

 private:
  const Expr& node(ExprId id) const { return st_.exprs[static_cast<std::size_t>(id)]; }
  BoundExpr& bound(ExprId id) { return out_.exprs[static_cast<std::size_t>(id)]; }
  const BoundExpr& bound(ExprId id) const { return out_.exprs[static_cast<std::size_t>(id)]; }

  // --- Tables ---------------------------------------------------------------------------------

  Result<BindTable> table(const TableName& name) {
    if (!name.schema.empty() && !same_name(name.schema, "main")) {
      return same_name(name.schema, "temp") ? kTempSchema : kUnknownDatabase;
    }
    Result<std::optional<BindTable>> found = lookup_(name.name);
    if (!found.ok()) return found.status();
    if (!found.value()) return kNoSuchTable;
    BindTable t = std::move(*found.value());
    if (!t.unusable.ok()) return t.unusable;
    for (const BindColumn& c : t.columns) {
      if (!collation_named(c.collation)) return kCollation;
    }
    return t;
  }

  // INSERT, UPDATE, DELETE: as sqlite3IsReadOnly, then the caller's refusal.
  static Status writable(const BindTable& t, bool delete_only) {
    if (t.schema_table) return kSchemaReadOnly;
    if (!delete_only && !t.unwritable.ok()) return t.unwritable;
    return Status::Ok();
  }

  static Scope scope_of(const BindTable* t, const TableName& name) {
    Scope s;
    s.table = t;
    s.has_alias = !name.alias.empty();
    s.qualifier = s.has_alias ? std::string_view(name.alias) : std::string_view(t->name);
    return s;
  }

  static std::int32_t column_index(const BindTable& t, std::string_view name) {
    for (std::size_t i = 0; i < t.columns.size(); ++i) {
      if (same_name(t.columns[i].name, name)) return static_cast<std::int32_t>(i);
    }
    return -1;
  }

  // A column or rowid of the scope's table, by name.
  static bool bind_column(const Scope& s, std::string_view name, BoundExpr* b) {
    const std::int32_t j = column_index(*s.table, name);
    if (j >= 0) {
      b->ref = j == s.table->rowid_alias ? Ref::kRowid : Ref::kColumn;
      b->column = j;
      return true;
    }
    if (is_rowid_name(name)) {
      b->ref = Ref::kRowid;
      b->column = s.table->rowid_alias;
      return true;
    }
    return false;
  }

  // Whether `t` in t.col names the scope's table (lookupName's zTab test;
  // the schema table also as sqlite_schema, isValidSchemaTableName).
  static bool names_table(const Scope& s, std::string_view t) {
    if (s.table == nullptr) return false;
    if (same_name(t, s.qualifier)) return true;
    return !s.has_alias && s.table->schema_table && same_name(t, "sqlite_schema");
  }

  // --- Expressions ----------------------------------------------------------------------------

  // Resolves every name under `root` in `scope` and checks functions and
  // collations; then gives each node its types.
  Status bind_expr(ExprId root, const Scope& scope) {
    if (root == kNoExpr) return Status::Ok();
    std::vector<ExprId> nodes;
    std::vector<ExprId> todo{root};
    while (!todo.empty()) {
      const ExprId id = todo.back();
      todo.pop_back();
      nodes.push_back(id);
      const Expr& e = node(id);
      BoundExpr& b = bound(id);
      switch (e.kind) {
        case ExprKind::kId: {
          const Status s = bind_id(id, scope);
          if (!s.ok()) return s;
          continue;  // no children
        }
        case ExprKind::kDot: {
          const Status s = bind_dot(id, scope);
          if (!s.ok()) return s;
          continue;  // its children are the name's parts
        }
        case ExprKind::kFunction: {
          const std::size_t n = e.star ? 0 : e.list.size();
          // The connection's functions first, a registered argument count
          // before -1, then the built-in ones (sqlite3FindFunction).
          if (functions_ != nullptr) {
            std::shared_ptr<const FunctionDef> def = functions_->find(e.text, static_cast<int>(n));
            if (def != nullptr) {
              if (def->impl == nullptr) return kUnknownFunction;  // removed: it hides the built-in too
              if (def->aggregate) return kAggregateFunction;
              b.function = Function::kUser;
              b.user = std::move(def);
              break;
            }
          }
          b.function = function_named(e.text);
          if (b.function == Function::kNone) {
            return functions_ != nullptr && functions_->has_name(e.text) ? kWrongArguments : kUnknownFunction;
          }
          if (!takes(b.function, n)) return kWrongArguments;
          break;
        }
        case ExprKind::kLike:
          b.function = Function::kLike;
          if (!takes(b.function, e.list.size())) return kWrongArguments;
          break;
        case ExprKind::kCollate:
          if (!collation_named(e.text)) return kCollation;
          break;
        case ExprKind::kInteger:
          if (hex_too_big(e.text, false)) return kHexTooBig;
          break;
        case ExprKind::kUnary:
          if (e.op == Tk::kMinus && node(e.left).kind == ExprKind::kInteger && hex_too_big(node(e.left).text, true)) {
            return kHexTooBig;
          }
          break;
        default:
          break;
      }
      for (auto it = e.list.rbegin(); it != e.list.rend(); ++it) {
        if (*it != kNoExpr) todo.push_back(*it);
      }
      if (e.right != kNoExpr) todo.push_back(e.right);
      if (e.left != kNoExpr) todo.push_back(e.left);
    }
    for (const ExprId id : nodes) {
      const Status s = type(id);
      if (!s.ok()) return s;
    }
    return Status::Ok();
  }

  Status bind_id(ExprId id, const Scope& scope) {
    const Expr& e = node(id);
    BoundExpr& b = bound(id);
    // A TRUE or FALSE the parser's constant test already made a boolean
    // (exprNodeIsConstant, as SQLite's does): no longer a name to look up.
    if (e.true_false) {
      b.ref = same_name(e.text, "true") ? Ref::kTrue : Ref::kFalse;
      return Status::Ok();
    }
    if (scope.table != nullptr && bind_column(scope, e.text, &b)) return Status::Ok();
    if (scope.aliases != nullptr) {
      for (const auto& alias : *scope.aliases) {
        if (same_name(alias.first, e.text)) {
          b.ref = Ref::kAlias;
          b.result = alias.second;
          return Status::Ok();
        }
      }
    }
    if (!e.quoted && same_name(e.text, "true")) {
      b.ref = Ref::kTrue;
      return Status::Ok();
    }
    if (!e.quoted && same_name(e.text, "false")) {
      b.ref = Ref::kFalse;
      return Status::Ok();
    }
    return kNoSuchColumn;
  }

  // t.col, or db.t.col with db main.
  Status bind_dot(ExprId id, const Scope& scope) {
    const Expr& e = node(id);
    const Expr& left = node(e.left);
    const Expr& right = node(e.right);
    std::string_view table_name;
    std::string_view column;
    if (right.kind == ExprKind::kDot) {
      if (!same_name(left.text, "main")) return kNoSuchColumn;
      table_name = node(right.left).text;
      column = node(right.right).text;
    } else {
      table_name = left.text;
      column = right.text;
    }
    if (!names_table(scope, table_name) || !bind_column(scope, column, &bound(id))) return kNoSuchColumn;
    return Status::Ok();
  }

  // The node an alias stands for (resolveAlias puts a copy there).
  ExprId target(ExprId id) const {
    const BoundExpr& b = bound(id);
    if (b.ref == Ref::kAlias) return out_select_results_->at(static_cast<std::size_t>(b.result)).expr;
    return id;
  }

  // EP_Collate as the node has it once aliases are replaced.
  bool collate_flag(ExprId id) const { return node(target(id)).has_collate; }

  // sqlite3ExprAffinity.
  Affinity affinity(ExprId id) const {
    for (;;) {
      id = target(id);
      const Expr& e = node(id);
      const BoundExpr& b = bound(id);
      if (b.ref == Ref::kColumn) return table_of_->columns[static_cast<std::size_t>(b.column)].affinity;
      if (b.ref == Ref::kRowid) return Affinity::kInteger;
      if (e.kind == ExprKind::kCast) return affinity_of_type(e.text);
      if (e.kind == ExprKind::kCollate) {
        id = e.left;
        continue;
      }
      return Affinity::kNone;
    }
  }

  // sqlite3ExprCollSeq (names already checked).
  std::optional<Collation> collation(ExprId id) const {
    while (id != kNoExpr) {
      id = target(id);
      const Expr& e = node(id);
      const BoundExpr& b = bound(id);
      if (b.ref == Ref::kColumn) {
        return collation_named(table_of_->columns[static_cast<std::size_t>(b.column)].collation);
      }
      if (b.ref == Ref::kRowid) return std::nullopt;
      if (e.kind == ExprKind::kCast || (e.kind == ExprKind::kUnary && e.op == Tk::kPlus)) {
        id = e.left;
        continue;
      }
      if (e.kind == ExprKind::kCollate) return collation_named(e.text);
      if (!e.has_collate) return std::nullopt;
      if (e.left != kNoExpr && collate_flag(e.left)) {
        id = e.left;
        continue;
      }
      ExprId next = e.right;
      for (const ExprId item : e.list) {
        if (item != kNoExpr && collate_flag(item)) {
          next = item;
          break;
        }
      }
      id = next;
    }
    return std::nullopt;
  }

  // binaryCompareP5 and sqlite3BinaryCompareCollSeq.
  Comparison compare(ExprId left, ExprId right) const {
    Comparison c;
    c.affinity = comparison_affinity(affinity(left), affinity(right));
    std::optional<Collation> coll;
    if (collate_flag(left)) {
      coll = collation(left);
    } else if (collate_flag(right)) {
      coll = collation(right);
    } else {
      coll = collation(left);
      if (!coll) coll = collation(right);
    }
    c.collation = coll.value_or(Collation::kBinary);
    return c;
  }

  // Whether the right operand of IS, under COLLATE, is a name that became
  // TRUE or FALSE (also through an alias whose expression is one).
  bool truth_operand(ExprId right, bool* value) const {
    while (node(right).kind == ExprKind::kCollate) right = node(right).left;
    if (node(right).kind != ExprKind::kId) return false;
    const ExprId t = target(right);
    if (node(t).kind != ExprKind::kId) return false;
    const Ref ref = bound(t).ref;
    if (ref != Ref::kTrue && ref != Ref::kFalse) return false;
    *value = ref == Ref::kTrue;
    return true;
  }

  Status type(ExprId id) {
    const Expr& e = node(id);
    BoundExpr& b = bound(id);
    b.affinity = affinity(id);
    b.collation = collation(id);
    if ((e.kind == ExprKind::kIs || e.kind == ExprKind::kIsNot) && truth_operand(e.right, &b.truth_value)) {
      b.truth = true;  // resolveExprStep's TK_TRUTH
    } else if (is_comparison(e)) {
      b.comparison = compare(e.left, e.right);
    } else if (e.kind == ExprKind::kBetween) {
      for (const ExprId bound_value : e.list) b.elements.push_back(compare(e.left, bound_value));
    } else if (e.kind == ExprKind::kIn) {
      // sqlite3ExprCodeIN: the left operand's affinity, or BLOB
      // (exprINAffinity), and its collation; the elements' own do not count.
      const Affinity left = affinity(e.left);
      b.comparison.affinity = left == Affinity::kNone ? Affinity::kBlob : left;
      b.comparison.collation = collation(e.left).value_or(Collation::kBinary);
    } else if (e.kind == ExprKind::kCase && e.left != kNoExpr) {
      for (std::size_t i = 0; i + 1 < e.list.size(); i += 2) b.elements.push_back(compare(e.left, e.list[i]));
    } else if (e.kind == ExprKind::kFunction && b.function == Function::kNullif) {
      for (const ExprId arg : e.list) {
        const std::optional<Collation> c = collation(arg);
        if (c) {
          b.comparison.collation = *c;
          break;
        }
      }
    }
    return Status::Ok();
  }

  // --- SELECT ---------------------------------------------------------------------------------

  Status bind_select(const Select& s, BoundSelect* out) {
    if (s.has_from) {
      Result<BindTable> t = table(s.from);
      if (!t.ok()) return t.status();
      out->table = std::move(t).value();
    }
    const BindTable* t = out->table ? &*out->table : nullptr;
    table_of_ = t;
    out_select_results_ = &out->results;
    Scope scope;
    if (t != nullptr) scope = scope_of(t, s.from);

    // sqlite3SelectExpand: the stars, and the aliases.
    aliases_.clear();
    for (const ResultColumn& c : s.columns) {
      if (c.kind == ResultColumn::Kind::kExpr) {
        if (c.has_alias) aliases_.emplace_back(c.alias, static_cast<std::int32_t>(out->results.size()));
        ResultItem item;
        item.expr = c.expr;
        out->results.push_back(std::move(item));
        continue;
      }
      if (c.kind == ResultColumn::Kind::kTableStar) {
        // selectExpander: the alias, or the table's own name.
        if (t == nullptr || !same_name(c.alias, scope.qualifier)) return kNoSuchTable;
      } else if (t == nullptr) {
        return kNoTables;
      }
      for (std::size_t j = 0; j < t->columns.size(); ++j) {
        ResultItem item;
        item.column = static_cast<std::int32_t>(j);
        item.name = t->columns[j].name;
        out->results.push_back(std::move(item));
      }
    }
    if (out->results.size() > static_cast<std::size_t>(limits_.max_columns)) return kTooManyResults;

    // resolveSelectStep: LIMIT and OFFSET see no names, the result no
    // aliases, WHERE and ORDER BY both.
    Status status = bind_expr(s.limit, Scope{});
    if (status.ok()) status = bind_expr(s.offset, Scope{});
    for (std::size_t i = 0; status.ok() && i < out->results.size(); ++i) {
      if (out->results[i].expr != kNoExpr) status = bind_expr(out->results[i].expr, scope);
    }
    if (!status.ok()) return status;
    out->limit = s.limit;
    out->offset = s.offset;
    std::size_t k = 0;
    for (const ResultColumn& c : s.columns) {
      if (c.kind != ResultColumn::Kind::kExpr) {
        k += t->columns.size();  // a star had a table, or failed above
        continue;
      }
      out->results[k++].name = result_name(c);
    }
    Scope with_aliases = scope;
    with_aliases.aliases = &aliases_;
    status = bind_expr(s.where, with_aliases);
    if (!status.ok()) return status;
    out->where = s.where;
    for (std::size_t i = 0; i < s.order_by.size(); ++i) {
      OrderItem item;
      status = bind_order_term(s.order_by[i], *out, with_aliases, &item);
      if (!status.ok()) return status;
      out->order_by.push_back(item);
    }
    if (s.order_by.size() > static_cast<std::size_t>(limits_.max_columns)) return kTooManyOrderTerms;
    return Status::Ok();
  }

  // generateColumnNames: the alias; for a column, its declared name (the
  // INTEGER PRIMARY KEY's for the rowid, else "rowid"); otherwise the
  // expression's text.
  std::string result_name(const ResultColumn& c) const {
    if (c.has_alias) return c.alias;
    const BoundExpr& b = bound(c.expr);
    if (b.ref == Ref::kColumn) return table_of_->columns[static_cast<std::size_t>(b.column)].name;
    if (b.ref == Ref::kRowid) {
      return table_of_->rowid_alias >= 0 ? table_of_->columns[static_cast<std::size_t>(table_of_->rowid_alias)].name
                                         : std::string("rowid");
    }
    return std::string(sql_.substr(c.span.offset, c.span.length));  // the parser's span is SQLite's name
  }

  // resolveOrderGroupBy for one term.
  Status bind_order_term(const OrderingTerm& term, const BoundSelect& select, const Scope& scope, OrderItem* item) {
    item->order = term.order;
    item->nulls = term.nulls;
    ExprId inner = term.expr;  // sqlite3ExprSkipCollateAndLikely
    while (node(inner).kind == ExprKind::kCollate) inner = node(inner).left;
    std::int32_t result = -1;
    const Expr& e = node(inner);
    if (e.kind == ExprKind::kId) {
      for (const auto& alias : aliases_) {
        if (same_name(alias.first, e.text)) {
          result = alias.second;
          break;
        }
      }
    }
    std::int64_t number = 0;
    if (result < 0 && order_number(inner, &number)) {
      if (number < 1 || number > 0xffff || number > static_cast<std::int64_t>(select.results.size())) {
        return kOrderOutOfRange;
      }
      result = static_cast<std::int32_t>(number - 1);
    }
    if (result >= 0) {
      item->result = result;
      // resolveAlias: the term's COLLATE, if it has one, on the result's
      // expression; else that expression's collation (sqlite3ExprNNCollSeq).
      const Expr& top = node(term.expr);
      if (top.kind == ExprKind::kCollate) {
        const std::optional<Collation> c = collation_named(top.text);
        if (!c) return kCollation;
        item->collation = *c;
        return Status::Ok();
      }
      const ResultItem& r = select.results[static_cast<std::size_t>(result)];
      if (r.expr != kNoExpr) {
        item->collation = collation(r.expr).value_or(Collation::kBinary);
      } else if (r.column != table_of_->rowid_alias) {
        item->collation = *collation_named(table_of_->columns[static_cast<std::size_t>(r.column)].collation);
      }
      return Status::Ok();
    }
    const Status status = bind_expr(term.expr, scope);
    if (!status.ok()) return status;
    item->expr = term.expr;
    item->collation = collation(term.expr).value_or(Collation::kBinary);
    return Status::Ok();
  }

  // sqlite3ExprIsInteger as resolveOrderGroupBy calls it: an integer
  // literal of 32 bits under unary + and -, not a folded constant.
  bool order_number(ExprId id, std::int64_t* value) const {
    std::int64_t sign = 1;
    for (;;) {
      const Expr& e = node(id);
      if (e.kind == ExprKind::kUnary && (e.op == Tk::kPlus || e.op == Tk::kMinus)) {
        if (e.op == Tk::kMinus) sign = -sign;
        id = e.left;
        continue;
      }
      if (e.kind != ExprKind::kInteger || e.folded) return false;
      std::int64_t v = 0;
      if (!int32_literal(e.text, &v)) return false;
      *value = v * sign;
      return true;
    }
  }

  // --- INSERT, UPDATE, DELETE -----------------------------------------------------------------

  Status bind_insert() {
    const Insert& ins = st_.insert;
    BoundInsert& out = out_.insert;
    Result<BindTable> t = table(ins.table);
    if (!t.ok()) return t.status();
    out.table = std::move(t).value();
    Status status = writable(out.table, false);
    if (!status.ok()) return status;
    const std::size_t columns = out.table.columns.size();
    // sqlite3Insert's IDLIST: an ordinary column takes its first place, the
    // rowid its last.
    std::vector<std::int32_t> place(columns, -1);
    std::int32_t rowid_place = -1;
    for (std::size_t i = 0; i < ins.columns.size(); ++i) {
      const std::int32_t j = column_index(out.table, ins.columns[i]);
      if (j >= 0) {
        if (place[static_cast<std::size_t>(j)] < 0) place[static_cast<std::size_t>(j)] = static_cast<std::int32_t>(i);
        if (j == out.table.rowid_alias) rowid_place = static_cast<std::int32_t>(i);
      } else if (is_rowid_name(ins.columns[i])) {
        rowid_place = static_cast<std::int32_t>(i);
      } else {
        return kNoColumnNamed;
      }
    }
    std::size_t values = 0;
    switch (ins.source) {
      case Insert::Source::kValues:
        for (const std::vector<ExprId>& row : ins.rows) {
          for (const ExprId value : row) {
            status = bind_expr(value, Scope{});
            if (!status.ok()) return status;
          }
        }
        values = ins.rows.empty() ? 0 : ins.rows.front().size();
        break;
      case Insert::Source::kSelect:
        status = bind_select(ins.select, &out.select);
        if (!status.ok()) return status;
        values = out.select.results.size();
        break;
      case Insert::Source::kDefaultValues:
        break;
    }
    if (!ins.has_columns && values > 0) {
      if (values != columns) return kValuesForTable;
      for (std::size_t j = 0; j < columns; ++j) place[j] = static_cast<std::int32_t>(j);
      rowid_place = out.table.rowid_alias;
    }
    if (ins.has_columns && values != ins.columns.size()) return kValuesForList;
    for (std::size_t j = 0; j < columns; ++j) {
      if (place[j] < 0 && out.table.columns[j].has_default) {
        if (static_cast<std::int32_t>(j) != out.table.rowid_alias || rowid_place < 0) return kDefault;
      }
    }
    out.column_values = std::move(place);
    out.rowid_value = rowid_place;
    return Status::Ok();
  }

  Status bind_update() {
    const Update& up = st_.update;
    BoundUpdate& out = out_.update;
    Result<BindTable> t = table(up.table);
    if (!t.ok()) return t.status();
    out.table = std::move(t).value();
    Status status = writable(out.table, false);
    if (!status.ok()) return status;
    table_of_ = &out.table;
    const Scope scope = scope_of(&out.table, up.table);
    out.column_values.assign(out.table.columns.size(), kNoExpr);
    for (const Assignment& a : up.assignments) {
      status = bind_expr(a.value, scope);
      if (!status.ok()) return status;
      const std::int32_t j = column_index(out.table, a.column);
      if (j >= 0 && j != out.table.rowid_alias) {
        out.column_values[static_cast<std::size_t>(j)] = a.value;
      } else if (j >= 0 || is_rowid_name(a.column)) {
        out.rowid_value = a.value;
      } else {
        return kNoSuchColumn;
      }
    }
    status = bind_expr(up.where, scope);
    if (!status.ok()) return status;
    out.where = up.where;
    return Status::Ok();
  }

  Status bind_delete() {
    const Delete& del = st_.del;
    BoundDelete& out = out_.del;
    Result<BindTable> t = table(del.table);
    if (!t.ok()) return t.status();
    out.table = std::move(t).value();
    Status status = writable(out.table, true);
    if (!status.ok()) return status;
    table_of_ = &out.table;
    status = bind_expr(del.where, scope_of(&out.table, del.table));
    if (!status.ok()) return status;
    out.where = del.where;
    return Status::Ok();
  }

  const Statement& st_;
  std::string_view sql_;
  const TableLookup& lookup_;
  BindLimits limits_;
  const FunctionRegistry* functions_;
  BoundStatement out_;
  const BindTable* table_of_ = nullptr;  // the table names resolve to
  const std::vector<ResultItem>* out_select_results_ = nullptr;
  std::vector<std::pair<std::string, std::int32_t>> aliases_;
};

}  // namespace

bool is_builtin_function(std::string_view name, int arguments) {
  return builtin_takes_exactly(function_named(name), arguments);
}

Result<BoundStatement> bind_statement(const Statement& statement, std::string_view sql, const TableLookup& lookup,
                                      const BindLimits& limits, const FunctionRegistry* functions) {
  Binder binder(statement, sql, lookup, limits, functions);
  return binder.run();
}

}  // namespace sql
}  // namespace sqlio
