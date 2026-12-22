// Table definitions from CREATE TABLE text (roadmap M4-4; docs/sql/spec.md
// §2.1, §3.2), compared with the pinned SQLite: SQLite creates each random
// table and stores its text in sqlite_schema; that text is parsed here and
// the result compared with what SQLite reports of the same table (PRAGMA
// table_xinfo for names, declared types, NOT NULL, defaults and generated
// columns; its indexes for the INTEGER PRIMARY KEY; sqlite_sequence for
// AUTOINCREMENT) and with how its columns store and compare values
// (affinity, collation).

#include "schema/table_schema.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace schemadef {
namespace {

using sql::Affinity;

class Sqlite {
 public:
  Sqlite() {
    if (sqlite3_open(":memory:", &db_) != SQLITE_OK) std::abort();
  }
  ~Sqlite() { sqlite3_close(db_); }
  Sqlite(const Sqlite&) = delete;
  Sqlite& operator=(const Sqlite&) = delete;

  bool exec(const std::string& sql) { return sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; }
  std::string error() const { return sqlite3_errmsg(db_); }

  // Rows as text, "NULL" for NULL.
  std::vector<std::vector<std::string>> query(const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    std::vector<std::vector<std::string>> rows;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
      ADD_FAILURE() << sql << ": " << error();
      return rows;
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      std::vector<std::string> row;
      for (int i = 0; i < sqlite3_column_count(stmt); ++i) {
        const auto* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, i));
        row.emplace_back(t != nullptr ? std::string(t, static_cast<std::size_t>(sqlite3_column_bytes(stmt, i)))
                                      : "NULL");
      }
      rows.push_back(std::move(row));
    }
    sqlite3_finalize(stmt);
    return rows;
  }

 private:
  sqlite3* db_ = nullptr;
};

std::string quote_name(const std::string& name) {
  std::string out = "\"";
  for (const char c : name) out += c == '"' ? std::string("\"\"") : std::string(1, c);
  return out + "\"";
}

// How SQLite stored '12' (text) and 12 (integer) into a column tells its
// affinity class: TEXT, BLOB, REAL, or NUMERIC/INTEGER (which store alike).
enum class StoreClass { kText, kBlob, kReal, kNumeric };

StoreClass class_of(Affinity a) {
  switch (a) {
    case Affinity::kText: return StoreClass::kText;
    case Affinity::kReal: return StoreClass::kReal;
    case Affinity::kNumeric:
    case Affinity::kInteger: return StoreClass::kNumeric;
    default: return StoreClass::kBlob;
  }
}

struct Checked {
  int compared = 0;
  int refused_by_both = 0;
};

// Creates `create` (a table named x) in SQLite and compares.
void check_table(const std::string& create, Checked* checked) {
  Sqlite db;
  const bool created = db.exec(create);
  if (!created) {
    // SQLite refuses it; nothing to compare (sqlite-mt may refuse too, or
    // not: some of SQLite's checks are the DDL's, M4-5).
    ++checked->refused_by_both;
    return;
  }
  const auto stored = db.query("SELECT sql FROM sqlite_schema WHERE name = 'x'");
  ASSERT_EQ(stored.size(), 1u) << create;
  const std::string sql = stored[0][0];
  const Result<TableSchema> ours = table_schema(sql);
  ASSERT_TRUE(ours.ok()) << ours.status().to_string() << ": " << sql;
  const TableSchema& table = ours.value();
  const auto info = db.query("SELECT name, type, \"notnull\", dflt_value IS NOT NULL, pk, hidden FROM pragma_table_xinfo('x')");
  ASSERT_EQ(info.size(), table.columns.size()) << sql;
  int pk_columns = 0;
  int pk_column = -1;
  for (std::size_t i = 0; i < info.size(); ++i) {
    const ColumnSchema& c = table.columns[i];
    EXPECT_EQ(c.name, info[i][0]) << sql;
    EXPECT_EQ(c.declared_type, info[i][1]) << "column " << c.name << ": " << sql;
    EXPECT_EQ(c.not_null ? "1" : "0", info[i][2]) << "column " << c.name << ": " << sql;
    EXPECT_EQ(c.has_default ? "1" : "0", info[i][3]) << "column " << c.name << ": " << sql;
    const char* hidden = c.generated == Generated::kVirtual ? "2" : c.generated == Generated::kStored ? "3" : "0";
    EXPECT_EQ(hidden, info[i][5]) << "column " << c.name << ": " << sql;
    if (info[i][4] != "0") {
      ++pk_columns;
      pk_column = static_cast<int>(i);
    }
  }
  // The INTEGER PRIMARY KEY: a one-column key with no index of its own.
  const auto pk_index = db.query("SELECT count(*) FROM pragma_index_list('x') WHERE origin = 'pk'");
  const int rowid_alias = (pk_columns == 1 && pk_index[0][0] == "0") ? pk_column : -1;
  EXPECT_EQ(table.rowid_alias, rowid_alias) << sql;
  EXPECT_EQ(table.has_primary_key, pk_columns > 0) << sql;
  const auto sequence = db.query("SELECT count(*) FROM sqlite_schema WHERE name = 'sqlite_sequence'");
  EXPECT_EQ(table.autoincrement, sequence[0][0] == "1") << sql;

  // Affinity and collation of each stored column, probed one at a time.
  for (std::size_t i = 0; i < table.columns.size(); ++i) {
    const ColumnSchema& c = table.columns[i];
    if (c.generated != Generated::kNo) continue;
    std::string others;  // NOT NULL columns need a value
    for (std::size_t j = 0; j < table.columns.size(); ++j) {
      if (j != i && table.columns[j].generated == Generated::kNo && table.columns[j].not_null) {
        others += ", " + quote_name(table.columns[j].name);
      }
    }
    const auto probe = [&](const std::string& value) -> std::string {
      db.exec("DELETE FROM x");
      std::string values = value;
      for (std::size_t j = 0; j < table.columns.size(); ++j) {
        if (j != i && table.columns[j].generated == Generated::kNo && table.columns[j].not_null) {
          values += j == static_cast<std::size_t>(table.rowid_alias) ? ", 7" : ", 'v'";
        }
      }
      if (!db.exec("INSERT INTO x (" + quote_name(c.name) + others + ") VALUES (" + values + ")")) return "?";
      const auto r = db.query("SELECT typeof(" + quote_name(c.name) + ") FROM x");
      return r.empty() ? "?" : r[0][0];
    };
    const std::string from_text = probe("'12'");
    const std::string from_integer = probe("12");
    if (from_text == "?" || from_integer == "?") continue;  // a constraint refused the probe
    StoreClass theirs = StoreClass::kBlob;
    if (from_text == "text") {
      theirs = from_integer == "text" ? StoreClass::kText : StoreClass::kBlob;
    } else if (from_text == "real") {
      theirs = StoreClass::kReal;
    } else {
      theirs = StoreClass::kNumeric;
    }
    EXPECT_EQ(class_of(c.affinity), theirs) << "column " << c.name << " (" << c.declared_type << "): " << sql;
    if (static_cast<int>(i) != table.rowid_alias) {
      db.exec("DELETE FROM x");
      std::string values = "'a'";
      for (std::size_t j = 0; j < table.columns.size(); ++j) {
        if (j != i && table.columns[j].generated == Generated::kNo && table.columns[j].not_null) {
          values += j == static_cast<std::size_t>(table.rowid_alias) ? ", 7" : ", 'v'";
        }
      }
      if (db.exec("INSERT INTO x (" + quote_name(c.name) + others + ") VALUES (" + values + ")")) {
        const auto r = db.query("SELECT " + quote_name(c.name) + " = 'A', " + quote_name(c.name) + " = 'a  ' FROM x");
        std::string collation = "BINARY";
        if (r[0][0] == "1") collation = "NOCASE";
        if (r[0][1] == "1") collation = "RTRIM";
        std::string ours_upper = c.collation;
        for (char& ch : ours_upper) ch = static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 'a' + 'A' : ch);
        EXPECT_EQ(ours_upper, collation) << "column " << c.name << ": " << sql;
      }
    }
  }
  ++checked->compared;
}

// --- Random tables -------------------------------------------------------------------------

class TableGenerator {
 public:
  explicit TableGenerator(std::uint64_t seed) : rng_(seed) {}

  std::string create() {
    const int n = 1 + static_cast<int>(rng_() % 5);
    bool pk_used = false;
    std::string s = pick({"CREATE TABLE x (", "CREATE TABLE \"x\"(", "create table x ( ", "CREATE TABLE IF NOT EXISTS x("});
    for (int i = 0; i < n; ++i) {
      if (i > 0) s += pick({", ", ",", " ,\n "});
      s += column(i, &pk_used);
    }
    if (!pk_used && rng_() % 3 == 0) {
      const std::string col = "c" + std::to_string(rng_() % static_cast<std::uint64_t>(n));
      s += ", PRIMARY KEY (";
      s += pick({col, "'" + col + "'", col + " COLLATE nocase", col + " DESC", col + ", c0"});
      s += pick({"", " AUTOINCREMENT"});
      s += ")";
    }
    if (!pk_used && rng_() % 8 == 0) {
      s += " /* c */ , CONSTRAINT pk PRIMARY KEY (c0)";
      pk_used = true;
    }
    if (rng_() % 4 == 0) {
      s += pick({", UNIQUE (c0)", ", CHECK (1)", ", CONSTRAINT k CHECK (c0 IS NOT 5)",
                 ", FOREIGN KEY (c0) REFERENCES u(y) ON DELETE CASCADE", ", UNIQUE (c0) CHECK (1)",
                 ", CHECK ((c0, 1) <> (1, 2))", ", CHECK (c0 GLOB 'x*' OR c0 IS NULL)",
                 ", FOREIGN KEY (c0) REFERENCES u MATCH FULL ON INSERT NO ACTION NOT DEFERRABLE"});
    }
    s += ")";
    switch (rng_() % 8) {
      case 0: s += " WITHOUT ROWID"; break;
      case 1: s += " STRICT"; break;
      case 2: s += " STRICT, WITHOUT ROWID"; break;
      default: break;
    }
    return s;
  }

 private:
  std::string column(int i, bool* pk_used) {
    std::string s = name(i);
    s += " " + type();
    const int constraints = static_cast<int>(rng_() % 3);
    for (int k = 0; k < constraints; ++k) {
      const std::uint64_t choice = rng_() % 13;
      if (choice == 0 && !*pk_used) {
        *pk_used = true;
        s += " PRIMARY KEY";
        s += pick({"", " ASC", " DESC"});
        s += pick({"", " AUTOINCREMENT", "", " ON CONFLICT ABORT"});
      } else if (choice == 1) {
        s += " NOT NULL";
      } else if (choice == 2) {
        s += " DEFAULT ";
        s += pick({"5", "'x'", "-1", "+2.5", "(1 + 1)", "CURRENT_TIMESTAMP", "foo", "TRUE", "NULL", "x'00'",
                   "(random())", "(CURRENT_TIME || 'x')", "(json('{}') -> '$')", "-0x10", "(abs(-1))"});
      } else if (choice == 3) {
        s += " COLLATE " + pick({"NOCASE", "rtrim", "BINARY", "\"NoCase\""});
      } else if (choice == 4) {
        s += " UNIQUE";
      } else if (choice == 5) {
        s += pick({" CHECK (1)", " /* c */ CHECK (typeof(1) GLOB 'i*')", " CHECK ((1, 2) = (1, 2))",
                   " CHECK (:p AND 0)"});
      } else if (choice == 6) {
        s += " REFERENCES u(y) ON UPDATE SET NULL";
      } else if (choice == 7) {
        s += " CONSTRAINT k" + std::to_string(i) + " NULL";
      } else if (choice == 8 && i > 0) {
        std::string g = name(i);
        g += " " + type();
        g += pick({" GENERATED ALWAYS AS (c0 + 1)", " AS (1) STORED", " AS (c0) VIRTUAL"});
        return g;
      } else if (choice == 9) {
        s += " DEFERRABLE INITIALLY DEFERRED";
      }
    }
    return s;
  }
  std::string name(int i) {
    const std::string base = "c" + std::to_string(i);
    switch (rng_() % 7) {
      case 5: return i == 0 ? base : pick({"key", "desc", "match", "generated", "replace", "glob", "no", "cascade"});
      case 0: return "\"" + base + "\"";
      case 1: return "[" + base + "]";
      case 2: return "`" + base + "`";
      case 6: return "\"\xC3\x89" + base + "\"";  // non-ASCII: no case folding
      default: return base;
    }
  }
  std::string type() {
    return pick({"", "INTEGER", "integer", "\"INTEGER\"", "'INTEGER'", "[INTEGER]", "INT", "BIGINT", "INTEGER(10)",
                 "VARCHAR(10)", "VARCHAR ( 10 , 2 )", "DOUBLE PRECISION", "FLOATING POINT", "BLOB", "TEXT", "text",
                 "CHARINT", "DECIMAL(10, -2)", "ANY", "any", "REAL", "NUMERIC", "DATETIME", "BOOLEAN",
                 "INT /* c */ EGER", "\"VAR\"\"CHAR\"", "\"a b\"", "BLOBINT", "nvarchar(5)", "CLOB", "x",
                 "generated", "INT generated always", "\xD1\x82\xD0\xB5\xD0\xBA\xD1\x81\xD1\x82"});
  }
  std::string pick(std::initializer_list<std::string> options) {
    const std::size_t i = rng_() % options.size();
    return *(options.begin() + static_cast<std::ptrdiff_t>(i));
  }

  std::mt19937_64 rng_;
};

TEST(TableSchemaTest, RandomTablesAreReadAsSqliteDefinesThem) {
  TableGenerator gen(51);
  Checked checked;
  for (int i = 0; i < 5000; ++i) check_table(gen.create(), &checked);
  EXPECT_GT(checked.compared, 2400);
}

TEST(TableSchemaTest, SqlitesRulesHold) {
  Checked checked;
  for (const char* create :
       {"CREATE TABLE x (a INTEGER PRIMARY KEY, b)", "CREATE TABLE x (a INTEGER PRIMARY KEY DESC, b)",
        "CREATE TABLE x (a INTEGER, b, PRIMARY KEY (a DESC))", "CREATE TABLE x (a \"INTEGER\" PRIMARY KEY)",
        "CREATE TABLE x (a INT PRIMARY KEY)", "CREATE TABLE x (a integer primary key autoincrement)",
        "CREATE TABLE x (a INTEGER, b INTEGER, PRIMARY KEY (a, b))", "CREATE TABLE x (a INTEGER, PRIMARY KEY ('a'))",
        "CREATE TABLE x (a INTEGER GENERATED ALWAYS, b)", "CREATE TABLE x (a VARCHAR(5) GENERATED ALWAYS AS (1), b)",
        "CREATE TABLE x (a, b DEFAULT (1), c TEXT COLLATE NOCASE COLLATE RTRIM)", "CREATE TABLE x (a 'TEXT', b ``)",
        // SQLite prohibits parameters in CHECK, but x AND 0 folds to 0 while
        // parsing, so these pass and their text is stored (found by the fuzzer).
        "CREATE TABLE x(a, b, c CHECK(:a AND 1_0 ISNULL AND 1_0 ISNULL ISNULL ISNULL ISNULL ISNULL))",
        "CREATE TABLE x(a, CHECK ((? IS NULL OR $v IS NOT @w) AND 0))"}) {
    check_table(create, &checked);
  }
  EXPECT_EQ(checked.compared, 14);
  EXPECT_EQ(table_schema("CREATE TABLE x (a, A)").status().code(), StatusCode::kError);
  EXPECT_EQ(table_schema("CREATE TABLE x (a PRIMARY KEY, b PRIMARY KEY)").status().code(), StatusCode::kError);
  EXPECT_EQ(table_schema("CREATE TABLE x (a PRIMARY KEY, b, PRIMARY KEY (b))").status().code(), StatusCode::kError);
  EXPECT_EQ(table_schema("CREATE TABLE x (a, b, PRIMARY KEY (a), PRIMARY KEY (b))").status().code(), StatusCode::kError);
  EXPECT_EQ(table_schema("CREATE TABLE x (a TEXT PRIMARY KEY AUTOINCREMENT)").status().code(), StatusCode::kError);
  EXPECT_EQ(table_schema("SELECT 1").status().code(), StatusCode::kError);
  EXPECT_EQ(table_schema("CREATE TABLE x (a INTEGER PRIMARY KEY AUTOINCREMENT) WITHOUT ROWID").status().code(),
            StatusCode::kError);
  {
    const TableSchema w = table_schema("CREATE TABLE x (a INTEGER PRIMARY KEY, b) WITHOUT ROWID").value();
    EXPECT_EQ(w.rowid_alias, -1);
    EXPECT_TRUE(w.columns[0].not_null);
    EXPECT_FALSE(w.columns[1].not_null);
    const TableSchema s = table_schema("CREATE TABLE x (a INTEGER PRIMARY KEY, b ANY, c TEXT, UNIQUE (c)) STRICT").value();
    EXPECT_EQ(s.rowid_alias, 0);
    EXPECT_FALSE(s.columns[0].not_null) << "the rowid is never NOT NULL";
    EXPECT_EQ(s.columns[1].affinity, sql::Affinity::kBlob) << "ANY in a STRICT table";
    const TableSchema k = table_schema("CREATE TABLE x (a TEXT, b INT, PRIMARY KEY (a, b)) STRICT").value();
    EXPECT_TRUE(k.columns[0].not_null);
    EXPECT_TRUE(k.columns[1].not_null);
    EXPECT_EQ(table_schema("CREATE TABLE x (a ANY)").value().columns[0].affinity, sql::Affinity::kNumeric);
  }
  EXPECT_EQ(table_schema("CREATE TABLE x AS SELECT 1").status().code(), StatusCode::kUnsupported);
  const TableSchema t = table_schema("CREATE TABLE x (\"A b\" INTEGER PRIMARY KEY, c) WITHOUT ROWID, STRICT").value();
  EXPECT_TRUE(t.without_rowid);
  EXPECT_TRUE(t.strict);
  EXPECT_EQ(t.find_column("a B"), 0);
  EXPECT_EQ(t.find_column("d"), -1);
}

}  // namespace
}  // namespace schemadef
}  // namespace sqlite_mt
