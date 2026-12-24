#ifndef SQLIO_SQL_AST_H
#define SQLIO_SQL_AST_H

// The syntax tree of one SQL statement of the M4 subset (docs/sql/spec.md
// §1, §2; roadmap M4-3). Expressions keep SQLite's shapes (src/parse.y and
// expr.c build them so), since the shapes decide the expression height
// SQLite limits (sqlite3ExprCheckHeight) and some meanings: `x IN (c)` with
// one constant is `x = +c`, `x IS NULL` is ISNULL, a literal IS NULL is a
// constant, and unary plus folds into a following unary operator.
//
// Nodes live in one array and refer to each other by index, so a tree as
// tall as SQLite allows (1000) is built and freed without recursion.

#include "sql/lexer.h"

#include <cstdint>
#include <string>
#include <vector>

namespace sqlio {
namespace sql {

using ExprId = std::int32_t;
inline constexpr ExprId kNoExpr = -1;

// A range of the statement's text.
struct Span {
  std::uint32_t offset = 0;
  std::uint32_t length = 0;
};

enum class ExprKind : std::uint8_t {
  kInteger,   // `text` holds the literal (digits, or 0x... hexadecimal)
  kFloat,     // `text` holds the literal
  kString,    // `text` holds the value
  kBlob,      // `text` holds the hexadecimal digits
  kNull,
  kVariable,  // `number` is the parameter's number
  kId,        // a name: `text` (a column, the rowid, or TRUE/FALSE)
  kDot,       // left.right: two names (table.column) or a name and a kDot
  kCollate,   // left COLLATE `text`
  kCast,      // CAST(left AS type): `text` is the type name as written
  kFunction,  // `text`(list...); `star` for f(*)
  kUnary,     // op left: op is kMinus (TK_UMINUS), kPlus (TK_UPLUS), kNot, kBitnot
  kBinary,    // left op right
  kIs,        // left IS right
  kIsNot,     // left IS NOT right
  kIsNull,    // left ISNULL
  kNotNull,   // left NOTNULL
  kBetween,   // left BETWEEN list[0] AND list[1]
  kIn,        // left IN (list...)
  kCase,      // CASE [left] WHEN list[0] THEN list[1] ... [ELSE list[last]] END
  kLike,      // a function call like/glob/regexp/match(list...) written infix: `text` is the operator
  kVector,    // a row value (list...); only in schemas (ParseMode::kSchema)
};

struct Expr {
  ExprKind kind = ExprKind::kNull;
  Tk op = Tk::kIllegal;    // the operator of kUnary and kBinary
  bool star = false;          // f(*)
  bool has_function = false;  // SQLite's EP_HasFunc: a function call inside
  bool has_collate = false;   // SQLite's EP_Collate: a COLLATE inside
  bool is_true = false;       // SQLite's EP_IsTrue: an integer literal other than 0
  bool is_false = false;      // SQLite's EP_IsFalse: the integer literal 0
  bool folded = false;        // a constant SQLite put in place of an expression (op2 = 1)
  bool true_false = false;    // kId "true"/"false" that SQLite's constant test made a boolean
  bool quoted = false;        // kId written in quotes (SQLite's EP_Quoted)
  std::int32_t height = 1;  // SQLite's Expr.nHeight
  ExprId left = kNoExpr;
  ExprId right = kNoExpr;
  std::vector<ExprId> list;
  std::string text;
  std::int64_t number = 0;  // kVariable
  Span span;                // the expression's text, for names of result columns
};

enum class SortOrder : std::uint8_t { kUndefined, kAsc, kDesc };
enum class NullsOrder : std::uint8_t { kUndefined, kFirst, kLast };

// A table named in a statement: [schema.]name [AS alias].
struct TableName {
  std::string schema;  // empty without one
  std::string name;
  std::string alias;   // SELECT ... FROM t alias
  Span span;           // the name as written (schema included)
};

struct ResultColumn {
  enum class Kind : std::uint8_t { kExpr, kStar, kTableStar } kind = Kind::kExpr;
  ExprId expr = kNoExpr;
  std::string alias;        // kExpr: [AS] alias; kTableStar: the table
  bool has_alias = false;
  Span span;                // kExpr: the expression's text, as SQLite names the column
};

struct OrderingTerm {
  ExprId expr = kNoExpr;
  SortOrder order = SortOrder::kUndefined;
  NullsOrder nulls = NullsOrder::kUndefined;
};

struct Select {
  std::vector<ResultColumn> columns;
  bool has_from = false;
  TableName from;
  ExprId where = kNoExpr;
  std::vector<OrderingTerm> order_by;
  ExprId limit = kNoExpr;
  ExprId offset = kNoExpr;
};

// A column of CREATE TABLE with its constraints (parse.y's ccons). The
// parser records every constraint SQLite's grammar has; which of them a new
// table may use is the DDL's decision (M4-5), and schemas SQLite wrote may
// hold any.
enum class ConstraintKind : std::uint8_t { kPrimaryKey, kUnique, kCheck, kForeignKey };

struct ColumnDefinition {
  std::string name;
  Span type;  // the type name as written, "(n)" or "(n, m)" included; empty without one
  bool primary_key = false;        // PRIMARY KEY as a column constraint
  SortOrder primary_key_order = SortOrder::kUndefined;
  bool autoincrement = false;
  bool not_null = false;
  bool unique = false;
  // PRIMARY KEY and UNIQUE in the order written (each makes an automatic
  // index in that order, sqlite3CreateIndex).
  std::vector<ConstraintKind> keys;
  bool has_default = false;
  ExprId default_value = kNoExpr;  // DEFAULT term, -term, +term, (expr) or a name (a string); kNoExpr for (expr) in ParseMode::kSchema
  bool has_collation = false;
  std::string collation;
  std::vector<ExprId> checks;      // kNoExpr each in ParseMode::kSchema, which passes over them
  bool references = false;         // REFERENCES (a foreign key)
  bool generated = false;          // [GENERATED ALWAYS] AS (expr) [STORED|VIRTUAL]
  ExprId generated_value = kNoExpr;
  std::string generated_kind;      // the word after the expression, if any
  bool has_conflict_clause = false;  // ON CONFLICT on any of its constraints
  bool other_constraints = false;  // CONSTRAINT names, NULL, DEFERRABLE clauses
};


// A table constraint (parse.y's tcons).
struct TableConstraint {
  ConstraintKind kind = ConstraintKind::kPrimaryKey;
  std::vector<OrderingTerm> terms;   // PRIMARY KEY and UNIQUE: their sortlist
  ExprId check = kNoExpr;            // CHECK (kNoExpr in ParseMode::kSchema)
  std::vector<std::string> columns;  // FOREIGN KEY: its columns
  bool autoincrement = false;        // PRIMARY KEY (... AUTOINCREMENT)
  bool has_conflict_clause = false;
};

struct CreateTable {
  bool if_not_exists = false;
  TableName table;
  std::vector<ColumnDefinition> columns;
  std::vector<TableConstraint> constraints;
  bool without_rowid = false;  // table options
  bool strict = false;
  std::uint32_t text_begin = 0;  // the stored text runs from the name...
  std::uint32_t text_end = 0;    // ...through the closing parenthesis
};

struct DropTable {
  bool if_exists = false;
  TableName table;
};

struct Insert {
  TableName table;
  bool has_columns = false;
  std::vector<std::string> columns;
  enum class Source : std::uint8_t { kValues, kSelect, kDefaultValues } source = Source::kValues;
  std::vector<std::vector<ExprId>> rows;  // kValues
  Select select;                          // kSelect
};

struct Assignment {
  std::string column;
  ExprId value = kNoExpr;
};

struct Update {
  TableName table;
  std::vector<Assignment> assignments;
  ExprId where = kNoExpr;
};

struct Delete {
  TableName table;
  ExprId where = kNoExpr;
};

enum class TransactionMode : std::uint8_t { kDeferred, kImmediate, kExclusive };

// CREATE [UNIQUE] INDEX [IF NOT EXISTS] [schema.]name ON table (sortlist)
// [WHERE expr]: parsed in ParseMode::kSchema only (indexes come with M6).
struct CreateIndex {
  bool unique = false;
  bool if_not_exists = false;
  TableName index;   // the index's name (and schema)
  std::string table;
  std::vector<OrderingTerm> terms;
  ExprId where = kNoExpr;  // a partial index's WHERE
};

enum class StatementKind : std::uint8_t {
  kBegin,
  kCommit,
  kRollback,
  kCreateTable,
  kDropTable,
  kInsert,
  kSelect,
  kUpdate,
  kDelete,
  kCreateIndex,
};

struct Statement {
  StatementKind kind = StatementKind::kSelect;
  TransactionMode mode = TransactionMode::kDeferred;  // kBegin
  CreateTable create_table;
  CreateIndex create_index;
  DropTable drop_table;
  Insert insert;
  Select select;
  Update update;
  Delete del;
  std::vector<Expr> exprs;        // every expression node of the statement
  std::int32_t parameter_count = 0;  // the highest parameter number used
  // The name of each parameter number (index number - 1), as SQLite keeps
  // them (its VList): a number's first name (":a", "@a", "$a", "#a" or
  // "?NNN"); empty for a number given only by "?".
  std::vector<std::string> parameter_names;
};

}  // namespace sql
}  // namespace sqlio

#endif  // SQLIO_SQL_AST_H
