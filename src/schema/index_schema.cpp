#include "schema/index_schema.h"

#include "sql/parser.h"

namespace sqlite_mt {
namespace schemadef {
namespace {

const Status kNotCreateIndex(StatusCode::kError, "not a CREATE INDEX statement");
const Status kExpression(StatusCode::kUnsupported, "an index on an expression");
const Status kNoSuchColumn(StatusCode::kError, "no such column");
const Status kExplicitNulls(StatusCode::kError, "unsupported use of NULLS FIRST or NULLS LAST");

}  // namespace

IndexTerm index_term(const sql::Statement& statement, const sql::OrderingTerm& term, bool primary_key) {
  IndexTerm out;
  out.descending = term.order == sql::SortOrder::kDesc;
  out.explicit_nulls = term.nulls != sql::NullsOrder::kUndefined;
  sql::ExprId e = term.expr;
  int collates = 0;
  while (statement.exprs[static_cast<std::size_t>(e)].kind == sql::ExprKind::kCollate) {
    if (collates == 0) out.collation = statement.exprs[static_cast<std::size_t>(e)].text;
    ++collates;
    e = statement.exprs[static_cast<std::size_t>(e)].left;
  }
  const sql::Expr& target = statement.exprs[static_cast<std::size_t>(e)];
  // sqlite3StringToId turns a string into a name only as the whole term or
  // under one COLLATE; sqlite3AddPrimaryKey first skips every COLLATE.
  const bool string_names = primary_key || collates <= 1;
  if (target.kind == sql::ExprKind::kId || (target.kind == sql::ExprKind::kString && string_names)) {
    out.is_name = true;
    out.name = target.text;
    out.double_quoted = target.kind == sql::ExprKind::kId && target.quoted;
  }
  return out;
}

Result<IndexSchema> index_schema(std::string_view sql) {
  const sql::ParseResult parsed = sql::parse_statement(sql, sql::ParseLimits{}, sql::ParseMode::kSchema);
  if (!parsed.status.ok()) return parsed.status;
  if (!parsed.has_statement || parsed.statement.kind != sql::StatementKind::kCreateIndex) return kNotCreateIndex;
  const sql::CreateIndex& ci = parsed.statement.create_index;
  IndexSchema index;
  index.name = ci.index.name;
  index.table = ci.table;
  index.unique = ci.unique;
  index.partial = ci.where != sql::kNoExpr;
  for (const sql::OrderingTerm& term : ci.terms) index.terms.push_back(index_term(parsed.statement, term, false));
  return index;
}

Result<std::vector<KeyPart>> index_key(const IndexSchema& index, const TableSchema& table) {
  std::vector<KeyPart> key;
  for (const IndexTerm& term : index.terms) {
    if (term.explicit_nulls) return kExplicitNulls;  // sqlite3HasExplicitNulls
    if (!term.is_name) return kExpression;
    KeyPart part;
    const int column = table.find_column(term.name);
    if (column >= 0) {
      part.column = column;
      part.collation = table.columns[static_cast<std::size_t>(column)].collation;
    } else if (term.double_quoted) {
      return kExpression;  // a string, as SQLite reads an unknown double-quoted name
    } else {
      return kNoSuchColumn;
    }
    if (!term.collation.empty()) part.collation = term.collation;
    part.descending = term.descending;
    key.push_back(part);
  }
  return key;
}

}  // namespace schemadef
}  // namespace sqlite_mt
