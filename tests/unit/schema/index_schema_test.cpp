// Index definitions from SQL text (module `schema`; the definition reader of
// M3-8b moved to the parser): SQLite creates random tables with PRIMARY KEY
// and UNIQUE constraints and random indexes, and what the stored texts give
// here must equal what SQLite built: the automatic indexes
// sqlite_autoindex_<table>_N in order, and every index's key columns,
// collations and DESC (PRAGMA index_list and index_xinfo).

#include "schema/index_schema.h"
#include "schema/table_schema.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cstdlib>
#include <random>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace schemadef {
namespace {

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
  std::vector<std::vector<std::string>> query(const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    std::vector<std::vector<std::string>> rows;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return rows;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      std::vector<std::string> row;
      for (int i = 0; i < sqlite3_column_count(stmt); ++i) {
        const auto* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, i));
        row.emplace_back(t != nullptr ? t : "NULL");
      }
      rows.push_back(std::move(row));
    }
    sqlite3_finalize(stmt);
    return rows;
  }

 private:
  sqlite3* db_ = nullptr;
};

// SQLite's key of index `name`: (cid, desc, collation) per key column.
std::vector<KeyPart> sqlite_key(Sqlite& db, const std::string& name) {
  std::vector<KeyPart> parts;
  for (const auto& row : db.query("PRAGMA index_xinfo(\"" + name + "\")")) {
    if (row[5] != "1") continue;  // the rowid at the end of the key
    KeyPart p;
    p.column = std::atoi(row[1].c_str());
    p.descending = row[3] == "1";
    p.collation = row[4];
    parts.push_back(p);
  }
  return parts;
}

// Puts `sql` into sqlite_schema as index `name` (on the root page of a real
// index, as SQLite requires) and reloads the schema, which SQLite reads as
// a stored schema: there an unknown name in double quotes is a string
// (db->init.busy), whatever SQLITE_DQS says. False if SQLite cannot load it.
bool load_stored_index(Sqlite& db, const std::string& name, const std::string& sql) {
  std::string quoted;
  for (const char c : sql) quoted += c == '\'' ? std::string("''") : std::string(1, c);
  if (!db.exec("CREATE INDEX placeholder ON t(c0)")) std::abort();
  const int version = std::atoi(db.query("PRAGMA schema_version").at(0).at(0).c_str());
  if (!db.exec("PRAGMA writable_schema=ON; UPDATE sqlite_schema SET name='" + name + "', sql='" + quoted +
               "' WHERE name='placeholder'; PRAGMA writable_schema=OFF; PRAGMA schema_version=" +
               std::to_string(version + 1))) {
    std::abort();
  }
  return db.exec("SELECT count(*) FROM sqlite_schema");
}

std::string show(const std::vector<KeyPart>& key) {
  std::string s;
  for (const KeyPart& p : key) {
    s += "(" + std::to_string(p.column) + " " + p.collation + (p.descending ? " DESC" : "") + ")";
  }
  return s;
}

bool same_key(const std::vector<KeyPart>& a, const std::vector<KeyPart>& b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (a[i].column != b[i].column || a[i].descending != b[i].descending || !same_name(a[i].collation, b[i].collation)) {
      return false;
    }
  }
  return true;
}

class Generator {
 public:
  explicit Generator(std::uint64_t seed) : rng_(seed) {}
  unsigned below(unsigned n) { return static_cast<unsigned>(rng_() % n); }
  const char* pick(const std::vector<const char*>& o) { return o[below(static_cast<unsigned>(o.size()))]; }

  std::string table(unsigned* columns) {
    *columns = 1 + below(4);
    std::string s = "CREATE TABLE t(";
    for (unsigned i = 0; i < *columns; ++i) {
      if (i > 0) s += ", ";
      s += "c" + std::to_string(i);
      s += pick({"", " INTEGER", " INT", " TEXT", " integer", " BLOB"});
      const unsigned constraints = below(3);
      for (unsigned k = 0; k < constraints; ++k) {
        s += pick({" PRIMARY KEY", " PRIMARY KEY DESC", " PRIMARY KEY ASC", " UNIQUE", " UNIQUE", " NOT NULL",
                   " COLLATE nocase", " COLLATE RTRIM", " COLLATE binary"});
      }
    }
    const unsigned table_constraints = below(3);
    for (unsigned k = 0; k < table_constraints; ++k) {
      s += below(3) == 0 ? ", PRIMARY KEY(" : ", UNIQUE(";
      const unsigned terms = 1 + below(3);
      for (unsigned t = 0; t < terms; ++t) {
        if (t > 0) s += ", ";
        s += pick({"", "'", "\""});
        const std::string quote = s.back() == '\'' ? "'" : (s.back() == '"' ? "\"" : "");
        s += "c" + std::to_string(below(*columns + (below(10) == 0 ? 1 : 0))) + quote;
        s += pick({"", "", " COLLATE NOCASE", " COLLATE rtrim", " COLLATE NOCASE COLLATE binary"});
        s += pick({"", "", " ASC", " DESC"});
        if (below(20) == 0) s += " NULLS LAST";
      }
      s += ")";
    }
    return s + ")";
  }

  std::string index(unsigned columns, int n) {
    std::string s = below(3) == 0 ? "CREATE UNIQUE INDEX i" : "CREATE INDEX i";
    s += std::to_string(n) + " ON t(";
    const unsigned terms = 1 + below(3);
    for (unsigned t = 0; t < terms; ++t) {
      if (t > 0) s += ", ";
      switch (below(8)) {
        case 0: s += "rowid"; break;
        case 1: s += "c0 + 1"; break;
        case 2: s += "'c" + std::to_string(below(columns)) + "'"; break;
        case 3: s += "\"c" + std::to_string(below(columns)) + "\""; break;
        case 4: s += "\"nosuch\""; break;
        default: s += "c" + std::to_string(below(columns)); break;
      }
      s += pick({"", "", " COLLATE nocase", " COLLATE RTRIM", " COLLATE \"binary\"", " COLLATE rtrim COLLATE nocase"});
      s += pick({"", "", " ASC", " DESC"});
      if (below(20) == 0) s += " NULLS FIRST";
    }
    s += ")";
    if (below(5) == 0) s += " WHERE c0 > 0";
    return s;
  }

 private:
  std::mt19937_64 rng_;
};

TEST(IndexSchemaTest, AutomaticAndExplicitIndexesAreSqlites) {
  int tables = 0, automatic = 0, explicit_indexes = 0, expressions = 0, loaded = 0;
  for (std::uint64_t seed = 1; seed <= 600; ++seed) {
    Generator gen(seed);
    Sqlite db;
    unsigned columns = 0;
    const std::string create = gen.table(&columns);
    if (!db.exec(create)) {
      // What SQLite refuses is refused here too, or its keys are known not to resolve.
      const Result<TableSchema> ours = table_schema(create);
      EXPECT_TRUE(!ours.ok() || !ours.value().keys_resolved) << create << "\n  SQLite: " << db.error();
      continue;
    }
    ++tables;
    const std::string stored = db.query("SELECT sql FROM sqlite_schema WHERE name = 't'").at(0).at(0);
    const Result<TableSchema> table = table_schema(stored);
    ASSERT_TRUE(table.ok()) << stored << ": " << table.status().to_string();
    EXPECT_TRUE(table.value().keys_resolved) << stored;
    // The automatic indexes, by number.
    std::vector<std::string> autos;
    for (const auto& row : db.query("PRAGMA index_list(t)")) {
      if (row[1].rfind("sqlite_autoindex_t_", 0) == 0) autos.push_back(row[1]);
    }
    ASSERT_EQ(autos.size(), table.value().automatic_indexes.size()) << stored;
    for (const std::string& name : autos) {
      const std::size_t n = std::stoul(name.substr(std::string("sqlite_autoindex_t_").size()));
      const std::vector<KeyPart>& ours = table.value().automatic_indexes.at(n - 1).parts;
      const std::vector<KeyPart> theirs = sqlite_key(db, name);
      EXPECT_TRUE(same_key(ours, theirs)) << stored << "\n  " << name << ": ours " << show(ours) << ", SQLite "
                                          << show(theirs);
      ++automatic;
    }
    // Random explicit indexes. One SQLite refuses to create (the oracle has
    // SQLITE_DQS=0) is also loaded as a stored schema in a database of its
    // own, where SQLite may read it after all.
    for (int i = 0; i < 3; ++i) {
      const std::string sql = gen.index(columns, i);
      const std::string name = "i" + std::to_string(i);
      Sqlite stored_db;
      Sqlite* where = &db;
      std::string text;
      if (db.exec(sql)) {
        text = db.query("SELECT sql FROM sqlite_schema WHERE name = '" + name + "'").at(0).at(0);
      } else {
        if (!stored_db.exec(stored)) std::abort();
        if (!load_stored_index(stored_db, name, sql)) {
          // SQLite cannot load it either: refused here too.
          const Result<IndexSchema> index = index_schema(sql);
          EXPECT_TRUE(!index.ok() || !index_key(index.value(), table.value()).ok()) << stored << "\n  " << sql;
          continue;
        }
        ++loaded;
        where = &stored_db;
        text = sql;
      }
      ++explicit_indexes;
      const Result<IndexSchema> index = index_schema(text);
      ASSERT_TRUE(index.ok()) << text << ": " << index.status().to_string();
      bool partial = false;
      bool unique = false;
      for (const auto& row : where->query("PRAGMA index_list(t)")) {
        if (row[1] == "i" + std::to_string(i)) {
          unique = row[2] == "1";
          partial = row[4] == "1";
        }
      }
      EXPECT_EQ(index.value().partial, partial) << text;
      EXPECT_EQ(index.value().unique, unique) << text;
      EXPECT_EQ(index.value().table, "t");
      const std::vector<KeyPart> theirs = sqlite_key(*where, name);
      bool expression = false;
      for (const KeyPart& p : theirs) expression = expression || p.column == -2;
      const Result<std::vector<KeyPart>> ours = index_key(index.value(), table.value());
      if (expression) {
        ++expressions;
        EXPECT_EQ(ours.status().code(), StatusCode::kUnsupported) << text;
        continue;
      }
      ASSERT_TRUE(ours.ok()) << text << ": " << ours.status().to_string();
      EXPECT_TRUE(same_key(ours.value(), theirs)) << stored << "\n  " << text << ": ours " << show(ours.value())
                                                  << ", SQLite " << show(theirs);
    }
  }
  std::cout << "[ index schema ] " << tables << " tables, " << automatic << " automatic indexes, " << explicit_indexes
            << " indexes (" << expressions << " on expressions, " << loaded << " loaded as stored schemas)\n";
  EXPECT_GT(automatic, 200);
  EXPECT_GT(explicit_indexes, 500);
  EXPECT_GT(expressions, 50);
}

// Terms the random test reaches rarely, resolved as sqlite3CreateIndex
// resolves them.
TEST(IndexSchemaTest, TermsResolveAsSqliteResolvesThem) {
  const Result<TableSchema> t = table_schema("CREATE TABLE t(a INTEGER PRIMARY KEY COLLATE NOCASE, b)");
  ASSERT_TRUE(t.ok());
  const auto key = [&](const char* sql) {
    const Result<IndexSchema> index = index_schema(sql);
    if (!index.ok()) std::abort();
    return index_key(index.value(), t.value());
  };
  // The alias column by its name has its collation.
  const Result<std::vector<KeyPart>> alias = key("CREATE INDEX i ON t(a)");
  ASSERT_TRUE(alias.ok());
  EXPECT_EQ(alias.value().at(0).column, 0);
  EXPECT_EQ(alias.value().at(0).collation, "NOCASE");
  // A rowid name is no column in an index (NC_IdxExpr): unquoted it is
  // refused, in double quotes it is the string 'rowid'.
  EXPECT_EQ(key("CREATE INDEX i ON t(rowid)").status().code(), StatusCode::kError);
  EXPECT_EQ(key("CREATE INDEX i ON t(\"rowid\")").status().code(), StatusCode::kUnsupported);
  // An unknown name in double quotes is a string, so the index is on an
  // expression; without quotes it is no such column.
  EXPECT_EQ(key("CREATE INDEX i ON t(\"zz\")").status().code(), StatusCode::kUnsupported);
  EXPECT_EQ(key("CREATE INDEX i ON t(zz)").status().code(), StatusCode::kError);
  // A string names a column under one COLLATE, not under two.
  const Result<std::vector<KeyPart>> one = key("CREATE INDEX i ON t('b' COLLATE nocase)");
  ASSERT_TRUE(one.ok());
  EXPECT_EQ(one.value().at(0).column, 1);
  EXPECT_EQ(key("CREATE INDEX i ON t('b' COLLATE nocase COLLATE binary)").status().code(),
            StatusCode::kUnsupported);
  EXPECT_EQ(key("CREATE INDEX i ON t(b NULLS FIRST)").status().code(), StatusCode::kError);
  // In a PRIMARY KEY every COLLATE is skipped first; UNIQUE is as an index.
  const Result<TableSchema> pk = table_schema("CREATE TABLE p(a, b, PRIMARY KEY('b' COLLATE rtrim COLLATE nocase))");
  ASSERT_TRUE(pk.ok());
  EXPECT_TRUE(pk.value().keys_resolved);
  ASSERT_EQ(pk.value().automatic_indexes.size(), 1u);
  EXPECT_EQ(pk.value().automatic_indexes[0].parts.at(0).column, 1);
  EXPECT_EQ(pk.value().automatic_indexes[0].parts.at(0).collation, "nocase");  // the outermost
  const Result<TableSchema> unique = table_schema("CREATE TABLE u(a, b, UNIQUE('b' COLLATE rtrim COLLATE nocase))");
  EXPECT_TRUE(!unique.ok() || !unique.value().keys_resolved);
  const Result<TableSchema> nulls = table_schema("CREATE TABLE n(a, b, PRIMARY KEY(b NULLS LAST))");
  EXPECT_TRUE(!nulls.ok() || !nulls.value().keys_resolved);
}

}  // namespace
}  // namespace schemadef
}  // namespace sqlite_mt
