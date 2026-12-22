#include "conformance/sql_generator.h"

namespace sqlite_mt {
namespace conformance {
namespace {

const std::vector<std::string> kTypes = {"",        "INTEGER", "INT",        "REAL",     "DOUBLE",  "FLOAT", "TEXT",
                                         "VARCHAR(10)", "BLOB", "NUMERIC", "DECIMAL(5,2)", "BOOLEAN", "DATE",
                                         "CHARINT", "FLOATING POINT"};

const std::vector<std::string> kLiterals = {
    "NULL",  "0",      "1",        "-1",      "2",      "7",        "100",    "9223372036854775807",
    "-9223372036854775808",     "4611686018427387904",   "2.5",    "-0.5",   "0.1",    "1e308",
    "-1e308", "1.0",  "3.0e0",    "''",      "'abc'",  "'ABC'",    "'abc '", "' 12 '", "'12'",
    "'1e3'", "'0x10'", "'-7.5'",  "'a%b_c'", "x''",    "x'00ff'",  "x'31'",  "TRUE",   "FALSE"};

const std::vector<std::string> kBinary = {"+", "-", "*", "/", "%", "||", "&", "|", "<<", ">>",
                                          "<", "<=", ">", ">=", "=", "==", "!=", "<>", "IS", "IS NOT",
                                          "AND", "OR"};

const std::vector<std::string> kCastTypes = {"INTEGER", "REAL", "TEXT", "BLOB", "NUMERIC", "INT", "DOUBLE", "VARCHAR"};

const std::vector<std::string> kCollations = {"BINARY", "NOCASE", "RTRIM", "nocase"};

}  // namespace

SqlGenerator::SqlGenerator(std::uint64_t seed) : rng_(seed) {}

unsigned SqlGenerator::below(unsigned n) { return static_cast<unsigned>(rng_() % n); }
bool SqlGenerator::chance(unsigned percent) { return below(100) < percent; }
const std::string& SqlGenerator::pick(const std::vector<std::string>& options) {
  return options[below(static_cast<unsigned>(options.size()))];
}

std::string SqlGenerator::create(Table& t) {
  t.columns.clear();
  t.has_key = !chance(25);
  const unsigned count = 1 + below(4);
  for (unsigned i = 0; i < count; ++i) t.columns.push_back("c" + std::to_string(i));
  std::string s = "CREATE TABLE " + t.name + "(";
  bool key_as_table_constraint = false;
  if (t.has_key) {
    switch (below(6)) {
      case 0: s += "id INTEGER PRIMARY KEY ASC"; break;
      case 1: s += "id INTEGER PRIMARY KEY AUTOINCREMENT"; break;
      case 2:
        s += "id INTEGER";
        key_as_table_constraint = true;
        break;
      default: s += "id INTEGER PRIMARY KEY"; break;
    }
  }
  for (std::size_t i = 0; i < t.columns.size(); ++i) {
    if (t.has_key || i > 0) s += ", ";
    s += t.columns[i];
    const std::string& type = pick(kTypes);
    if (!type.empty()) s += " " + type;
  }
  if (key_as_table_constraint) s += chance(50) ? ", PRIMARY KEY(id)" : ", PRIMARY KEY(id DESC)";
  return s + ")";
}

std::vector<std::string> SqlGenerator::schema() {
  std::vector<std::string> out;
  const unsigned count = 1 + below(3);
  for (unsigned i = 0; i < count; ++i) {
    Table t;
    t.name = "t" + std::to_string(created_++);
    out.push_back(create(t));
    tables_.push_back(std::move(t));
  }
  return out;
}

const SqlGenerator::Table& SqlGenerator::table() { return tables_[below(static_cast<unsigned>(tables_.size()))]; }

std::string SqlGenerator::key_name(const Table& t) {
  if (!t.has_key) return pick({"rowid", "oid", "_rowid_"});
  return chance(80) ? std::string("id") : std::string("rowid");
}

std::string SqlGenerator::literal() {
  if (chance(3)) return pick({"0x1F", "0x7FFFFFFFFFFFFFFF", "-0x10", "0xFFFFFFFFFFFFFFFF"});  // hexadecimal
  return pick(kLiterals);
}

// A table name as written: bare, or in any of SQL's quotes.
std::string SqlGenerator::quoted(const std::string& name) {
  switch (below(8)) {
    case 0: return "\"" + name + "\"";
    case 1: return "[" + name + "]";
    case 2: return "`" + name + "`";
    default: return name;
  }
}

// A rowid that is never NULL: mostly small integers (so that rows collide),
// sometimes text or a real that converts, or one that does not.
std::string SqlGenerator::key_value() {
  switch (below(10)) {
    case 0: return "'" + std::to_string(below(20)) + "'";
    case 1: return std::to_string(below(20)) + ".0";
    case 2: return pick({"2.5", "'x'", "9223372036854775807", "-9223372036854775808", "x'31'"});
    default: {
      // Each draw in a statement of its own: the order of operands is
      // unspecified in C++17, and the workload must not depend on it.
      const unsigned n = below(30);
      const unsigned one = chance(10) ? 0 : 1;
      return std::to_string(n + one);
    }
  }
}

std::string SqlGenerator::column(const Table* t) {
  if (t == nullptr) return literal();
  const unsigned n = static_cast<unsigned>(t->columns.size());
  const unsigned i = below(n + 1);
  return i == n ? key_name(*t) : t->columns[i];
}

std::string SqlGenerator::expression(const Table* t, int depth) {
  if (depth <= 0 || chance(30)) return chance(50) ? column(t) : literal();
  switch (below(14)) {
    case 0: {
      std::string s = pick({"-", "+", "~", "NOT "});
      return s + expression(t, depth - 1);
    }
    case 1:
    case 2:
    case 3: {
      std::string s = "(" + expression(t, depth - 1);
      s += " " + pick(kBinary) + " ";
      return s + expression(t, depth - 1) + ")";
    }
    case 4: {
      std::string s = "(" + expression(t, depth - 1);
      s += chance(30) ? " NOT BETWEEN " : " BETWEEN ";
      s += expression(t, depth - 1);
      return s + " AND " + expression(t, depth - 1) + ")";
    }
    case 5: {
      std::string s = "(" + expression(t, depth - 1);
      s += chance(30) ? " NOT IN (" : " IN (";
      const unsigned n = below(5);
      for (unsigned i = 0; i < n; ++i) {
        if (i > 0) s += ", ";
        s += chance(70) ? literal() : expression(t, depth - 1);
      }
      return s + "))";
    }
    case 6: {
      std::string s = "(" + expression(t, depth - 1);
      return s + pick({" IS NULL)", " NOTNULL)", " ISNULL)", " IS NOT NULL)", " NOT NULL)"});
    }
    case 7: {
      std::string s = "(" + expression(t, depth - 1);
      s += chance(30) ? " NOT LIKE " : " LIKE ";
      s += pick({"'a%'", "'%b%'", "'_bc'", "'ABC'", "'%'", "''", "'1%'"});
      if (chance(20)) s += " ESCAPE '%'";
      return s + ")";
    }
    case 8: {
      std::string s = "CASE";
      if (chance(50)) s += " " + expression(t, depth - 1);
      const unsigned n = 1 + below(3);
      for (unsigned i = 0; i < n; ++i) {
        s += " WHEN " + expression(t, depth - 1);
        s += " THEN " + expression(t, depth - 1);
      }
      if (chance(60)) s += " ELSE " + expression(t, depth - 1);
      return s + " END";
    }
    case 9: {
      std::string s = "CAST(" + expression(t, depth - 1);
      return s + " AS " + pick(kCastTypes) + ")";
    }
    case 10: {
      // Under COLLATE a column, a literal or a function of a column, never
      // a constant holding a function: SQLite computes such a constant at
      // the statement's start in some places (spec §9), which sqlite-mt
      // does not model.
      std::string s = "(";
      if (t != nullptr && chance(40)) {
        s += pick({"upper(", "lower(", "abs(", "typeof(", "length("});
        s += column(t) + ")";
      } else {
        s += column(t);
      }
      return s + " COLLATE " + pick(kCollations) + ")";
    }
    case 11: {
      const std::string f = pick({"abs", "length", "lower", "upper", "typeof"});
      return f + "(" + expression(t, depth - 1) + ")";
    }
    case 12: {
      const std::string f = pick({"coalesce", "ifnull", "nullif", "round", "substr"});
      std::string s = f + "(" + expression(t, depth - 1);
      s += ", " + expression(t, depth - 1);
      if ((f == "coalesce" || f == "substr") && chance(50)) s += ", " + expression(t, depth - 1);
      return s + ")";
    }
    default: return column(t);
  }
}

std::string SqlGenerator::condition(const Table* t, int depth) {
  if (t != nullptr && chance(12)) {
    // A column held equal (or NULL) and something else, joined by AND: an
    // ORDER BY of that column then the rowid needs no sort.
    std::string s = t->columns[below(static_cast<unsigned>(t->columns.size()))];
    switch (below(5)) {
      case 0: s += " IS NULL"; break;
      case 1: s += " COLLATE " + pick(kCollations); s += " = " + literal(); break;
      case 2: s += " IS " + literal(); break;
      default: s += " = " + literal(); break;
    }
    if (chance(50)) s += " AND " + expression(t, depth - 1);
    return s;
  }
  if (t != nullptr && chance(25)) {
    // A rowid term the planner turns into a point or a range.
    std::string s = key_name(*t);
    switch (below(4)) {
      case 0:
        s += pick({" = ", " IS ", " COLLATE NOCASE = "});
        return s + key_value();
      case 1:
        s += pick({" < ", " <= ", " > ", " >= "});
        return s + key_value();
      case 2: {
        s += " BETWEEN " + key_value();
        return s + " AND " + key_value();
      }
      default: {
        s += " IN (" + key_value();
        return s + ", " + key_value() + ")";
      }
    }
  }
  return expression(t, depth);
}

std::string SqlGenerator::select() {
  if (chance(5)) return "SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY name";
  const bool from = chance(90);
  const Table* t = from ? &table() : nullptr;
  std::string s = "SELECT ";
  unsigned results = 0;
  std::vector<std::string> aliases;
  if (t != nullptr && chance(15)) {
    s += chance(50) ? "*" : t->name + ".*";
    results = static_cast<unsigned>(t->columns.size()) + (t->has_key ? 1 : 0);
  } else {
    results = 1 + below(4);
    for (unsigned i = 0; i < results; ++i) {
      if (i > 0) s += ", ";
      s += expression(t, 3);
      if (chance(20)) {
        aliases.push_back("r" + std::to_string(i));
        s += " AS " + aliases.back();
      }
    }
  }
  if (t != nullptr) {
    s += " FROM " + quoted(t->name);
    if (chance(70)) s += " WHERE " + condition(t, 3);
  }
  if (chance(t != nullptr ? 50 : 15)) s += order_by(t, results, aliases);
  return s;
}

// ORDER BY terms of every kind: expressions, columns, the rowid, result
// numbers and aliases, under COLLATE and NULLS; a LIMIT and an OFFSET.
// Without the rowid as a last term rows may tie, which both engines keep
// in the order they were read in.
std::string SqlGenerator::order_by(const Table* t, unsigned results, const std::vector<std::string>& aliases) {
  std::string s = " ORDER BY ";
  const unsigned terms = 1 + below(2);
  for (unsigned i = 0; i < terms; ++i) {
    if (i > 0) s += ", ";
    switch (below(6)) {
      case 0: s += std::to_string(1 + below(results)); break;
      case 1:
        if (!aliases.empty()) {
          s += aliases[below(static_cast<unsigned>(aliases.size()))];
          break;
        }
        s += expression(t, 2);
        break;
      case 2:
        if (t != nullptr) {
          s += key_name(*t);
          break;
        }
        s += expression(t, 2);
        break;
      default: s += expression(t, 2); break;
    }
    if (chance(25)) s += " COLLATE " + pick(kCollations);
    s += pick({"", " ASC", " DESC", " NULLS FIRST", " NULLS LAST", " DESC NULLS FIRST", " DESC NULLS LAST"});
  }
  if (t != nullptr && chance(60)) s += ", " + key_name(*t);
  if (chance(35)) {
    if (chance(20)) {  // LIMIT offset, count
      s += " LIMIT " + pick({"0", "1", "2", "-3"});
      return s + ", " + pick({"0", "1", "3", "-1"});
    }
    s += " LIMIT " + pick({"0", "1", "3", "-1", "'2'", "2.0", "NULL", "'x'", "(1 + 1)", "9223372036854775807"});
    if (chance(50)) s += " OFFSET " + pick({"0", "1", "2", "-3", "'1'", "9223372036854775807"});
  }
  return s;
}

std::string SqlGenerator::insert() {
  const Table& t = table();
  // Always with a column list naming the key: the generator's model of a
  // table can be ahead of the table (DDL it wrote that then rolled back),
  // and an INSERT without one could then leave a rowid to allocate, which
  // the engines do differently by design (spec §9).
  std::string s = "INSERT INTO " + quoted(t.name);  // each draw in a statement of its own
  s += "(" + key_name(t);
  for (const std::string& c : t.columns) s += ", " + c;
  s += ")";
  if (tables_.size() > 1 && chance(15)) {
    // From another table, with keys moved past its own.
    const Table& from = table();
    s += " SELECT " + key_name(from);
    s += " + " + std::to_string(below(50));
    for (std::size_t i = 0; i < t.columns.size(); ++i) s += ", " + expression(&from, 2);
    s += " FROM " + from.name;
    if (chance(50)) s += " WHERE " + condition(&from, 2);
    if (chance(30)) s += order_by(&from, static_cast<unsigned>(t.columns.size()) + 1, {});
    return s;
  }
  s += " VALUES ";
  const unsigned rows = 1 + below(3);
  for (unsigned r = 0; r < rows; ++r) {
    if (r > 0) s += ", ";
    s += "(" + key_value();
    for (std::size_t i = 0; i < t.columns.size(); ++i) s += ", " + (chance(80) ? literal() : expression(nullptr, 2));
    s += ")";
  }
  return s;
}

std::string SqlGenerator::update() {
  const Table& t = table();
  std::string s = "UPDATE " + t.name + " SET ";
  if (chance(15)) {
    s += key_name(t);
    s += " = " + key_name(t);
    s += pick({" + 1", " - 1", " + 100", " * 2"});
  } else {
    const unsigned n = 1 + below(2);
    for (unsigned i = 0; i < n; ++i) {
      if (i > 0) s += ", ";
      s += t.columns[below(static_cast<unsigned>(t.columns.size()))];
      s += " = " + expression(&t, 2);
    }
  }
  if (chance(70)) s += " WHERE " + condition(&t, 2);
  return s;
}

std::string SqlGenerator::remove() {
  const Table& t = table();
  std::string s = "DELETE FROM " + t.name;
  if (chance(85)) s += " WHERE " + condition(&t, 2);
  return s;
}

// A table dropped and created again (the same name, new columns), or
// created IF NOT EXISTS.
std::string SqlGenerator::ddl() {
  Table& t = tables_[below(static_cast<unsigned>(tables_.size()))];
  if (chance(50)) return "CREATE TABLE IF NOT EXISTS " + t.name + "(x)";
  // Both engines drop it; the next statement re-creates it.
  // Each draw in a statement of its own (operands of + are unsequenced).
  const std::string drop = chance(30) ? "DROP TABLE IF EXISTS " : "DROP TABLE ";
  return drop + t.name + ";" + create(t);
}

std::string SqlGenerator::dml() {
  const unsigned roll = below(88);
  if (roll < 30) return insert();
  if (roll < 42) return update();
  if (roll < 50) return remove();
  return select();
}

std::string SqlGenerator::statement() {
  const unsigned roll = below(100);
  if (roll < 30) return insert();
  if (roll < 42) return update();
  if (roll < 50) return remove();
  if (roll < 88) return select();
  if (roll < 96) {
    return pick({"BEGIN", "BEGIN IMMEDIATE", "BEGIN DEFERRED", "BEGIN EXCLUSIVE", "COMMIT", "END", "ROLLBACK",
                 "COMMIT", "ROLLBACK", "END TRANSACTION"});
  }
  return ddl();
}

}  // namespace conformance
}  // namespace sqlite_mt
