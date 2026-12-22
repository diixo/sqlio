// The parser of the M4 subset (docs/sql/spec.md §1, §2, §7; roadmap M4-3),
// classified against the pinned SQLite: a text SQLite rejects at parse time
// must be rejected; a text SQLite accepts (it prepares, or fails only on
// names, types or other later checks) must be a statement here or
// UNSUPPORTED, never a syntax error. Where both take a statement, the
// prepare tail must match. Texts come from a corpus, a generator over the
// grammar and random token edits of generated texts. Then the tree's
// shapes, which SQLite's height limit and some meanings depend on.

#include "sql/parser.h"

#include "support/sqlite_verdict.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace sql {
namespace {

// --- SQLite's verdict ----------------------------------------------------------------------

struct Verdict {
  bool parse_error = false;  // SQLite rejects the text itself
  bool inconclusive = false; // any other error: nothing known about the syntax
  bool prepared = false;     // SQLite made a statement
  std::size_t tail = 0;
  std::string message;
};

bool is_parse_error(const std::string& m) { return test_support::is_sqlite_parse_error(m); }

class Oracle {
 public:
  Oracle() {
    if (sqlite3_open(":memory:", &db_) != SQLITE_OK) std::abort();
    sqlite3_exec(db_, "CREATE TABLE t(a INTEGER PRIMARY KEY, b, c TEXT); CREATE TABLE u(x, y);", nullptr, nullptr,
                 nullptr);
  }
  ~Oracle() { sqlite3_close(db_); }
  Oracle(const Oracle&) = delete;
  Oracle& operator=(const Oracle&) = delete;

  Verdict judge(const std::string& text) {
    Verdict v;
    sqlite3_stmt* stmt = nullptr;
    const char* tail = nullptr;
    const int rc = sqlite3_prepare_v2(db_, text.c_str(), -1, &stmt, &tail);
    if (rc == SQLITE_OK) {
      v.prepared = stmt != nullptr;
      v.tail = static_cast<std::size_t>(tail - text.c_str());
    } else {
      v.message = sqlite3_errmsg(db_);
      v.parse_error = is_parse_error(v.message);
      v.inconclusive = !v.parse_error;
    }
    sqlite3_finalize(stmt);
    return v;
  }

 private:
  sqlite3* db_ = nullptr;
};

const char* code_name(StatusCode c) { return status_code_name(c); }

// Checks one text; returns false on a misclassification.
bool classify(Oracle& oracle, const std::string& text, int* accepted_both = nullptr) {
  const Verdict theirs = oracle.judge(text);
  const ParseResult ours = parse_statement(text);
  if (theirs.inconclusive) return true;
  if (theirs.parse_error) {
    EXPECT_FALSE(ours.status.ok()) << "SQLite rejects (" << theirs.message << "), we accept: " << text;
    return !ours.status.ok();
  }
  const StatusCode code = ours.status.code();
  // Our nesting limit is a documented difference.
  const std::string our_message = ours.status.message();
  const bool fine = ours.status.ok() || code == StatusCode::kUnsupported ||
                    (code == StatusCode::kLimitExceeded && our_message == "SQL nested too deeply");
  EXPECT_TRUE(fine) << "SQLite accepts (" << (theirs.message.empty() ? "ok" : theirs.message) << "), we say "
                    << code_name(code) << " " << ours.status.message() << " at " << ours.error_offset << ": "
                    << text;
  if (ours.status.ok() && theirs.message.empty()) {
    EXPECT_EQ(ours.has_statement, theirs.prepared) << text;
    if (ours.has_statement) {
      EXPECT_EQ(ours.tail, theirs.tail) << text;
    }
    if (accepted_both != nullptr) ++*accepted_both;
  }
  return fine;
}

// --- The corpus ------------------------------------------------------------------------------

const char* const kSubset[] = {
    "SELECT 1",
    "select 1 + 1;",
    "SELECT 1; SELECT 2",
    ";; SELECT 1",
    "SELECT * FROM t",
    "SELECT t.* FROM t",
    "SELECT a, b AS bee, c cee FROM t WHERE a > 1 ORDER BY b DESC NULLS LAST, c LIMIT 10 OFFSET 2",
    "SELECT a FROM t LIMIT 2, 3",
    "SELECT ALL a FROM main.t AS x",
    "SELECT a FROM t x WHERE x.a = 1",
    "SELECT \"a\", [b], `c` FROM \"t\"",
    "SELECT 'x'.a FROM t",
    "SELECT -1, +2, ~3, NOT 4, - - 5, + + 6",
    "SELECT 1 IS NULL, a ISNULL, a NOTNULL, a NOT NULL, a IS NOT NULL FROM t",
    "SELECT a IS b, a IS NOT b, a IS DISTINCT FROM b, a IS NOT DISTINCT FROM b FROM t",
    "SELECT a BETWEEN 1 AND 2, a NOT BETWEEN 1 AND 2 AND 3 FROM t",
    "SELECT a IN (1), a IN (1, 2), a NOT IN (), a IN () FROM t",
    "SELECT a LIKE 'x%', a NOT LIKE 'y' ESCAPE '\\' FROM t",
    "SELECT CAST(a AS INTEGER), CAST(a AS), CAST(a AS VARCHAR(10)), CAST(1 AS DECIMAL(5, -2)) FROM t",
    "SELECT CASE a WHEN 1 THEN 'one' WHEN 2 THEN 'two' ELSE 'many' END FROM t",
    "SELECT CASE WHEN a THEN 1 END FROM t",
    "SELECT abs(-1), length('x'), lower('A'), upper('a'), coalesce(NULL, 1), ifnull(NULL, 2)",
    "SELECT nullif(1, 1), typeof(1), substr('abc', 2), substring('abc', 1, 1), round(1.5), round(1.25, 1)",
    "SELECT abs(ALL -1)",
    "SELECT a COLLATE nocase, b COLLATE \"binary\" FROM t ORDER BY a COLLATE rtrim",
    "SELECT ?, ?1, ?2, ?",
    "SELECT 1_000, 0x1F, 0x1_F, 1.5e3, .5, 1e-3, x'00FF', NULL, 'a''b'",
    "SELECT true, false, rowid, oid, _rowid_ FROM t",
    "SELECT 1 desc, 2 replace, 3 'quoted' FROM t",
    "SELECT replace, left, glob, current, over, filter, window FROM t",
    "SELECT a || b, a & b, a | b, a << 1, a >> 1, a % 2, a / 2, a * 2 FROM t",
    "SELECT 1 /* comment */ FROM t -- end",
    "SELECT 0 AND a, a AND 0, 1 AND a FROM t",
    "INSERT INTO t VALUES (1, 'x', 'y')",
    "INSERT INTO t (a, b) VALUES (1, 2), (3, 4)",
    "INSERT INTO main.t DEFAULT VALUES",
    "INSERT INTO t SELECT a, b, c FROM t WHERE a > 0",
    "UPDATE t SET b = 1, c = c || 'x' WHERE a = 1",
    "UPDATE t SET b = NULL",
    "DELETE FROM t WHERE a IS NULL",
    "DELETE FROM t",
    "CREATE TABLE x (a INTEGER PRIMARY KEY, b TEXT, c)",
    "CREATE TABLE IF NOT EXISTS main.x (a INTEGER PRIMARY KEY AUTOINCREMENT, \"b c\" VARCHAR(10, 2))",
    "CREATE TABLE x (a, b, PRIMARY KEY (a DESC))",
    "CREATE TABLE x (a INTEGER, PRIMARY KEY ('a' COLLATE nocase AUTOINCREMENT))",
    "CREATE TABLE x (a INTEGER PRIMARY KEY DESC, key, replace NULLS)",
    "CREATE TABLE x (a always, b KEY, c generated, d INT GENERATED ALWAYS)",
    "DROP TABLE x",
    "DROP TABLE IF EXISTS main.x",
    "BEGIN",
    "BEGIN DEFERRED TRANSACTION",
    "BEGIN IMMEDIATE",
    "BEGIN EXCLUSIVE TRANSACTION name",
    "COMMIT",
    "END TRANSACTION",
    "ROLLBACK",
    "ROLLBACK TRANSACTION x",
    "",
    "  ;  ",
    "-- only a comment",
};

const char* const kOther[] = {
    // Outside the subset (SQLite accepts the syntax).
    "SELECT DISTINCT a FROM t", "SELECT a FROM t, u", "SELECT a FROM t JOIN u ON 1",
    "SELECT a FROM t GROUP BY a", "SELECT count(*) FROM t", "SELECT (SELECT 1)", "SELECT 1 UNION SELECT 2",
    "WITH x AS (SELECT 1) SELECT * FROM x", "VALUES (1)", "SELECT :a", "SELECT @a", "SELECT $a",
    "SELECT hex(1)", "SELECT a -> 'x' FROM t", "SELECT a GLOB 'x' FROM t", "SELECT (1, 2)",
    "SELECT EXISTS (SELECT 1)", "SELECT a IN (SELECT 1) FROM t", "SELECT a IN t FROM t",
    "SELECT abs(DISTINCT a) FROM t", "SELECT current_time", "INSERT OR REPLACE INTO t VALUES (1, 2, 3)",
    "REPLACE INTO t VALUES (1, 2, 3)", "INSERT INTO t VALUES (1, 2, 3) RETURNING *",
    "INSERT INTO t AS x VALUES (1, 2, 3)", "UPDATE t SET (b, c) = (1, 2)", "UPDATE OR IGNORE t SET b = 1",
    "DELETE FROM t RETURNING a", "CREATE TEMP TABLE x (a)", "CREATE TABLE x AS SELECT 1",
    "CREATE TABLE x (a NOT NULL)", "CREATE TABLE x (a DEFAULT 1)", "CREATE TABLE x (a UNIQUE)",
    "CREATE TABLE x (a, UNIQUE (a))", "CREATE TABLE x (a) WITHOUT ROWID", "CREATE TABLE x (a) STRICT",
    "CREATE INDEX i ON t (a)", "CREATE VIEW v AS SELECT 1", "DROP INDEX i", "SAVEPOINT x", "RELEASE x",
    "ROLLBACK TO x", "PRAGMA foo", "EXPLAIN SELECT 1", "VACUUM", "ALTER TABLE t ADD COLUMN z",
    "ATTACH 'x' AS y", "SELECT a FROM t WINDOW w AS (ORDER BY a)", "SELECT abs(a) OVER () FROM t",
    "SELECT abs(a) FILTER (WHERE 1) FROM t", "SELECT abs(a) OVER w FROM t",
    "CREATE TABLE x (a VARCHAR(5) GENERATED ALWAYS AS (1))", "CREATE TABLE x (b, a VARCHAR(5) GENERATED ALWAYS AS (1))",
    "CREATE TABLE x (b, a INTEGER PRIMARY KEY GENERATED ALWAYS AS (1))", "CREATE TABLE x (a INTEGER PRIMARY KEY GENERATED ALWAYS AS (1))",
    "SELECT 1 IN (\"true\")", "SELECT a IN (coalesce(1)) FROM t", "CREATE TABLE x (a PRIMARY KEY ON CONFLICT FAIL)",
    // SQLite rejects.
    "SELECT", "SELECT 1 +", "SELECT * FROM", "SELECT 1 FROM t WHERE", "SELECT (1", "SELECT 1)", "SELECT a b c",
    "SELECT cast FROM t", "SELECT raise FROM t", "SELECT cast.* FROM t", "SELECT raise.* FROM t",
    "SELECT current_date.* FROM t",
    // A name holding the words of a parse error ("no such column: ...").
    "SELECT\"+aunrecognized tokenaa\"U", "SELECT \"near \"\"x\"\": syntax error\" FROM t",
    // SQLite stops at a non-constant DEFAULT (found by the fuzzer).
    "CREATE TABLE DESC ( b DEFAULT ( IF IN ( count ) + TEXT IN ( count ) ) ) )",
    // SQLite stops at the unknown collation; the rest is never parsed.
    "CREATE TABLE coalesce ( GENERATED RAISE END RAISE abs /*c*/ , /*c*/ TEXT COLLATE /*c*/ VARCHAR , COMMIT TEMP VARCHAR JOIN", "SELECT 1 left", "SELECT 1 NOT 2", "SELECT 123abc",
    "SELECT 1__0", "SELECT 1_", "SELECT ?0", "SELECT ?32767", "SELECT ?99999999999999999999", "SELECT #1",
    "SELECT 'unterminated", "SELECT x'0'", "SELECT a BETWEEN 1 FROM t", "SELECT a BETWEEN 1 OR 2 AND 3",
    "SELECT a LIKE b ESCAPE c ESCAPE d", "SELECT CASE END", "SELECT CASE 1 END", "SELECT CAST(1)",
    "SELECT abs(1", "SELECT abs(1,)", "INSERT INTO t VALUES (1), (1, 2)", "INSERT INTO t",
    "INSERT t VALUES (1)", "UPDATE t", "UPDATE t SET", "DELETE t", "CREATE TABLE x", "CREATE TABLE x ()",
    "CREATE TABLE if (a)", "CREATE TABLE x (a VARCHAR(1_0))",
    "DROP TABLE", "BEGIN foo", "COMMIT TRANSACTION a b", "SELECT 1 FROM t ORDER a", "SELECT 1 LIMIT",
    "SELECT a FROM t ORDER BY a NULLS", "SELECT !", "SELECT 1 FROM t AS", "SELECT a IS DISTINCT b FROM t",
    "SELECT a. FROM t", "SELECT t.a.b.c.d FROM t", "SELECT 1 COLLATE", "SELECT 1 COLLATE 2",
    "SELECT * FROM t LIMIT 1 OFFSET", "UPDATE t SET b = 1 ORDER BY a", "DELETE FROM t LIMIT 1",
};

TEST(SqlParserTest, CorpusIsClassifiedAsSqliteClassifiesIt) {
  Oracle oracle;
  for (const char* text : kSubset) {
    classify(oracle, text);
    const ParseResult ours = parse_statement(text);
    EXPECT_TRUE(ours.status.ok()) << ours.status.to_string() << " at " << ours.error_offset << ": " << text;
  }
  for (const char* text : kOther) classify(oracle, text);
}

// --- Generated texts -----------------------------------------------------------------------

class Generator {
 public:
  explicit Generator(std::uint64_t seed) : rng_(seed) {}

  // Every part is drawn in its own statement, so a seed gives the same
  // texts on every compiler.
  std::string statement() {
    switch (rng_() % 10) {
      case 0: {
        std::string s = "INSERT INTO t " + maybe("(a, b) ") + "VALUES (";
        s += expr(2);
        s += ", ";
        s += expr(2);
        return s + ")";
      }
      case 1: {
        std::string s = "UPDATE t SET b = " + expr(3);
        s += maybe(" WHERE " + expr(3));
        return s;
      }
      case 2: return "DELETE FROM t" + maybe(" WHERE " + expr(3));
      case 3: {
        std::string s = "CREATE TABLE " + name();
        s += " (" + name();
        s += " " + type();
        s += maybe(" PRIMARY KEY");
        s += ", " + name();
        s += " " + type();
        return s + ")";
      }
      case 4: return pick({"BEGIN", "COMMIT", "ROLLBACK", "END", "BEGIN IMMEDIATE", "DROP TABLE x"});
      default: return select();
    }
  }

  std::string select() {
    std::string s = "SELECT " + maybe("ALL ");
    s += result_column();
    for (int i = static_cast<int>(rng_() % 3); i > 0; --i) s += ", " + result_column();
    if (rng_() % 2) s += " FROM t" + maybe(" AS x");
    if (rng_() % 2) s += " WHERE " + expr(4);
    if (rng_() % 3 == 0) {
      s += " ORDER BY " + expr(2);
      s += pick({"", " ASC", " DESC", " DESC NULLS FIRST"});
    }
    if (rng_() % 4 == 0) {
      s += " LIMIT " + expr(1);
      s += pick({"", " OFFSET 1", ", 2"});
    }
    return s;
  }

  std::string expr(int depth) {
    if (depth <= 0 || rng_() % 4 == 0) return primary();
    const int d = depth - 1;
    std::string s;
    switch (rng_() % 16) {
      case 0:
        s = expr(d);
        s += " " + binary_op();
        s += " " + expr(d);
        return s;
      case 1:
        s = pick({"-", "+", "~", "NOT "});
        return s + expr(d);
      case 2: return "(" + expr(d) + ")";
      case 3:
        s = expr(d);
        return s + pick({" IS NULL", " ISNULL", " NOTNULL", " NOT NULL", " IS NOT NULL"});
      case 4:
        s = expr(d);
        s += pick({" IS ", " IS NOT ", " IS DISTINCT FROM ", " IS NOT DISTINCT FROM "});
        return s + expr(d);
      case 5:
        s = expr(d);
        s += pick({" BETWEEN ", " NOT BETWEEN "});
        s += expr(d);
        s += " AND ";
        return s + expr(d);
      case 6: {
        s = expr(d);
        s += pick({" IN (", " NOT IN ("});
        const int n = static_cast<int>(rng_() % 3);
        for (int i = 0; i < n; ++i) {
          if (i > 0) s += ", ";
          s += expr(d);
        }
        return s + ")";
      }
      case 7:
        s = expr(d);
        s += pick({" LIKE ", " NOT LIKE "});
        s += expr(d);
        return s + maybe(" ESCAPE " + expr(d));
      case 8:
        s = "CAST(" + expr(d);
        return s + " AS " + type() + ")";
      case 9:
        s = "CASE " + maybe(expr(d) + " ");
        s += "WHEN " + expr(d);
        s += " THEN " + expr(d);
        s += maybe(" ELSE " + expr(d));
        return s + " END";
      case 10:
        s = pick({"abs(", "length(", "upper(", "typeof("});
        return s + expr(d) + ")";
      case 11:
        s = pick({"coalesce(", "ifnull(", "nullif(", "substr("});
        s += expr(d);
        s += ", " + expr(d);
        return s + ")";
      case 12:
        s = expr(d);
        return s + " COLLATE " + pick({"nocase", "binary", "rtrim", "\"x\""});
      case 13:
        s = expr(d);
        return s + " AND " + expr(d);
      case 14:
        s = expr(d);
        return s + " OR " + expr(d);
      default:
        s = expr(d);
        s += " " + pick({"=", "==", "<>", "!=", "<", "<=", ">", ">="});
        return s + " " + expr(d);
    }
  }

  // Edits a text by tokens: delete, duplicate, swap or insert.
  std::string mutate(const std::string& text) {
    std::vector<std::string> tokens;
    const auto* z = reinterpret_cast<const unsigned char*>(text.c_str());
    for (;;) {
      Tk type = Tk::kSpace;
      const std::size_t n = get_token(z, &type);
      if (n == 0) break;
      if (type != Tk::kSpace) tokens.emplace_back(reinterpret_cast<const char*>(z), n);
      z += n;
    }
    static const char* const kPool[] = {"(", ")", ",", "NOT", "AND", "OR", "IS", "NULL", "IN", "BETWEEN", "LIKE",
                                        "ESCAPE", "AS", "FROM", "WHERE", "SELECT", "*", "+", "-", "=", "COLLATE",
                                        "CASE", "WHEN", "THEN", "ELSE", "END", "CAST", "DISTINCT", "ON", "1", "a",
                                        "'s'", "?", ".", "ORDER", "BY", "LIMIT", "OFFSET", "DESC", "NULLS", "FIRST",
                                        "replace", "key", "left", "INDEXED", "VALUES", ";", "||", "~", "TRUE"};
    const int edits = 1 + static_cast<int>(rng_() % 3);
    for (int e = 0; e < edits && !tokens.empty(); ++e) {
      const std::size_t i = rng_() % tokens.size();
      switch (rng_() % 4) {
        case 0: tokens.erase(tokens.begin() + static_cast<std::ptrdiff_t>(i)); break;
        case 1: tokens.insert(tokens.begin() + static_cast<std::ptrdiff_t>(i), tokens[i]); break;
        case 2:
          if (i + 1 < tokens.size()) std::swap(tokens[i], tokens[i + 1]);
          break;
        default:
          tokens.insert(tokens.begin() + static_cast<std::ptrdiff_t>(i), kPool[rng_() % (sizeof kPool / sizeof kPool[0])]);
      }
    }
    std::string out;
    for (const std::string& t : tokens) out += (out.empty() ? "" : " ") + t;
    return out;
  }

 private:
  std::string pick(std::initializer_list<const char*> options) {
    const std::size_t i = rng_() % options.size();
    return *(options.begin() + static_cast<std::ptrdiff_t>(i));
  }
  std::string maybe(const std::string& s) { return rng_() % 2 ? s : std::string(); }
  std::string binary_op() {
    return pick({"+", "-", "*", "/", "%", "||", "&", "|", "<<", ">>", "=", "<", ">=", "<>", "AND", "OR", "IS"});
  }
  std::string name() { return pick({"a", "b", "x", "\"q\"", "[s]", "replace", "key", "desc", "left", "rowid"}); }
  std::string type() {
    return pick({"", "INTEGER", "TEXT", "VARCHAR(10)", "DOUBLE PRECISION", "INT", "NUMERIC(5, 2)", "key", "\"T\""});
  }
  std::string result_column() {
    std::string s;
    switch (rng_() % 6) {
      case 0: return "*";
      case 1:
        s = expr(3);
        return s + " AS " + name();
      case 2:
        s = expr(3);
        return s + " " + name();
      default: return expr(3);
    }
  }
  std::string primary() {
    return pick({"1", "0", "-1", "1.5", "'s'", "x'0A'", "NULL", "a", "b", "t.a", "x.b", "?", "?2", "TRUE", "false",
                 "1_000", "0x10", "rowid", "\"a\"", "replace", "key", "current", "glob", "''"});
  }

  std::mt19937_64 rng_;
};

TEST(SqlParserTest, GeneratedTextsAreClassifiedAsSqliteClassifiesThem) {
  Oracle oracle;
  Generator gen(41);
  int accepted_both = 0;
  int failures = 0;
  for (int i = 0; i < 40000 && failures < 20; ++i) {
    const std::string text = gen.statement();
    if (!classify(oracle, text, &accepted_both)) ++failures;
    if (!classify(oracle, gen.mutate(text))) ++failures;
  }
  EXPECT_GT(accepted_both, 10000) << "too few texts both engines take";
}

// --- Limits ----------------------------------------------------------------------------------

TEST(SqlParserTest, ExpressionHeightIsSqlites) {
  Oracle oracle;
  // Shapes that grow SQLite's nHeight without nesting: left-deep chains,
  // COLLATE chains, unary operators under a parenthesis each.
  for (int n : {998, 999, 1000, 1001}) {
    std::string chain = "SELECT 1";
    for (int i = 0; i < n; ++i) chain += "+1";
    classify(oracle, chain);
    std::string collate = "SELECT 1";
    for (int i = 0; i < n; ++i) collate += " COLLATE x";
    classify(oracle, collate);
    std::string where = "SELECT a FROM t WHERE a";
    for (int i = 0; i < n; ++i) where += " AND a";
    classify(oracle, where);
    std::string dotted = "SELECT t.a";
    for (int i = 0; i < n; ++i) dotted += " || t.a";
    classify(oracle, dotted);
    std::string limit = "SELECT 1 LIMIT 1";  // SQLite's TK_LIMIT node adds one
    for (int i = 0; i < n; ++i) limit += "+1";
    classify(oracle, limit);
    std::string sum = "1";  // a left-deep chain of height n
    for (int i = 1; i < n; ++i) sum += "+1";
    for (const std::string& shape :
         {"SELECT CAST(" + sum + " AS INT) FROM t", "SELECT abs(" + sum + ")", "SELECT CASE WHEN " + sum + " THEN 1 END",
          "SELECT 1 BETWEEN " + sum + " AND 2", "SELECT 1 IN (2, " + sum + ")", "SELECT 'a' LIKE " + sum,
          "SELECT " + sum + " COLLATE x", "SELECT -(" + sum + ")"}) {
      classify(oracle, shape);
    }
    std::string zeros = "SELECT 0";  // 0 AND ... folds into the constant 0 at every step
    for (int i = 0; i < n; ++i) zeros += " AND a";
    classify(oracle, zeros);
  }
}

TEST(SqlParserTest, NestingWithinOurLimitIsWithinSqlites) {
  Oracle oracle;
  ParseLimits limits;
  for (int n : {1, 50, 150, 190}) {
    std::string parens = "SELECT " + std::string(static_cast<std::size_t>(n), '(') + "1" +
                         std::string(static_cast<std::size_t>(n), ')');
    std::string minus = "SELECT ";
    for (int i = 0; i < n; ++i) minus += "- ";
    minus += "1";
    std::string calls;
    for (int i = 0; i < n / 2; ++i) calls += "abs(1, ";
    calls = "SELECT " + calls + "1" + std::string(static_cast<std::size_t>(n / 2), ')');
    for (const std::string& text : {parens, minus}) {
      EXPECT_TRUE(parse_statement(text, limits).status.ok()) << text.substr(0, 40);
      EXPECT_FALSE(oracle.judge(text).parse_error) << text.substr(0, 40);
    }
    classify(oracle, calls);
  }
  const std::string deep = "SELECT " + std::string(400, '(') + "1" + std::string(400, ')');
  const ParseResult r = parse_statement(deep, limits);
  EXPECT_EQ(r.status.code(), StatusCode::kLimitExceeded);
  EXPECT_FALSE(oracle.judge(deep).parse_error) << "SQLite takes it: a documented difference";
  ParseLimits raised;
  raised.max_nesting = 100000;  // lowered to kMaxNesting, so recursion stays bounded
  EXPECT_EQ(parse_statement(deep, raised).status.code(), StatusCode::kLimitExceeded);
}

TEST(SqlParserTest, ParametersAndArgumentsAreLimitedAsSqlite) {
  Oracle oracle;
  for (const int n : {2000, 2001}) {
    std::string update = "UPDATE t SET b = 1";
    for (int i = 1; i < n; ++i) update += ", b = 1";
    classify(oracle, update);
  }
  for (const char* text : {"SELECT ?32766", "SELECT ?32767", "SELECT ?0", "SELECT ?1, ?32766, ?"}) {
    classify(oracle, text);
  }
  std::string args = "SELECT coalesce(1";
  for (int i = 1; i < 1000; ++i) args += ", 1";
  classify(oracle, args + ")");
  classify(oracle, args + ", 1)");
  EXPECT_EQ(parse_statement("SELECT ?5, ?").statement.parameter_count, 6);
}

TEST(SqlParserTest, SqlLengthIsLimitedAsSqlite) {
  ParseLimits limits;
  limits.max_sql_length = 20;
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  // SQLite reads its schema through the same limit: load it first.
  ASSERT_EQ(sqlite3_exec(db, "SELECT 1", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 20);
  for (const char* text : {"SELECT 1234567890123", "SELECT 12345678901234", "SELECT 1; SELECT 1234567890123456789",
                           "    ;;;; SELECT 123456", "SELECT 1  ;", "SELECT 123456789012;", "/* comment  */ SELECT 1",
                           "SELECT 1 /* a comment that is long */"}) {
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, text, -1, &stmt, nullptr);
    sqlite3_finalize(stmt);
    const ParseResult ours = parse_statement(text, limits);
    EXPECT_EQ(rc == SQLITE_TOOBIG, ours.status.code() == StatusCode::kLimitExceeded) << text;
    EXPECT_EQ(rc == SQLITE_OK, ours.status.ok()) << text;
  }
  sqlite3_close(db);
  EXPECT_TRUE(parse_statement("SELECT 1234567890123", limits).status.ok());
  EXPECT_EQ(parse_statement("SELECT 12345678901234", limits).status.code(), StatusCode::kLimitExceeded);
  // Only the first statement counts, with what precedes it.
  EXPECT_TRUE(parse_statement("SELECT 1; SELECT 1234567890123456789", limits).status.ok());
  EXPECT_EQ(parse_statement("    ;;;; SELECT 123456", limits).status.code(), StatusCode::kLimitExceeded);
}

// --- Shapes ----------------------------------------------------------------------------------

const Expr& root(const ParseResult& r) {
  return r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns.at(0).expr)];
}

TEST(SqlParserTest, TreesHaveSqlitesShapes) {
  {
    const ParseResult r = parse_statement("SELECT a IN (1) FROM t");  // a = +1
    ASSERT_TRUE(r.status.ok());
    EXPECT_EQ(root(r).kind, ExprKind::kBinary);
    EXPECT_EQ(root(r).op, Tk::kEq);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(root(r).right)].op, Tk::kPlus);
    EXPECT_EQ(root(r).height, 3);
  }
  {
    const ParseResult r = parse_statement("SELECT a IN (false), a IN (TRUE) FROM t");  // booleans are constant
    EXPECT_EQ(root(r).kind, ExprKind::kBinary);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns[1].expr)].kind,
              ExprKind::kBinary);
  }
  {
    // Quoted names are not booleans; coalesce needs 2 arguments to be found.
    const ParseResult r = parse_statement("SELECT a IN (\"true\"), a IN (coalesce(1)), a IN (coalesce(1, 2)) FROM t");
    const auto& cols = r.statement.select.columns;
    EXPECT_EQ(root(r).kind, ExprKind::kIn);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(cols[1].expr)].kind, ExprKind::kIn);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(cols[2].expr)].kind, ExprKind::kBinary);
  }
  {
    const ParseResult r = parse_statement("SELECT a IN (b) FROM t");  // not constant
    EXPECT_EQ(root(r).kind, ExprKind::kIn);
  }
  {
    const ParseResult r = parse_statement("SELECT a IN (1 COLLATE x) FROM t");
    EXPECT_EQ(root(r).kind, ExprKind::kIn);
  }
  {
    const ParseResult r = parse_statement("SELECT a IN () FROM t");
    EXPECT_EQ(root(r).kind, ExprKind::kInteger);
    EXPECT_TRUE(root(r).folded);
    EXPECT_EQ(root(r).text, "0");
  }
  {
    const ParseResult r = parse_statement("SELECT abs(a) NOT IN () FROM t");  // 1 OR abs(a)
    EXPECT_EQ(root(r).kind, ExprKind::kBinary);
    EXPECT_EQ(root(r).op, Tk::kOr);
  }
  {
    const ParseResult r = parse_statement("SELECT 'x' IS NULL, a IS NULL FROM t");
    EXPECT_EQ(root(r).kind, ExprKind::kInteger);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns[1].expr)].kind,
              ExprKind::kIsNull);
  }
  {
    const ParseResult r = parse_statement("SELECT 0 AND a, 0 AND abs(a), +0 AND a, a AND 0 FROM t");
    EXPECT_EQ(root(r).kind, ExprKind::kInteger);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns[3].expr)].kind,
              ExprKind::kInteger);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns[1].expr)].kind,
              ExprKind::kBinary);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns[2].expr)].kind,
              ExprKind::kBinary);
  }
  {
    const ParseResult r = parse_statement("SELECT - + a, + + a FROM t");
    EXPECT_EQ(root(r).op, Tk::kMinus);
    EXPECT_EQ(root(r).height, 2);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns[1].expr)].height, 2);
  }
  {
    const ParseResult r = parse_statement("SELECT t.a, main.t.a FROM t");
    EXPECT_EQ(root(r).kind, ExprKind::kDot);
    EXPECT_EQ(root(r).height, 2);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(r.statement.select.columns[1].expr)].height, 3);
  }
  {
    const ParseResult r = parse_statement("SELECT a NOT LIKE b ESCAPE c FROM t");
    EXPECT_EQ(root(r).op, Tk::kNot);
    const Expr& like = r.statement.exprs[static_cast<std::size_t>(root(r).left)];
    EXPECT_EQ(like.kind, ExprKind::kLike);
    EXPECT_EQ(like.list.size(), 3u);
  }
  {
    // || binds tighter than *, * than +.
    const ParseResult p = parse_statement("SELECT a * b || c, a + b * c FROM t");
    EXPECT_EQ(root(p).op, Tk::kStar);
    EXPECT_EQ(p.statement.exprs[static_cast<std::size_t>(root(p).right)].op, Tk::kConcat);
    const Expr& sum = p.statement.exprs[static_cast<std::size_t>(p.statement.select.columns[1].expr)];
    EXPECT_EQ(sum.op, Tk::kPlus);
  }
  {
    // Precedence: NOT below comparisons, = and LIKE at one level, unary minus above COLLATE.
    const ParseResult r = parse_statement("SELECT NOT a = b, a = b NOT NULL, -a COLLATE x FROM t");
    EXPECT_EQ(root(r).op, Tk::kNot);
    const auto& cols = r.statement.select.columns;
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(cols[1].expr)].kind, ExprKind::kNotNull);
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(cols[2].expr)].kind, ExprKind::kCollate);
  }
}

// Errors SQLite raises while it parses, which the classifier cannot tell
// from later checks (it skips texts that end in them), checked directly.
TEST(SqlParserTest, MidParseErrorsAreSqlites) {
  EXPECT_TRUE(parse_statement("CREATE TABLE x (a) WITHOUT rowid, STRICT").status.ok());
  EXPECT_EQ(parse_statement("CREATE TABLE x (a) WITHOUT \"rowid\"").status.code(), StatusCode::kError);
  EXPECT_EQ(parse_statement("CREATE TABLE x (a) 'strict'").status.code(), StatusCode::kError);
  EXPECT_EQ(parse_statement("CREATE TABLE x (a) fast").status.code(), StatusCode::kError);
  EXPECT_TRUE(parse_statement("CREATE TABLE x (b, a AS (1) STORED)").status.ok());
  EXPECT_EQ(parse_statement("CREATE TABLE x (b, a AS (1) GENERATED ALWAYS AS (2))").status.code(), StatusCode::kError);
  EXPECT_EQ(parse_statement("CREATE TABLE x (b, a AS (1) quickly)").status.code(), StatusCode::kError);
  EXPECT_EQ(parse_statement("CREATE TABLE x (a REFERENCES u (b COLLATE nocase))").status.code(), StatusCode::kError);
  // Row values are the schema's only (SQLite stores them in CHECK and generated columns).
  EXPECT_EQ(parse_statement("SELECT (1, 2) = (1, 2)").status.code(), StatusCode::kUnsupported);
  EXPECT_TRUE(parse_statement("CREATE TABLE x (a, CHECK ((a, 1) <> (2, 3)))", ParseLimits{}, ParseMode::kSchema).status.ok());
}

TEST(SqlParserTest, StatementsCarryTheirParts) {
  {
    const ParseResult r = parse_statement(
        "CREATE TABLE IF NOT EXISTS main.\"T\" (id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR (10)) ;x");
    ASSERT_TRUE(r.status.ok()) << r.status.to_string();
    const CreateTable& ct = r.statement.create_table;
    EXPECT_TRUE(ct.if_not_exists);
    EXPECT_EQ(ct.table.schema, "main");
    EXPECT_EQ(ct.table.name, "T");
    ASSERT_EQ(ct.columns.size(), 2u);
    EXPECT_TRUE(ct.columns[0].primary_key);
    EXPECT_TRUE(ct.columns[0].autoincrement);
    const std::string text = "CREATE TABLE IF NOT EXISTS main.\"T\" (id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR (10)) ;x";
    EXPECT_EQ(text.substr(ct.columns[1].type.offset, ct.columns[1].type.length), "VARCHAR (10)");
    EXPECT_EQ(text.substr(ct.text_begin, ct.text_end - ct.text_begin),
              "\"T\" (id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR (10))");
    EXPECT_EQ(r.tail, text.size() - 1);
  }
  {
    const std::string text = "SELECT a+1 /*c*/ , b AS x FROM t";
    const ParseResult r = parse_statement(text);
    const ResultColumn& c = r.statement.select.columns[0];
    EXPECT_EQ(text.substr(c.span.offset, c.span.length), "a+1 /*c*/");
    EXPECT_EQ(r.statement.select.columns[1].alias, "x");
  }
  {
    const ParseResult r = parse_statement("SELECT a FROM t LIMIT 5, 10");
    const Select& s = r.statement.select;
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(s.limit)].text, "10");
    EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(s.offset)].text, "5");
  }
  {
    const ParseResult r = parse_statement("INSERT INTO t (a, \"b\") VALUES (1, 2), (3, 4)");
    EXPECT_EQ(r.statement.insert.columns, (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(r.statement.insert.rows.size(), 2u);
  }
  {
    const ParseResult r = parse_statement("SELECT 1 +");
    EXPECT_EQ(r.status.code(), StatusCode::kError);
    EXPECT_STREQ(r.status.message(), "incomplete input");
    EXPECT_EQ(parse_statement("SELECT 1 +;").status.message(), std::string("syntax error"));
    EXPECT_EQ(parse_statement("SELECT 1 FROM t JOIN u").status.code(), StatusCode::kUnsupported);
  }
}

// CREATE INDEX in a schema (the old definition reader's job until it moved
// to the parser): the stored text of an index SQLite wrote.
TEST(SqlParserTest, CreateIndexInASchema) {
  const ParseResult r = parse_statement(
      "CREATE UNIQUE INDEX IF NOT EXISTS main.\"i x\" ON t (a COLLATE nocase DESC, 'b', c + 1 ASC) WHERE a > 0",
      ParseLimits{}, ParseMode::kSchema);
  ASSERT_TRUE(r.status.ok()) << r.status.to_string();
  ASSERT_EQ(r.statement.kind, StatementKind::kCreateIndex);
  const CreateIndex& ci = r.statement.create_index;
  EXPECT_TRUE(ci.unique);
  EXPECT_TRUE(ci.if_not_exists);
  EXPECT_EQ(ci.index.schema, "main");
  EXPECT_EQ(ci.index.name, "i x");
  EXPECT_EQ(ci.table, "t");
  ASSERT_EQ(ci.terms.size(), 3u);
  EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(ci.terms[0].expr)].kind, ExprKind::kCollate);
  EXPECT_EQ(ci.terms[0].order, SortOrder::kDesc);
  EXPECT_EQ(r.statement.exprs[static_cast<std::size_t>(ci.terms[1].expr)].kind, ExprKind::kString);
  EXPECT_EQ(ci.terms[2].order, SortOrder::kAsc);
  EXPECT_NE(ci.where, kNoExpr);
  const ParseResult plain = parse_statement("CREATE INDEX i ON t(a)", ParseLimits{}, ParseMode::kSchema);
  ASSERT_TRUE(plain.status.ok());
  EXPECT_FALSE(plain.statement.create_index.unique);
  EXPECT_EQ(plain.statement.create_index.where, kNoExpr);
  // In statements, indexes come with M6.
  EXPECT_EQ(parse_statement("CREATE INDEX i ON t(a)").status.code(), StatusCode::kUnsupported);
  EXPECT_EQ(parse_statement("CREATE INDEX i ON t", ParseLimits{}, ParseMode::kSchema).status.code(), StatusCode::kError);
}

// PRIMARY KEY and UNIQUE on a column keep the order they are written in.
TEST(SqlParserTest, ColumnKeysKeepTheirOrder) {
  const ParseResult r = parse_statement("CREATE TABLE t (a UNIQUE PRIMARY KEY UNIQUE, b)", ParseLimits{}, ParseMode::kSchema);
  ASSERT_TRUE(r.status.ok());
  const std::vector<ConstraintKind> want = {ConstraintKind::kUnique, ConstraintKind::kPrimaryKey, ConstraintKind::kUnique};
  EXPECT_EQ(r.statement.create_table.columns[0].keys, want);
  EXPECT_TRUE(r.statement.create_table.columns[1].keys.empty());
}

}  // namespace
}  // namespace sql
}  // namespace sqlite_mt
