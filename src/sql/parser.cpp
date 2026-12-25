#include "sql/parser.h"

#include "sql/number.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

namespace sqlio {
namespace sql {
namespace {

// Binding precedences of parse.y (%left, %right): a larger number binds
// tighter. An operator continues an expression while its precedence is
// above the precedence of the rule waiting for that expression.
constexpr int kPrecOr = 1;
constexpr int kPrecAnd = 2;
constexpr int kPrecNot = 3;       // NOT, and the lookahead NOT of NOT NULL/LIKE/BETWEEN/IN
constexpr int kPrecEquality = 4;  // IS MATCH LIKE_KW BETWEEN IN ISNULL NOTNULL NE EQ
constexpr int kPrecCompare = 5;   // GT LE LT GE
constexpr int kPrecBit = 7;       // BITAND BITOR LSHIFT RSHIFT
constexpr int kPrecAdd = 8;       // PLUS MINUS
constexpr int kPrecMul = 9;       // STAR SLASH REM
constexpr int kPrecConcat = 10;   // CONCAT PTR
constexpr int kPrecCollate = 11;  // COLLATE (prefix + - ~ bind at 12, above everything)

bool is_space_char(unsigned char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

// The M4 functions (spec §4); any other name is UNSUPPORTED. SQLite marks
// all of them SQLITE_FUNC_CONSTANT, which its constant test asks for.
bool is_m4_function(const std::string& lower) {
  static const char* const kNames[] = {"abs",     "length", "lower",  "upper",     "coalesce",
                                       "ifnull",  "nullif", "typeof", "substr",    "substring",
                                       "round",   "quote",  "sqlite_compileoption_used", "like"};
  for (const char* name : kNames) {
    if (lower == name) return true;
  }
  return false;
}

// Argument counts SQLite registers for each (sqlite3FindFunction matches
// them in the constant test; coalesce, registered with -4, takes 2 or more).
bool m4_function_takes(const std::string& lower, std::size_t n) {
  if (lower == "coalesce") return n >= 2;
  if (lower == "ifnull" || lower == "nullif") return n == 2;
  if (lower == "substr" || lower == "substring" || lower == "like") return n == 2 || n == 3;
  if (lower == "round") return n == 1 || n == 2;
  return n == 1;
}

bool is_quote(char c) { return c == '"' || c == '\'' || c == '`' || c == '['; }

std::string ascii_lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// sqlite3Dequote: a token that starts with ', ", ` or [ loses its quotes,
// with a doubled quote inside standing for one.
std::string dequote(std::string_view token) {
  if (token.empty()) return std::string();
  char quote = token[0];
  if (quote != '\'' && quote != '"' && quote != '`' && quote != '[') return std::string(token);
  if (quote == '[') quote = ']';
  std::string out;
  for (std::size_t i = 1; i < token.size(); ++i) {
    if (token[i] == quote) {
      if (i + 1 < token.size() && token[i + 1] == quote) {
        out += quote;
        ++i;
      } else {
        break;
      }
    } else {
      out += token[i];
    }
  }
  return out;
}

// sqlite3GetInt32 on a literal's text: the value if it fits 32 bits.
bool get_int32(const std::string& z, std::int32_t* value) {
  std::size_t i = 0;
  if (z.size() >= 3 && z[0] == '0' && (z[1] == 'x' || z[1] == 'X')) {
    i = 2;
    while (i < z.size() && z[i] == '0') ++i;
    std::uint32_t u = 0;
    std::size_t k = 0;
    const auto xdigit = [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    for (; k < 8 && i + k < z.size() && xdigit(z[i + k]); ++k) {
      const char c = z[i + k];
      u = u * 16 + static_cast<std::uint32_t>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    if ((u & 0x80000000u) == 0 && !(i + k < z.size() && xdigit(z[i + k]))) {
      *value = static_cast<std::int32_t>(u);
      return true;
    }
    return false;
  }
  if (z.empty() || z[0] < '0' || z[0] > '9') return false;
  while (i < z.size() && z[i] == '0') ++i;
  std::int64_t v = 0;
  std::size_t k = 0;
  for (; k < 11 && i + k < z.size() && z[i + k] >= '0' && z[i + k] <= '9'; ++k) v = v * 10 + (z[i + k] - '0');
  if (k > 10 || v > 2147483647) return false;
  *value = static_cast<std::int32_t>(v);
  return true;
}

struct Token {
  Tk type = Tk::kIllegal;
  std::uint32_t offset = 0;
  std::uint32_t length = 0;
  bool end = false;  // the end of the text (SQLite feeds a SEMI there)
};

class Parser {
 public:
  Parser(std::string_view sql, const ParseLimits& limits, ParseMode mode, const FunctionRegistry* functions)
      : text_(sql.substr(0, sql.find('\0'))), limits_(limits), mode_(mode), functions_(functions) {
    z_ = reinterpret_cast<const unsigned char*>(text_.c_str());
    // The limits stay within what the parser can count: offsets are 32-bit
    // and the nesting guarantee of parser.h holds up to kMaxNesting.
    limits_.max_sql_length = std::min<std::uint64_t>(limits_.max_sql_length, kMaxSqlLength);
    limits_.max_nesting = std::min(limits_.max_nesting, kMaxNesting);
    budget_ = static_cast<std::int64_t>(limits_.max_sql_length);
  }

  ParseResult run() {
    ParseResult result;
    st_ = &result.statement;
    advance();
    while (!failed_ && tok_.type == Tk::kSemi && !tok_.end) {
      advance();
    }
    if (!failed_ && tok_.end) {
      result.tail = tok_.offset;
      return result;
    }
    if (!failed_) parse_command();
    if (!failed_) {
      if (tok_.type == Tk::kSemi) {
        result.tail = tok_.end ? tok_.offset : tok_.offset + 1;
        result.has_statement = true;
        st_->parameter_count = nvar_;
        return result;
      }
      syntax_error();
    }
    ParseResult failure;
    failure.status = status_;
    failure.error_offset = error_offset_;
    return failure;
  }

 private:
  // --- Errors -------------------------------------------------------------------------

  template <std::size_t N>
  void fail(StatusCode code, const char (&message)[N], std::size_t offset,
            StatusDetail detail = StatusDetail::kNone) {
    if (failed_) return;
    failed_ = true;
    status_ = Status(code, detail, message);
    error_offset_ = offset;
  }
  // SQLite's %syntax_error: at the end of the text, "incomplete input".
  void syntax_error() {
    if (tok_.end) {
      fail(StatusCode::kError, "incomplete input", tok_.offset);
    } else {
      fail(StatusCode::kError, "syntax error", tok_.offset);
    }
  }
  template <std::size_t N>
  void unsupported(const char (&message)[N]) {
    fail(StatusCode::kUnsupported, message, tok_.offset);
  }

  // --- Tokens -------------------------------------------------------------------------

  // The next token for the parser, as sqlite3RunParser feeds them: spaces
  // and comments skipped, every byte counted against the length limit,
  // illegal tokens refused, WINDOW, OVER and FILTER decided by what follows.
  void advance() {
    if (failed_) return;
    prev_end_ = tok_.offset + tok_.length;
    last_ = tok_.type;
    for (;;) {
      Tk type = Tk::kIllegal;
      const std::size_t n = get_token(z_ + scan_, &type);
      if (n == 0) {
        tok_ = Token{Tk::kSemi, static_cast<std::uint32_t>(scan_), 0, true};
        return;
      }
      budget_ -= static_cast<std::int64_t>(n);
      const auto offset = static_cast<std::uint32_t>(scan_);
      if (budget_ < 0) {
        fail(StatusCode::kLimitExceeded, "SQL statement too long", offset, StatusDetail::kTooBig);
        return;
      }
      scan_ += n;
      if (type == Tk::kSpace || type == Tk::kComment) continue;
      if (type == Tk::kIllegal) {
        tok_ = Token{type, offset, static_cast<std::uint32_t>(n), false};
        fail(StatusCode::kError, "unrecognized token", offset);
        return;
      }
      if (type == Tk::kWindow) {
        type = analyze_window();
      } else if (type == Tk::kOver) {
        type = analyze_over();
      } else if (type == Tk::kFilter) {
        type = analyze_filter();
      }
      tok_ = Token{type, offset, static_cast<std::uint32_t>(n), false};
      return;
    }
  }

  // getToken of tokenize.c: the next token after `*pos`, with names,
  // strings, join keywords, WINDOW, OVER and keywords that may be names
  // all reported as kId. kSpace at the end.
  Tk analysis_token(std::size_t* pos) const {
    for (;;) {
      Tk type = Tk::kIllegal;
      const std::size_t n = get_token(z_ + *pos, &type);
      if (n == 0) return Tk::kSpace;
      *pos += n;
      if (type == Tk::kSpace || type == Tk::kComment) continue;
      if (type == Tk::kId || type == Tk::kString || type == Tk::kJoinKw || type == Tk::kWindow ||
          type == Tk::kOver || falls_back_to_id(type)) {
        return Tk::kId;
      }
      return type;
    }
  }
  Tk analyze_window() const {
    std::size_t pos = scan_;
    if (analysis_token(&pos) != Tk::kId) return Tk::kId;
    if (analysis_token(&pos) != Tk::kAs) return Tk::kId;
    return Tk::kWindow;
  }
  Tk analyze_over() const {
    if (last_ == Tk::kRp) {
      std::size_t pos = scan_;
      const Tk t = analysis_token(&pos);
      if (t == Tk::kLp || t == Tk::kId) return Tk::kOver;
    }
    return Tk::kId;
  }
  Tk analyze_filter() const {
    std::size_t pos = scan_;
    if (last_ == Tk::kRp && analysis_token(&pos) == Tk::kLp) return Tk::kFilter;
    return Tk::kId;
  }

  // The type of the k-th token after the current one (k >= 1), without
  // consuming or checking anything; kSpace at the end.
  Tk peek(int k) const {
    std::size_t pos = scan_;
    Tk type = Tk::kSpace;
    while (k > 0) {
      const std::size_t n = get_token(z_ + pos, &type);
      if (n == 0) return Tk::kSpace;
      pos += n;
      if (type == Tk::kSpace || type == Tk::kComment) continue;
      --k;
    }
    return type;
  }

  bool at(Tk type) const { return !failed_ && tok_.type == type && !tok_.end; }
  bool accept(Tk type) {
    if (!at(type)) return false;
    advance();
    return true;
  }
  bool expect(Tk type) {
    if (accept(type)) return true;
    syntax_error();
    return false;
  }
  std::string_view token_text() const { return std::string_view(text_).substr(tok_.offset, tok_.length); }

  // Token classes of parse.y: id (ID|INDEXED), ids (ID|STRING), idj
  // (ID|INDEXED|JOIN_KW), nm (idj|STRING); a keyword in %fallback ID counts
  // as ID where the keyword itself does not fit, which each caller ensures
  // by trying the keywords of its state first.
  static bool is_ids(Tk t) { return t == Tk::kId || t == Tk::kString || falls_back_to_id(t); }
  static bool is_idj(Tk t) { return t == Tk::kId || t == Tk::kIndexed || t == Tk::kJoinKw || falls_back_to_id(t); }
  static bool is_nm(Tk t) { return is_idj(t) || t == Tk::kString; }

  bool nm_here() const { return !failed_ && !tok_.end && is_nm(tok_.type); }

  // An nm: its dequoted text.
  bool name(std::string* out) {
    if (!nm_here()) {
      syntax_error();
      return false;
    }
    *out = dequote(token_text());
    advance();
    return true;
  }

  // --- Nesting --------------------------------------------------------------------------

  // Counts constructs waiting for an expression; see parser.h.
  class Nest {
   public:
    explicit Nest(Parser* p) : p_(p) {
      if (++p_->depth_ > p_->limits_.max_nesting) {
        p_->fail(StatusCode::kLimitExceeded, "SQL nested too deeply", p_->tok_.offset);
      }
    }
    ~Nest() { --p_->depth_; }
    Nest(const Nest&) = delete;
    Nest& operator=(const Nest&) = delete;

   private:
    Parser* p_;
  };

  // --- Expression nodes -------------------------------------------------------------------

  Expr& node(ExprId id) { return st_->exprs[static_cast<std::size_t>(id)]; }

  ExprId add(Expr e) {
    if (e.height > limits_.max_expression_depth) {
      fail(StatusCode::kLimitExceeded, "expression tree is too large", e.span.offset);
    }
    st_->exprs.push_back(std::move(e));
    return static_cast<ExprId>(st_->exprs.size() - 1);
  }

  Span span_from(std::uint32_t start) const { return Span{start, prev_end_ > start ? prev_end_ - start : 0}; }

  // sqlite3ExprInt32 with op2 = 1: a constant SQLite folds an expression into.
  ExprId folded_int(int value, std::uint32_t start) {
    Expr e;
    e.kind = ExprKind::kInteger;
    e.text = value != 0 ? "1" : "0";
    e.is_true = value != 0;
    e.is_false = value == 0;
    e.folded = true;
    e.span = span_from(start);
    return add(std::move(e));
  }

  // sqlite3PExpr: a node over up to two subtrees.
  ExprId make(ExprKind kind, Tk op, ExprId left, ExprId right, std::uint32_t start) {
    Expr e;
    e.kind = kind;
    e.op = op;
    e.left = left;
    e.right = right;
    int h = 0;
    for (const ExprId c : {left, right}) {
      if (c == kNoExpr) continue;
      const Expr& child = node(c);
      h = std::max(h, child.height);
      e.has_function = e.has_function || child.has_function;
      e.has_collate = e.has_collate || child.has_collate;
    }
    e.height = h + 1;
    e.span = span_from(start);
    return add(std::move(e));
  }

  // A node with a list (sqlite3ExprSetHeightAndFlags).
  ExprId make_list(ExprKind kind, ExprId left, std::vector<ExprId> list, std::uint32_t start) {
    Expr e;
    e.kind = kind;
    e.left = left;
    int h = 0;
    if (left != kNoExpr) {
      h = node(left).height;
      e.has_function = node(left).has_function;
      e.has_collate = node(left).has_collate;
    }
    for (const ExprId c : list) {
      const Expr& child = node(c);
      h = std::max(h, child.height);
      e.has_function = e.has_function || child.has_function;
      e.has_collate = e.has_collate || child.has_collate;
    }
    e.height = h + 1;
    e.list = std::move(list);
    e.span = span_from(start);
    return add(std::move(e));
  }

  // sqlite3PExprIsNull: ISNULL or NOTNULL, or a constant when the operand
  // (under unary + and -) is a literal other than NULL.
  ExprId is_null(ExprKind kind, ExprId operand, std::uint32_t start) {
    ExprId p = operand;
    while (node(p).kind == ExprKind::kUnary && (node(p).op == Tk::kPlus || node(p).op == Tk::kMinus)) {
      p = node(p).left;
    }
    const ExprKind k = node(p).kind;
    if (k == ExprKind::kInteger || k == ExprKind::kString || k == ExprKind::kFloat || k == ExprKind::kBlob) {
      return folded_int(kind == ExprKind::kNotNull ? 1 : 0, start);
    }
    return make(kind, Tk::kIllegal, operand, kNoExpr, start);
  }

  // sqlite3ExprIsConstant at parse time (exprNodeIsConstant, eCode 1),
  // walking as sqlite3WalkExpr does: a node, then its left side, its right
  // side and its list, stopping at the first node that is not constant.
  // Names are not, except unquoted "true" and "false", which the test turns
  // into booleans (sqlite3ExprIdToTrueFalse) and which stay so; qualified
  // names are not; a function call is when its arguments are and SQLite
  // has it with that many arguments (LIKE is like() with 2 or 3).
  // Whether a call of `lower` with `n` arguments is a constant function
  // (SQLITE_FUNC_CONSTANT or SLOCHNG): the connection's function of that
  // name and count first, deterministic and not an aggregate; else as
  // before M6-2, by the built-in functions' argument counts (in a statement
  // only those names and the connection's parse at all).
  bool constant_function(const std::string& lower, std::size_t n) const {
    if (functions_ != nullptr) {
      const std::shared_ptr<const FunctionDef> def = functions_->find(lower, static_cast<int>(n));
      if (def != nullptr) return def->impl != nullptr && def->deterministic && !def->aggregate;
    }
    return m4_function_takes(lower, n);
  }

  bool is_constant(ExprId id) {
    // A negative entry -(f + 1) checks function f's arity after its arguments.
    std::vector<ExprId> todo{id};
    while (!todo.empty()) {
      const ExprId cur = todo.back();
      todo.pop_back();
      if (cur < 0) {
        const Expr& f = node(-(cur + 1));
        if (!constant_function(ascii_lower(f.text), f.list.size())) return false;
        continue;
      }
      Expr& e = node(cur);
      switch (e.kind) {
        case ExprKind::kId: {
          const std::string lower = ascii_lower(e.text);
          if (!e.quoted && (lower == "true" || lower == "false")) {
            e.true_false = true;
            continue;
          }
          return false;
        }
        case ExprKind::kDot:
          return false;
        case ExprKind::kLike:
        case ExprKind::kFunction:
          todo.push_back(-(cur + 1));
          for (auto it = e.list.rbegin(); it != e.list.rend(); ++it) todo.push_back(*it);
          continue;
        default:
          break;
      }
      for (auto it = e.list.rbegin(); it != e.list.rend(); ++it) todo.push_back(*it);
      if (e.right != kNoExpr) todo.push_back(e.right);
      if (e.left != kNoExpr) todo.push_back(e.left);
    }
    return true;
  }

  // --- Expressions --------------------------------------------------------------------------

  // The precedence with which the current token continues an expression,
  // or 0 if it does not.
  int continuation_precedence() const {
    if (failed_ || tok_.end) return 0;
    switch (tok_.type) {
      case Tk::kOr: return kPrecOr;
      case Tk::kAnd: return kPrecAnd;
      case Tk::kNot: return kPrecNot;
      case Tk::kIs: case Tk::kMatch: case Tk::kLikeKw: case Tk::kBetween: case Tk::kIn:
      case Tk::kIsnull: case Tk::kNotnull: case Tk::kNe: case Tk::kEq:
        return kPrecEquality;
      case Tk::kGt: case Tk::kLe: case Tk::kLt: case Tk::kGe: return kPrecCompare;
      case Tk::kBitand: case Tk::kBitor: case Tk::kLshift: case Tk::kRshift: return kPrecBit;
      case Tk::kPlus: case Tk::kMinus: return kPrecAdd;
      case Tk::kStar: case Tk::kSlash: case Tk::kRem: return kPrecMul;
      case Tk::kConcat: case Tk::kPtr: return kPrecConcat;
      case Tk::kCollate: return kPrecCollate;
      default: return 0;
    }
  }

  // An expression whose operators bind tighter than `min`.
  ExprId expr(int min) {
    Nest nest(this);
    if (failed_) return kNoExpr;
    const std::uint32_t start = tok_.offset;
    ExprId left = prefix();
    while (!failed_) {
      const int prec = continuation_precedence();
      if (prec <= min) break;
      left = infix(left, start);
    }
    return failed_ ? kNoExpr : left;
  }

  ExprId infix(ExprId left, std::uint32_t start) {
    const Tk op = tok_.type;
    switch (op) {
      case Tk::kAnd: {
        advance();
        const ExprId right = expr(kPrecAnd);
        if (failed_) return kNoExpr;
        // sqlite3ExprAnd: a literal 0 on either side, with no function call
        // on either, makes the whole AND the constant 0.
        const Expr& l = node(left);
        const Expr& r = node(right);
        if ((l.is_false || r.is_false) && !l.has_function && !r.has_function) return folded_int(0, start);
        return make(ExprKind::kBinary, Tk::kAnd, left, right, start);
      }
      case Tk::kOr: case Tk::kLt: case Tk::kGt: case Tk::kGe: case Tk::kLe: case Tk::kEq: case Tk::kNe:
      case Tk::kBitand: case Tk::kBitor: case Tk::kLshift: case Tk::kRshift: case Tk::kPlus: case Tk::kMinus:
      case Tk::kStar: case Tk::kSlash: case Tk::kRem: case Tk::kConcat: {
        const int prec = continuation_precedence();
        advance();
        const ExprId right = expr(prec);
        if (failed_) return kNoExpr;
        return make(ExprKind::kBinary, op, left, right, start);
      }
      case Tk::kPtr: {
        if (mode_ == ParseMode::kStatement) {
          unsupported("the -> and ->> operators are not supported");
          return kNoExpr;
        }
        // A function call ->(left, right), as SQLite builds it.
        std::string name(token_text());
        advance();
        const ExprId right = expr(kPrecConcat);
        if (failed_) return kNoExpr;
        const ExprId id = make_list(ExprKind::kFunction, kNoExpr, {left, right}, start);
        if (failed_) return kNoExpr;
        node(id).text = std::move(name);
        node(id).has_function = true;
        return id;
      }
      case Tk::kCollate: {
        advance();
        if (failed_ || tok_.end || !is_ids(tok_.type)) {
          syntax_error();
          return kNoExpr;
        }
        std::string collation = dequote(token_text());
        advance();
        const ExprId id = make(ExprKind::kCollate, Tk::kIllegal, left, kNoExpr, start);
        if (failed_) return kNoExpr;
        node(id).text = std::move(collation);
        node(id).has_collate = true;
        // sqlite3ExprAddCollateToken sets EP_Collate and EP_Skip only: a
        // function under COLLATE is not seen above it (EP_HasFunc), so
        // `(f(x) COLLATE c) IN ()` folds to 0 without x (found by M4-11a).
        node(id).has_function = false;
        return id;
      }
      case Tk::kIsnull:
      case Tk::kNotnull:
        advance();
        return is_null(op == Tk::kIsnull ? ExprKind::kIsNull : ExprKind::kNotNull, left, start);
      case Tk::kIs:
        return is_operator(left, start);
      case Tk::kNot: {
        advance();
        if (failed_) return kNoExpr;
        switch (tok_.end ? Tk::kSemi : tok_.type) {
          case Tk::kNull:
            advance();
            return is_null(ExprKind::kNotNull, left, start);
          case Tk::kLikeKw: case Tk::kMatch: return like(left, true, start);
          case Tk::kBetween: return between(left, true, start);
          case Tk::kIn: return in(left, true, start);
          default:
            syntax_error();
            return kNoExpr;
        }
      }
      case Tk::kLikeKw:
      case Tk::kMatch:
        return like(left, false, start);
      case Tk::kBetween:
        return between(left, false, start);
      case Tk::kIn:
        return in(left, false, start);
      default:
        syntax_error();
        return kNoExpr;
    }
  }

  // IS, IS NOT, IS [NOT] DISTINCT FROM (sqlite3PExprIs: IS NULL is ISNULL).
  ExprId is_operator(ExprId left, std::uint32_t start) {
    advance();  // IS
    bool negated = false;  // IS NOT, or IS DISTINCT FROM
    if (accept(Tk::kNot)) {
      negated = true;
      if (accept(Tk::kDistinct)) {
        if (!expect(Tk::kFrom)) return kNoExpr;
        negated = false;
      }
    } else if (accept(Tk::kDistinct)) {
      if (!expect(Tk::kFrom)) return kNoExpr;
      negated = true;
    }
    const ExprId right = expr(kPrecEquality);
    if (failed_) return kNoExpr;
    if (node(right).kind == ExprKind::kNull) {
      return is_null(negated ? ExprKind::kNotNull : ExprKind::kIsNull, left, start);
    }
    return make(negated ? ExprKind::kIsNot : ExprKind::kIs, Tk::kIllegal, left, right, start);
  }

  // [NOT] LIKE|GLOB|REGEXP|MATCH pattern [ESCAPE escape]: a function call
  // like(pattern, left[, escape]), under NOT for NOT LIKE.
  ExprId like(ExprId left, bool negated, std::uint32_t start) {
    const std::string op = ascii_lower(std::string(token_text()));
    if (op != "like" && mode_ == ParseMode::kStatement) {
      unsupported("GLOB, REGEXP and MATCH are not supported");
      return kNoExpr;
    }
    advance();
    const ExprId pattern = expr(kPrecEquality);
    if (failed_) return kNoExpr;
    std::vector<ExprId> list{pattern, left};
    if (accept(Tk::kEscape)) {
      const ExprId escape = expr(kPrecEquality);
      if (failed_) return kNoExpr;
      list.push_back(escape);
    }
    ExprId id = make_list(ExprKind::kLike, kNoExpr, std::move(list), start);
    if (failed_) return kNoExpr;
    node(id).text = op;
    node(id).has_function = true;
    if (negated) id = make(ExprKind::kUnary, Tk::kNot, id, kNoExpr, start);
    return id;
  }

  ExprId between(ExprId left, bool negated, std::uint32_t start) {
    advance();  // BETWEEN
    const ExprId low = expr(kPrecAnd);
    if (failed_ || !expect(Tk::kAnd)) return kNoExpr;
    const ExprId high = expr(kPrecEquality);
    if (failed_) return kNoExpr;
    ExprId id = make_list(ExprKind::kBetween, left, {low, high}, start);
    if (negated && !failed_) id = make(ExprKind::kUnary, Tk::kNot, id, kNoExpr, start);
    return id;
  }

  ExprId in(ExprId left, bool negated, std::uint32_t start) {
    advance();  // IN
    if (failed_) return kNoExpr;
    if (!at(Tk::kLp)) {
      if (!tok_.end && is_nm(tok_.type)) {
        unsupported("IN with a table is not supported");
      } else {
        syntax_error();
      }
      return kNoExpr;
    }
    Nest nest(this);
    advance();  // (
    if (at(Tk::kSelect) || at(Tk::kValues) || at(Tk::kWith)) {
      unsupported("subqueries are not supported");
      return kNoExpr;
    }
    if (accept(Tk::kRp)) {
      // x IN () is the constant 0 (NOT IN, 1), or with a function call in x,
      // 0 AND x (1 OR x).
      if (!node(left).has_function) return folded_int(negated ? 1 : 0, start);
      const ExprId b = folded_int(negated ? 1 : 0, start);
      node(b).folded = false;  // SQLite sets op2 only on the constant that replaces x
      return make(ExprKind::kBinary, negated ? Tk::kOr : Tk::kAnd, b, left, start);
    }
    std::vector<ExprId> list;
    if (!expression_list(&list) || !expect(Tk::kRp)) return kNoExpr;
    ExprId id = kNoExpr;
    if (list.size() == 1 && is_constant(list[0]) && !node(list[0]).has_collate) {
      // One constant: x = +c.
      const ExprId plus = make(ExprKind::kUnary, Tk::kPlus, list[0], kNoExpr, node(list[0]).span.offset);
      id = make(ExprKind::kBinary, Tk::kEq, left, plus, start);
    } else {
      id = make_list(ExprKind::kIn, left, std::move(list), start);
    }
    if (negated && !failed_) id = make(ExprKind::kUnary, Tk::kNot, id, kNoExpr, start);
    return id;
  }

  // nexprlist: expr [, expr]*.
  bool expression_list(std::vector<ExprId>* list) {
    do {
      const ExprId e = expr(0);
      if (failed_) return false;
      list->push_back(e);
    } while (accept(Tk::kComma));
    return !failed_;
  }

  ExprId prefix() {
    if (failed_) return kNoExpr;
    const std::uint32_t start = tok_.offset;
    if (tok_.end) {
      syntax_error();
      return kNoExpr;
    }
    switch (tok_.type) {
      case Tk::kLp: {
        advance();
        if (at(Tk::kSelect) || at(Tk::kValues) || at(Tk::kWith)) {
          unsupported("subqueries are not supported");
          return kNoExpr;
        }
        const ExprId e = expr(0);
        if (failed_) return kNoExpr;
        if (at(Tk::kComma)) {
          if (mode_ == ParseMode::kStatement) {
            unsupported("row values are not supported");
            return kNoExpr;
          }
          // A row value (TK_VECTOR, which SQLite leaves at height 1).
          std::vector<ExprId> list{e};
          while (accept(Tk::kComma)) {
            const ExprId item = expr(0);
            if (failed_) return kNoExpr;
            list.push_back(item);
          }
          if (!expect(Tk::kRp)) return kNoExpr;
          const ExprId vector = make_list(ExprKind::kVector, kNoExpr, std::move(list), start);
          if (failed_) return kNoExpr;
          node(vector).height = 1;
          return vector;
        }
        if (!expect(Tk::kRp)) return kNoExpr;
        return e;
      }
      case Tk::kInteger: {
        Expr e;
        e.kind = ExprKind::kInteger;
        e.text = std::string(token_text());
        std::int32_t v = 0;
        if (get_int32(e.text, &v)) {
          e.is_true = v != 0;
          e.is_false = v == 0;
        }
        advance();
        e.span = span_from(start);
        return add(std::move(e));
      }
      case Tk::kFloat: return literal(ExprKind::kFloat, std::string(token_text()), start);
      case Tk::kQnumber: return qnumber(start);
      case Tk::kString:
        if (peek(1) == Tk::kDot) return qualified_name(start);
        return literal(ExprKind::kString, dequote(token_text()), start);
      case Tk::kBlob: {
        const std::string_view t = token_text();
        return literal(ExprKind::kBlob, std::string(t.substr(2, t.size() - 3)), start);
      }
      case Tk::kNull: return literal(ExprKind::kNull, std::string(), start);
      case Tk::kVariable: return variable(start);
      case Tk::kCast: return cast(start);
      case Tk::kCase: return case_expression(start);
      case Tk::kExists:
        unsupported("subqueries are not supported");
        return kNoExpr;
      case Tk::kRaise:
        unsupported("RAISE is not supported");
        return kNoExpr;
      case Tk::kCtimeKw:
        if (mode_ == ParseMode::kStatement) {
          unsupported("CURRENT_DATE, CURRENT_TIME and CURRENT_TIMESTAMP are not supported");
          return kNoExpr;
        }
        return current_time(start);
      case Tk::kNot: {
        advance();
        const ExprId operand = expr(kPrecNot - 1);  // NOT is right-associative
        if (failed_) return kNoExpr;
        return make(ExprKind::kUnary, Tk::kNot, operand, kNoExpr, start);
      }
      case Tk::kBitnot: {
        advance();
        const ExprId operand = expr(kPrecCollate);
        if (failed_) return kNoExpr;
        return make(ExprKind::kUnary, Tk::kBitnot, operand, kNoExpr, start);
      }
      case Tk::kPlus:
      case Tk::kMinus: {
        const Tk op = tok_.type;
        advance();
        const ExprId operand = expr(kPrecCollate);
        if (failed_) return kNoExpr;
        // A unary plus below takes this operator instead of a new node.
        if (node(operand).kind == ExprKind::kUnary && node(operand).op == Tk::kPlus) {
          node(operand).op = op;
          node(operand).span = span_from(start);
          return operand;
        }
        return make(ExprKind::kUnary, op, operand, kNoExpr, start);
      }
      default:
        break;
    }
    if (is_idj(tok_.type)) {
      const Tk next = peek(1);
      if (next == Tk::kLp) return function_call(start);
      if (next == Tk::kDot) return qualified_name(start);
      const bool quoted = is_quote(token_text()[0]);
      const ExprId id = literal(ExprKind::kId, dequote(token_text()), start);
      if (!failed_) node(id).quoted = quoted;
      return id;
    }
    syntax_error();
    return kNoExpr;
  }

  // CURRENT_DATE, CURRENT_TIME, CURRENT_TIMESTAMP: a call without arguments.
  ExprId current_time(std::uint32_t start) {
    std::string name(token_text());
    advance();
    const ExprId id = make_list(ExprKind::kFunction, kNoExpr, {}, start);
    if (failed_) return kNoExpr;
    node(id).text = std::move(name);
    node(id).has_function = true;
    return id;
  }

  ExprId literal(ExprKind kind, std::string text, std::uint32_t start) {
    Expr e;
    e.kind = kind;
    e.text = std::move(text);
    advance();
    e.span = span_from(start);
    return add(std::move(e));
  }

  // QNUMBER (sqlite3DequoteNumber): each '_' between two digits (hexadecimal
  // ones in 0x...), else "unrecognized token".
  ExprId qnumber(std::uint32_t start) {
    const std::string t(token_text());
    const bool hex = t.size() > 1 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X');
    const auto digit = [hex](char c) {
      return (c >= '0' && c <= '9') || (hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')));
    };
    std::string out;
    bool real = false;
    for (std::size_t i = 0; i < t.size(); ++i) {
      if (t[i] == '_') {
        if (i == 0 || i + 1 >= t.size() || !digit(t[i - 1]) || !digit(t[i + 1])) {
          fail(StatusCode::kError, "unrecognized token", tok_.offset);
          return kNoExpr;
        }
        continue;
      }
      if (t[i] == 'e' || t[i] == 'E' || t[i] == '.') real = true;
      out += t[i];
    }
    if (hex) real = false;
    return literal(real ? ExprKind::kFloat : ExprKind::kInteger, std::move(out), start);
  }

  // ?, ?NNN and the named :aaa, @aaa, $aaa and #aaa, numbered as
  // sqlite3ExprAssignVarNumber does: "?" takes the next number; "?NNN" is
  // NNN, named "?NNN" if the number had no name; a name takes the number of
  // its earlier appearance, else the next number. A number keeps its first
  // name (SQLite's VList), for bind_parameter_name and _index.
  ExprId variable(std::uint32_t start) {
    const std::string_view t = token_text();
    if (t[0] == '#' && t.size() > 1 && t[1] >= '0' && t[1] <= '9') {
      syntax_error();  // #NNN is for SQLite's nested parses only
      return kNoExpr;
    }
    std::int64_t number = 0;
    bool add_name = false;
    if (t.size() == 1) {
      number = ++nvar_;
    } else if (t[0] == '?') {
      bool ok = false;
      if (t.size() == 2) {
        number = t[1] - '0';
        ok = true;
      } else {
        ok = text_to_int64(t.substr(1), &number) == IntParse::kOk;
      }
      if (!ok || number < 1 || number > limits_.max_parameter_number) {
        fail(StatusCode::kError, "variable number must be between ?1 and the limit", tok_.offset);
        return kNoExpr;
      }
      if (number > nvar_) {
        nvar_ = static_cast<std::int32_t>(number);
        add_name = true;
      } else {
        add_name = name_of(number).empty();
      }
    } else {
      number = number_of(t);
      if (number == 0) {
        number = ++nvar_;
        add_name = true;
      }
    }
    if (add_name && number <= limits_.max_parameter_number) set_name(number, t);
    if (number > limits_.max_parameter_number) {
      fail(StatusCode::kError, "too many SQL variables", tok_.offset);
      return kNoExpr;
    }
    Expr e;
    e.kind = ExprKind::kVariable;
    e.number = number;
    e.text = std::string(t);
    advance();
    e.span = span_from(start);
    return add(std::move(e));
  }

  // nm.nm and nm.nm.nm: DOT nodes, as SQLite builds them (heights 2 and 3).
  ExprId qualified_name(std::uint32_t start) {
    Expr first;
    first.kind = ExprKind::kId;
    first.quoted = is_quote(token_text()[0]);
    first.text = dequote(token_text());
    first.span = Span{tok_.offset, tok_.length};
    advance();
    if (!expect(Tk::kDot)) return kNoExpr;
    if (!nm_here()) {
      syntax_error();
      return kNoExpr;
    }
    Expr second;
    second.kind = ExprKind::kId;
    second.quoted = is_quote(token_text()[0]);
    second.text = dequote(token_text());
    second.span = Span{tok_.offset, tok_.length};
    advance();
    if (!at(Tk::kDot)) {
      const ExprId l = add(std::move(first));
      const ExprId r = add(std::move(second));
      return make(ExprKind::kDot, Tk::kDot, l, r, start);
    }
    advance();
    if (!nm_here()) {
      syntax_error();
      return kNoExpr;
    }
    Expr third;
    third.kind = ExprKind::kId;
    third.quoted = is_quote(token_text()[0]);
    third.text = dequote(token_text());
    third.span = Span{tok_.offset, tok_.length};
    advance();
    const std::uint32_t inner_start = second.span.offset;
    const ExprId l = add(std::move(first));
    const ExprId m = add(std::move(second));
    const ExprId r = add(std::move(third));
    const ExprId inner = make(ExprKind::kDot, Tk::kDot, m, r, inner_start);
    return make(ExprKind::kDot, Tk::kDot, l, inner, start);
  }

  ExprId function_call(std::uint32_t start) {
    std::string name = dequote(token_text());
    const std::string lower = ascii_lower(name);
    if (!is_m4_function(lower) && mode_ == ParseMode::kStatement &&
        (functions_ == nullptr || !functions_->has_name(lower))) {
      unsupported("this function is not supported");
      return kNoExpr;
    }
    const std::uint32_t name_offset = tok_.offset;
    advance();  // the name
    Nest nest(this);
    advance();  // (
    std::vector<ExprId> args;
    bool star = false;
    if (accept(Tk::kStar)) {
      star = true;
    } else {
      if (at(Tk::kDistinct)) {
        unsupported("DISTINCT in a function call is not supported");
        return kNoExpr;
      }
      accept(Tk::kAll);
      if (!at(Tk::kRp)) {
        do {
          const ExprId e = expr(0);
          if (failed_) return kNoExpr;
          args.push_back(e);
        } while (accept(Tk::kComma));
        if (at(Tk::kOrder)) {
          unsupported("ORDER BY in a function call is not supported");
          return kNoExpr;
        }
      }
    }
    if (!expect(Tk::kRp)) return kNoExpr;
    if (at(Tk::kFilter) || at(Tk::kOver)) {
      unsupported("window functions and FILTER are not supported");
      return kNoExpr;
    }
    if (static_cast<std::int64_t>(args.size()) > limits_.max_function_arguments) {
      fail(StatusCode::kError, "too many arguments on function", name_offset);
      return kNoExpr;
    }
    const ExprId id = make_list(ExprKind::kFunction, kNoExpr, std::move(args), start);
    if (failed_) return kNoExpr;
    node(id).text = std::move(name);
    node(id).star = star;
    node(id).has_function = true;
    return id;
  }

  // typetoken: [ids...] [( signed [, signed] )], as written. (GENERATED is
  // a word of a type name too: SQLite takes "a GENERATED" as a column.)
  bool type_name(Span* out) {
    const std::uint32_t start = tok_.offset;
    bool any = false;
    while (!failed_ && !tok_.end && is_ids(tok_.type)) {
      any = true;
      advance();
    }
    if (failed_) return false;
    if (any && at(Tk::kLp)) {
      advance();
      if (!signed_number()) return false;
      if (accept(Tk::kComma) && !signed_number()) return false;
      if (!expect(Tk::kRp)) return false;
    }
    *out = any ? span_from(start) : Span{start, 0};
    return !failed_;
  }

  // signed ::= [+|-] INTEGER|FLOAT.
  bool signed_number() {
    if (!accept(Tk::kPlus)) accept(Tk::kMinus);
    if (at(Tk::kInteger) || at(Tk::kFloat)) {
      advance();
      return true;
    }
    syntax_error();
    return false;
  }

  ExprId cast(std::uint32_t start) {
    advance();  // CAST
    Nest nest(this);
    if (!expect(Tk::kLp)) return kNoExpr;
    const ExprId operand = expr(0);
    if (failed_ || !expect(Tk::kAs)) return kNoExpr;
    Span type;
    if (!type_name(&type) || !expect(Tk::kRp)) return kNoExpr;
    const ExprId id = make(ExprKind::kCast, Tk::kIllegal, operand, kNoExpr, start);
    if (failed_) return kNoExpr;
    node(id).text = dequote(std::string_view(text_).substr(type.offset, type.length));
    return id;
  }

  ExprId case_expression(std::uint32_t start) {
    advance();  // CASE
    Nest nest(this);
    ExprId operand = kNoExpr;
    if (!at(Tk::kWhen)) {
      operand = expr(0);
      if (failed_) return kNoExpr;
    }
    std::vector<ExprId> list;
    if (!at(Tk::kWhen)) {
      syntax_error();
      return kNoExpr;
    }
    while (accept(Tk::kWhen)) {
      const ExprId when = expr(0);
      if (failed_ || !expect(Tk::kThen)) return kNoExpr;
      const ExprId then = expr(0);
      if (failed_) return kNoExpr;
      list.push_back(when);
      list.push_back(then);
    }
    if (accept(Tk::kElse)) {
      const ExprId otherwise = expr(0);
      if (failed_) return kNoExpr;
      list.push_back(otherwise);
    }
    if (!expect(Tk::kEnd)) return kNoExpr;
    return make_list(ExprKind::kCase, operand, std::move(list), start);
  }

  // --- Statements -----------------------------------------------------------------------------

  void parse_command() {
    switch (tok_.type) {
      case Tk::kBegin: {
        advance();
        st_->kind = StatementKind::kBegin;
        if (accept(Tk::kDeferred)) {
          st_->mode = TransactionMode::kDeferred;
        } else if (accept(Tk::kImmediate)) {
          st_->mode = TransactionMode::kImmediate;
        } else if (accept(Tk::kExclusive)) {
          st_->mode = TransactionMode::kExclusive;
        }
        transaction_name();
        return;
      }
      case Tk::kCommit:
      case Tk::kEnd:
        advance();
        st_->kind = StatementKind::kCommit;
        transaction_name();
        return;
      case Tk::kRollback:
        advance();
        st_->kind = StatementKind::kRollback;
        transaction_name();
        if (at(Tk::kTo)) unsupported("SAVEPOINT, RELEASE and ROLLBACK TO are not supported");
        return;
      case Tk::kSavepoint:
      case Tk::kRelease:
        unsupported("SAVEPOINT, RELEASE and ROLLBACK TO are not supported");
        return;
      case Tk::kCreate:
        advance();
        if (at(Tk::kTemp)) {
          unsupported("TEMP tables are not supported");
        } else if (at(Tk::kTable)) {
          create_table();
        } else if (at(Tk::kIndex) || at(Tk::kUnique)) {
          if (mode_ == ParseMode::kSchema) {
            create_index();
          } else {
            unsupported("CREATE INDEX is not supported");
          }
        } else if (at(Tk::kView)) {
          unsupported("CREATE VIEW is not supported");
        } else if (at(Tk::kTrigger)) {
          unsupported("CREATE TRIGGER is not supported");
        } else if (at(Tk::kVirtual)) {
          unsupported("CREATE VIRTUAL TABLE is not supported");
        } else {
          syntax_error();
        }
        return;
      case Tk::kDrop:
        advance();
        if (at(Tk::kTable)) {
          drop_table();
        } else if (at(Tk::kIndex) || at(Tk::kView) || at(Tk::kTrigger)) {
          unsupported("DROP INDEX, VIEW and TRIGGER are not supported");
        } else {
          syntax_error();
        }
        return;
      case Tk::kSelect:
        st_->kind = StatementKind::kSelect;
        select(&st_->select);
        return;
      case Tk::kValues:
        unsupported("VALUES as a statement is not supported");
        return;
      case Tk::kWith:
        unsupported("WITH is not supported");
        return;
      case Tk::kInsert:
        insert();
        return;
      case Tk::kReplace:
        unsupported("REPLACE is not supported");
        return;
      case Tk::kUpdate:
        update();
        return;
      case Tk::kDelete:
        del();
        return;
      case Tk::kExplain:
        unsupported("EXPLAIN is not supported");
        return;
      case Tk::kPragma:
        unsupported("PRAGMA is not supported");
        return;
      case Tk::kVacuum:
      case Tk::kReindex:
      case Tk::kAnalyze:
        unsupported("VACUUM, REINDEX and ANALYZE are not supported");
        return;
      case Tk::kAlter:
        unsupported("ALTER TABLE is not supported");
        return;
      case Tk::kAttach:
      case Tk::kDetach:
        unsupported("ATTACH and DETACH are not supported");
        return;
      default:
        syntax_error();
        return;
    }
  }

  // trans_opt: [TRANSACTION [nm]].
  void transaction_name() {
    if (!accept(Tk::kTransaction)) return;
    if (nm_here()) advance();
  }

  // [schema.]name.
  bool table_name(TableName* out) {
    const std::uint32_t start = tok_.offset;
    std::string first;
    if (!name(&first)) return false;
    if (accept(Tk::kDot)) {
      out->schema = std::move(first);
      if (!name(&out->name)) return false;
    } else {
      out->name = std::move(first);
    }
    out->span = span_from(start);
    return true;
  }

  // parse.y's CREATE uniqueflag INDEX ifnotexists nm dbnm ON nm LP sortlist
  // RP where_opt (in a schema; M6 brings it to statements).
  void create_index() {
    st_->kind = StatementKind::kCreateIndex;
    CreateIndex& ci = st_->create_index;
    if (accept(Tk::kUnique)) ci.unique = true;
    if (!expect(Tk::kIndex)) return;
    if (accept(Tk::kIf)) {
      if (!expect(Tk::kNot) || !expect(Tk::kExists)) return;
      ci.if_not_exists = true;
    }
    const std::uint32_t start = tok_.offset;
    std::string first;
    if (!name(&first)) return;
    if (accept(Tk::kDot)) {
      ci.index.schema = std::move(first);
      if (!name(&ci.index.name)) return;
    } else {
      ci.index.name = std::move(first);
    }
    ci.index.span = span_from(start);
    if (!expect(Tk::kOn) || !name(&ci.table) || !expect(Tk::kLp) || !sort_list(&ci.terms) || !expect(Tk::kRp)) return;
    if (accept(Tk::kWhere)) ci.where = expr(0);
  }

  void create_table() {
    advance();  // TABLE
    st_->kind = StatementKind::kCreateTable;
    CreateTable& ct = st_->create_table;
    if (accept(Tk::kIf)) {
      if (!expect(Tk::kNot) || !expect(Tk::kExists)) return;
      ct.if_not_exists = true;
    }
    // The stored text starts at the table name (the second part of
    // schema.name).
    ct.text_begin = tok_.offset;
    const std::uint32_t start = tok_.offset;
    std::string first;
    if (!name(&first)) return;
    if (accept(Tk::kDot)) {
      ct.table.schema = std::move(first);
      ct.text_begin = tok_.offset;
      if (!name(&ct.table.name)) return;
    } else {
      ct.table.name = std::move(first);
    }
    ct.table.span = span_from(start);
    if (at(Tk::kAs)) {
      unsupported("CREATE TABLE ... AS SELECT is not supported");
      return;
    }
    if (!expect(Tk::kLp)) return;
    bool constraints = false;  // table constraints started
    for (;;) {
      if (!constraints && (at(Tk::kConstraint) || at(Tk::kPrimary) || at(Tk::kUnique) || at(Tk::kCheck) ||
                           at(Tk::kForeign)) && !ct.columns.empty()) {
        constraints = true;
      }
      if (constraints) {
        if (!table_constraint()) return;
      } else {
        if (!column_definition()) return;
      }
      if (accept(Tk::kComma)) continue;
      if (at(Tk::kRp)) break;
      if (constraints && !ct.columns.empty() &&
          (at(Tk::kConstraint) || at(Tk::kPrimary) || at(Tk::kUnique) || at(Tk::kCheck) || at(Tk::kForeign))) {
        continue;  // table constraints need no comma between them
      }
      syntax_error();
      return;
    }
    ct.text_end = tok_.offset + 1;
    advance();  // )
    // table_option_set: WITHOUT ROWID, STRICT, separated by commas.
    if (failed_ || tok_.end || !(at(Tk::kWithout) || is_nm(tok_.type))) return;
    do {
      // The option words are compared as written (quotes count), as
      // SQLite compares the token.
      if (accept(Tk::kWithout)) {
        if (!nm_here()) {
          syntax_error();
          return;
        }
        const std::string word(token_text());
        advance();
        if (ascii_lower(word) != "rowid") {
          fail(StatusCode::kError, "unknown table option", prev_end_);
          return;
        }
        ct.without_rowid = true;
      } else {
        if (!nm_here()) {
          syntax_error();
          return;
        }
        const std::string word(token_text());
        advance();
        if (ascii_lower(word) != "strict") {
          fail(StatusCode::kError, "unknown table option", prev_end_);
          return;
        }
        ct.strict = true;
      }
    } while (accept(Tk::kComma));
  }

  // The expression inside the parentheses of DEFAULT (...), CHECK (...)
  // and AS (...), the opening one consumed and the closing one left. In a
  // schema SQLite wrote, it was valid when SQLite created the table and a
  // table definition needs nothing of it, so it is passed over token by
  // token (nested parentheses counted): whatever SQLite stores there
  // (parameters, which it reads as NULL; subqueries; window functions)
  // reads. kNoExpr then.
  ExprId constraint_expression() {
    if (mode_ == ParseMode::kStatement) return expr(0);
    int depth = 0;
    for (;;) {
      if (failed_) return kNoExpr;
      if (tok_.end) {
        syntax_error();
        return kNoExpr;
      }
      if (tok_.type == Tk::kLp) {
        ++depth;
      } else if (tok_.type == Tk::kRp) {
        if (depth == 0) return kNoExpr;
        --depth;
      }
      advance();
    }
  }

  // ON CONFLICT ROLLBACK|ABORT|FAIL|IGNORE|REPLACE (onconf).
  bool conflict_clause(bool* present) {
    if (!accept(Tk::kOn)) return true;
    *present = true;
    if (!expect(Tk::kConflict)) return false;
    if (accept(Tk::kRollback) || accept(Tk::kAbort) || accept(Tk::kFail) || accept(Tk::kIgnore) ||
        accept(Tk::kReplace)) {
      return true;
    }
    syntax_error();
    return false;
  }

  // init_deferred_pred_opt: [INITIALLY DEFERRED|IMMEDIATE].
  bool initially() {
    if (!accept(Tk::kInitially)) return true;
    if (accept(Tk::kDeferred) || accept(Tk::kImmediate)) return true;
    syntax_error();
    return false;
  }

  // eidlist: nm [, nm]*; SQLite refuses COLLATE or an order after a name
  // there ("syntax error after column name").
  bool name_list(std::vector<std::string>* names) {
    do {
      std::string column;
      if (!name(&column)) return false;
      if (at(Tk::kCollate) || at(Tk::kAsc) || at(Tk::kDesc)) {
        fail(StatusCode::kError, "syntax error after column name", tok_.offset);
        return false;
      }
      names->push_back(std::move(column));
    } while (accept(Tk::kComma));
    return !failed_;
  }

  // REFERENCES nm [(eidlist)] refargs.
  bool references() {
    std::string table;
    if (!name(&table)) return false;
    if (accept(Tk::kLp)) {
      std::vector<std::string> columns;
      if (!name_list(&columns) || !expect(Tk::kRp)) return false;
    }
    for (;;) {
      if (accept(Tk::kMatch)) {
        std::string word;
        if (!name(&word)) return false;
        continue;
      }
      if (!accept(Tk::kOn)) break;
      if (!(accept(Tk::kInsert) || accept(Tk::kDelete) || accept(Tk::kUpdate))) {
        syntax_error();
        return false;
      }
      if (accept(Tk::kSet)) {
        if (accept(Tk::kNull) || accept(Tk::kDefault)) continue;
      } else if (accept(Tk::kCascade) || accept(Tk::kRestrict)) {
        continue;
      } else if (accept(Tk::kNo)) {
        if (accept(Tk::kAction)) continue;
      }
      syntax_error();
      return false;
    }
    return !failed_;
  }

  // DEFAULT term | DEFAULT (expr) | DEFAULT +term | DEFAULT -term |
  // DEFAULT id (a name, which is the string of its text).
  bool default_value(ColumnDefinition* column) {
    advance();  // DEFAULT
    const std::uint32_t start = tok_.offset;
    column->has_default = true;
    if (accept(Tk::kLp)) {
      column->default_value = constraint_expression();
      return !failed_ && expect(Tk::kRp);
    }
    Tk sign = Tk::kIllegal;
    if (at(Tk::kPlus) || at(Tk::kMinus)) {
      sign = tok_.type;
      advance();
    }
    ExprId value = kNoExpr;
    switch (failed_ || tok_.end ? Tk::kSemi : tok_.type) {
      case Tk::kNull: case Tk::kFloat: case Tk::kBlob: case Tk::kInteger: case Tk::kQnumber:
        value = prefix();
        break;
      case Tk::kString:
        value = literal(ExprKind::kString, dequote(token_text()), tok_.offset);
        break;
      case Tk::kCtimeKw:
        value = current_time(tok_.offset);
        break;
      default:
        if (sign == Tk::kIllegal && !failed_ && !tok_.end &&
            (tok_.type == Tk::kId || tok_.type == Tk::kIndexed || falls_back_to_id(tok_.type))) {
          const bool quoted = is_quote(token_text()[0]);
          value = literal(ExprKind::kString, dequote(token_text()), tok_.offset);
          if (!failed_) {
            const std::string lower = ascii_lower(node(value).text);
            node(value).true_false = !quoted && (lower == "true" || lower == "false");
          }
          break;
        }
        syntax_error();
        return false;
    }
    if (failed_) return false;
    if (sign == Tk::kMinus) value = make(ExprKind::kUnary, Tk::kMinus, value, kNoExpr, start);
    column->default_value = value;
    return !failed_;
  }

  // ( expr ) [STORED|VIRTUAL] of a generated column.
  bool generated(ColumnDefinition* column) {
    column->generated = true;
    if (!expect(Tk::kLp)) return false;
    column->generated_value = constraint_expression();
    if (failed_ || !expect(Tk::kRp)) return false;
    // An ID (a keyword that may be a name counts, GENERATED too: SQLite's
    // state here shifts an ID, so GENERATED falls back to one and is a
    // wrong word, not the next constraint).
    if (!tok_.end && !failed_ && (tok_.type == Tk::kId || falls_back_to_id(tok_.type))) {
      column->generated_kind = std::string(token_text());
      const std::string lower = ascii_lower(column->generated_kind);
      if (lower != "stored" && lower != "virtual") {
        fail(StatusCode::kError, "unknown generated column type", tok_.offset);
        return false;
      }
      advance();
    }
    return !failed_;
  }

  bool column_definition() {
    ColumnDefinition column;
    if (!name(&column.name)) return false;
    if (!type_name(&column.type)) return false;
    for (;;) {
      if (failed_ || tok_.end) break;
      switch (tok_.type) {
        case Tk::kConstraint: {
          advance();
          std::string ignored;
          if (!name(&ignored)) return false;
          column.other_constraints = true;
          continue;
        }
        case Tk::kDefault:
          if (!default_value(&column)) return false;
          continue;
        case Tk::kNull:
          advance();
          column.other_constraints = true;
          if (!conflict_clause(&column.has_conflict_clause)) return false;
          continue;
        case Tk::kNot:
          advance();
          if (accept(Tk::kNull)) {
            column.not_null = true;
            if (!conflict_clause(&column.has_conflict_clause)) return false;
          } else if (accept(Tk::kDeferrable)) {
            column.other_constraints = true;
            if (!initially()) return false;
          } else {
            syntax_error();
            return false;
          }
          continue;
        case Tk::kPrimary:
          advance();
          if (!expect(Tk::kKey)) return false;
          column.primary_key = true;
          column.keys.push_back(ConstraintKind::kPrimaryKey);
          if (accept(Tk::kAsc)) {
            column.primary_key_order = SortOrder::kAsc;
          } else if (accept(Tk::kDesc)) {
            column.primary_key_order = SortOrder::kDesc;
          }
          if (!conflict_clause(&column.has_conflict_clause)) return false;
          if (accept(Tk::kAutoincr)) column.autoincrement = true;
          continue;
        case Tk::kUnique:
          advance();
          column.unique = true;
          column.keys.push_back(ConstraintKind::kUnique);
          if (!conflict_clause(&column.has_conflict_clause)) return false;
          continue;
        case Tk::kCheck: {
          advance();
          if (!expect(Tk::kLp)) return false;
          const ExprId check = constraint_expression();
          if (failed_ || !expect(Tk::kRp)) return false;
          column.checks.push_back(check);
          continue;
        }
        case Tk::kReferences:
          advance();
          column.references = true;
          if (!references()) return false;
          continue;
        case Tk::kDeferrable:
          advance();
          column.other_constraints = true;
          if (!initially()) return false;
          continue;
        case Tk::kCollate:
          advance();
          if (failed_ || tok_.end || !is_ids(tok_.type)) {
            syntax_error();
            return false;
          }
          column.has_collation = true;
          column.collation = dequote(token_text());
          advance();
          continue;
        case Tk::kGenerated:
          advance();
          if (!expect(Tk::kAlways) || !expect(Tk::kAs) || !generated(&column)) return false;
          continue;
        case Tk::kAs:
          advance();
          if (!generated(&column)) return false;
          continue;
        default:
          break;
      }
      break;
    }
    st_->create_table.columns.push_back(std::move(column));
    return !failed_;
  }

  // sortlist of PRIMARY KEY (...) and UNIQUE (...): expr [ASC|DESC] [NULLS FIRST|LAST].
  bool sort_list(std::vector<OrderingTerm>* terms) {
    do {
      OrderingTerm term;
      term.expr = expr(0);
      if (failed_) return false;
      if (accept(Tk::kAsc)) {
        term.order = SortOrder::kAsc;
      } else if (accept(Tk::kDesc)) {
        term.order = SortOrder::kDesc;
      }
      if (accept(Tk::kNulls)) {
        if (accept(Tk::kFirst)) {
          term.nulls = NullsOrder::kFirst;
        } else if (accept(Tk::kLast)) {
          term.nulls = NullsOrder::kLast;
        } else {
          syntax_error();
          return false;
        }
      }
      terms->push_back(term);
    } while (accept(Tk::kComma));
    return !failed_;
  }

  bool table_constraint() {
    CreateTable& ct = st_->create_table;
    TableConstraint c;
    switch (tok_.type) {
      case Tk::kConstraint: {
        advance();
        std::string ignored;
        return name(&ignored);
      }
      case Tk::kPrimary:
        advance();
        c.kind = ConstraintKind::kPrimaryKey;
        if (!expect(Tk::kKey) || !expect(Tk::kLp) || !sort_list(&c.terms)) return false;
        if (accept(Tk::kAutoincr)) c.autoincrement = true;
        if (!expect(Tk::kRp) || !conflict_clause(&c.has_conflict_clause)) return false;
        break;
      case Tk::kUnique:
        advance();
        c.kind = ConstraintKind::kUnique;
        if (!expect(Tk::kLp) || !sort_list(&c.terms) || !expect(Tk::kRp) ||
            !conflict_clause(&c.has_conflict_clause)) {
          return false;
        }
        break;
      case Tk::kCheck:
        advance();
        c.kind = ConstraintKind::kCheck;
        if (!expect(Tk::kLp)) return false;
        c.check = constraint_expression();
        if (failed_ || !expect(Tk::kRp) || !conflict_clause(&c.has_conflict_clause)) return false;
        break;
      case Tk::kForeign:
        advance();
        c.kind = ConstraintKind::kForeignKey;
        if (!expect(Tk::kKey) || !expect(Tk::kLp) || !name_list(&c.columns) || !expect(Tk::kRp) ||
            !expect(Tk::kReferences) || !references()) {
          return false;
        }
        if (at(Tk::kNot) || at(Tk::kDeferrable)) {
          if (accept(Tk::kNot) && !at(Tk::kDeferrable)) {
            syntax_error();
            return false;
          }
          advance();  // DEFERRABLE
          if (!initially()) return false;
        }
        break;
      default:
        syntax_error();
        return false;
    }
    ct.constraints.push_back(std::move(c));
    return !failed_;
  }

  void drop_table() {
    advance();  // TABLE
    st_->kind = StatementKind::kDropTable;
    if (accept(Tk::kIf)) {
      if (!expect(Tk::kExists)) return;
      st_->drop_table.if_exists = true;
    }
    table_name(&st_->drop_table.table);
  }

  // xfullname: [schema.]name, then refusing AS alias.
  bool target_table(TableName* out) {
    if (!table_name(out)) return false;
    if (at(Tk::kAs)) {
      unsupported("an alias for the table is not supported here");
      return false;
    }
    return true;
  }

  void insert() {
    advance();  // INSERT
    st_->kind = StatementKind::kInsert;
    Insert& ins = st_->insert;
    if (at(Tk::kOr)) {
      unsupported("conflict clauses are not supported");
      return;
    }
    if (!expect(Tk::kInto) || !target_table(&ins.table)) return;
    if (accept(Tk::kLp)) {
      ins.has_columns = true;
      do {
        std::string column;
        if (!name(&column)) return;
        ins.columns.push_back(std::move(column));
      } while (accept(Tk::kComma));
      if (!expect(Tk::kRp)) return;
    }
    if (accept(Tk::kDefault)) {
      if (!expect(Tk::kValues)) return;
      ins.source = Insert::Source::kDefaultValues;
    } else if (at(Tk::kValues)) {
      ins.source = Insert::Source::kValues;
      if (!values_rows(&ins.rows)) return;
      if (at(Tk::kUnion) || at(Tk::kExcept) || at(Tk::kIntersect)) {
        unsupported("compound SELECT is not supported");
        return;
      }
    } else if (at(Tk::kSelect)) {
      ins.source = Insert::Source::kSelect;
      if (!select(&ins.select)) return;
    } else if (at(Tk::kWith)) {
      unsupported("WITH is not supported");
      return;
    } else {
      syntax_error();
      return;
    }
    if (at(Tk::kOn)) {
      unsupported("upsert (ON CONFLICT) is not supported");
    } else if (at(Tk::kReturning)) {
      unsupported("RETURNING is not supported");
    }
  }

  // VALUES (expr, ...) [, (expr, ...)]*.
  bool values_rows(std::vector<std::vector<ExprId>>* rows) {
    advance();  // VALUES
    do {
      const std::uint32_t row_offset = tok_.offset;
      if (!expect(Tk::kLp)) return false;
      std::vector<ExprId> row;
      if (!expression_list(&row) || !expect(Tk::kRp)) return false;
      if (!rows->empty() && row.size() != rows->front().size()) {
        fail(StatusCode::kError, "all VALUES must have the same number of terms", row_offset);
        return false;
      }
      // SQLite treats multiple VALUES rows as a SELECT result. A single
      // row may still fill a table wider than the current column limit.
      if (!rows->empty() && static_cast<std::int64_t>(row.size()) > limits_.max_columns) {
        fail(StatusCode::kError, "too many columns in result set", row_offset);
        return false;
      }
      rows->push_back(std::move(row));
    } while (accept(Tk::kComma));
    return !failed_;
  }

  bool select(Select* sel) {
    advance();  // SELECT
    if (at(Tk::kDistinct)) {
      unsupported("DISTINCT is not supported");
      return false;
    }
    accept(Tk::kAll);
    do {
      if (!result_column(sel)) return false;
    } while (accept(Tk::kComma));
    if (accept(Tk::kFrom)) {
      sel->has_from = true;
      if (at(Tk::kLp)) {
        unsupported("subqueries are not supported");
        return false;
      }
      if (!table_name(&sel->from)) return false;
      if (accept(Tk::kAs)) {
        if (!name(&sel->from.alias)) return false;
      } else if (!failed_ && !tok_.end && is_ids(tok_.type)) {
        sel->from.alias = dequote(token_text());
        advance();
      }
      if (at(Tk::kComma) || at(Tk::kJoin) || at(Tk::kJoinKw) || at(Tk::kOn) || at(Tk::kUsing)) {
        unsupported("joins are not supported");
        return false;
      }
      if (at(Tk::kIndexed) || at(Tk::kNot)) {
        unsupported("INDEXED BY and NOT INDEXED are not supported");
        return false;
      }
      if (at(Tk::kLp)) {
        unsupported("table-valued functions are not supported");
        return false;
      }
    }
    if (accept(Tk::kWhere)) {
      sel->where = expr(0);
      if (failed_) return false;
    }
    if (at(Tk::kGroup) || at(Tk::kHaving)) {
      unsupported("GROUP BY and HAVING are not supported");
      return false;
    }
    if (at(Tk::kWindow)) {
      unsupported("window functions and FILTER are not supported");
      return false;
    }
    if (accept(Tk::kOrder)) {
      if (!expect(Tk::kBy)) return false;
      do {
        OrderingTerm term;
        term.expr = expr(0);
        if (failed_) return false;
        if (accept(Tk::kAsc)) {
          term.order = SortOrder::kAsc;
        } else if (accept(Tk::kDesc)) {
          term.order = SortOrder::kDesc;
        }
        if (accept(Tk::kNulls)) {
          if (accept(Tk::kFirst)) {
            term.nulls = NullsOrder::kFirst;
          } else if (accept(Tk::kLast)) {
            term.nulls = NullsOrder::kLast;
          } else {
            syntax_error();
            return false;
          }
        }
        sel->order_by.push_back(term);
      } while (accept(Tk::kComma));
    }
    if (accept(Tk::kLimit)) {
      const std::uint32_t start = prev_end_;
      ExprId first = expr(0);
      if (failed_) return false;
      ExprId second = kNoExpr;
      if (accept(Tk::kOffset)) {
        second = expr(0);
        sel->limit = first;
        sel->offset = second;
      } else if (accept(Tk::kComma)) {
        second = expr(0);
        sel->offset = first;
        sel->limit = second;
      } else {
        sel->limit = first;
      }
      if (failed_) return false;
      // SQLite's TK_LIMIT node counts towards the height limit.
      int h = node(first).height;
      if (second != kNoExpr) h = std::max(h, node(second).height);
      if (h + 1 > limits_.max_expression_depth) {
        fail(StatusCode::kLimitExceeded, "expression tree is too large", start);
        return false;
      }
    }
    if (at(Tk::kUnion) || at(Tk::kExcept) || at(Tk::kIntersect)) {
      unsupported("compound SELECT is not supported");
      return false;
    }
    return !failed_;
  }

  bool result_column(Select* sel) {
    ResultColumn column;
    if (accept(Tk::kStar)) {
      column.kind = ResultColumn::Kind::kStar;
      sel->columns.push_back(std::move(column));
      return !failed_;
    }
    // nm.* (CAST, RAISE and CURRENT_* are keywords where an expression
    // starts, never names).
    if (nm_here() && tok_.type != Tk::kCast && tok_.type != Tk::kRaise && tok_.type != Tk::kCtimeKw &&
        peek(1) == Tk::kDot && peek(2) == Tk::kStar) {
      column.kind = ResultColumn::Kind::kTableStar;
      column.alias = dequote(token_text());
      advance();
      advance();
      advance();
      sel->columns.push_back(std::move(column));
      return !failed_;
    }
    const std::uint32_t start = tok_.offset;
    column.expr = expr(0);
    if (failed_) return false;
    // The column's name is its text through the next token, trimmed.
    std::uint32_t end = tok_.offset;
    while (end > start && is_space_char(z_[end - 1])) --end;
    column.span = Span{start, end - start};
    if (accept(Tk::kAs)) {
      if (!name(&column.alias)) return false;
      column.has_alias = true;
    } else if (!failed_ && !tok_.end && is_ids(tok_.type)) {
      column.alias = dequote(token_text());
      column.has_alias = true;
      advance();
    }
    sel->columns.push_back(std::move(column));
    return !failed_;
  }

  void update() {
    advance();  // UPDATE
    st_->kind = StatementKind::kUpdate;
    Update& up = st_->update;
    if (at(Tk::kOr)) {
      unsupported("conflict clauses are not supported");
      return;
    }
    if (!target_table(&up.table)) return;
    if (at(Tk::kIndexed) || at(Tk::kNot)) {
      unsupported("INDEXED BY and NOT INDEXED are not supported");
      return;
    }
    if (!expect(Tk::kSet)) return;
    do {
      if (at(Tk::kLp)) {
        unsupported("row-value assignments are not supported");
        return;
      }
      Assignment a;
      if (!name(&a.column) || !expect(Tk::kEq)) return;
      a.value = expr(0);
      if (failed_) return;
      up.assignments.push_back(std::move(a));
      if (static_cast<std::int64_t>(up.assignments.size()) > limits_.max_columns) {
        fail(StatusCode::kError, "too many columns in set list", tok_.offset);
        return;
      }
    } while (accept(Tk::kComma));
    if (at(Tk::kFrom)) {
      unsupported("UPDATE ... FROM is not supported");
      return;
    }
    if (accept(Tk::kWhere)) {
      up.where = expr(0);
      if (failed_) return;
    }
    if (at(Tk::kReturning)) unsupported("RETURNING is not supported");
  }

  void del() {
    advance();  // DELETE
    st_->kind = StatementKind::kDelete;
    if (!expect(Tk::kFrom) || !target_table(&st_->del.table)) return;
    if (at(Tk::kIndexed) || at(Tk::kNot)) {
      unsupported("INDEXED BY and NOT INDEXED are not supported");
      return;
    }
    if (accept(Tk::kWhere)) {
      st_->del.where = expr(0);
      if (failed_) return;
    }
    if (at(Tk::kReturning)) unsupported("RETURNING is not supported");
  }

  std::string text_;
  const unsigned char* z_ = nullptr;
  ParseLimits limits_;
  ParseMode mode_ = ParseMode::kStatement;
  const FunctionRegistry* functions_ = nullptr;
  std::int64_t budget_ = 0;
  std::size_t scan_ = 0;
  Token tok_;
  Tk last_ = Tk::kIllegal;
  std::uint32_t prev_end_ = 0;
  Statement* st_ = nullptr;
  Status status_;
  std::size_t error_offset_ = 0;
  bool failed_ = false;
  int depth_ = 0;
  std::int32_t nvar_ = 0;

  const std::string& name_of(std::int64_t number) const {
    static const std::string kNone;
    const auto i = static_cast<std::size_t>(number - 1);
    return i < st_->parameter_names.size() ? st_->parameter_names[i] : kNone;
  }
  std::int64_t number_of(std::string_view name) const {
    const std::vector<std::string>& names = st_->parameter_names;
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (names[i] == name) return static_cast<std::int64_t>(i) + 1;
    }
    return 0;
  }
  void set_name(std::int64_t number, std::string_view name) {
    std::vector<std::string>& names = st_->parameter_names;
    const auto i = static_cast<std::size_t>(number - 1);
    if (names.size() <= i) names.resize(i + 1);
    names[i] = std::string(name);
  }
};

}  // namespace

ParseResult parse_statement(std::string_view sql, const ParseLimits& limits, ParseMode mode,
                            const FunctionRegistry* functions) {
  Parser parser(sql, limits, mode, functions);
  return parser.run();
}

}  // namespace sql
}  // namespace sqlio
