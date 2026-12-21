// SQL tokens as SQLite splits text into them (docs/sql/spec.md §1, roadmap
// M4-3). SQLite has no tokenizer API, but it names a statement's first token
// in its error when that token cannot start a statement: `near "X": syntax
// error`, or `unrecognized token: "X"` for an illegal one. So the length and
// the legality of random first tokens are compared with SQLite's, and the
// keyword list with sqlite3_keyword_name().

#include "sql/lexer.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace sql {
namespace {

TEST(SqlLexerTest, KeywordsAreSqlites) {
  std::set<std::string> theirs;
  for (int i = 0; i < sqlite3_keyword_count(); ++i) {
    const char* name = nullptr;
    int size = 0;
    ASSERT_EQ(sqlite3_keyword_name(i, &name, &size), SQLITE_OK);
    theirs.insert(std::string(name, static_cast<std::size_t>(size)));
  }
  std::set<std::string> ours;
  for (std::size_t i = 0; i < keyword_count(); ++i) ours.insert(std::string(keyword_name(i)));
  EXPECT_EQ(ours, theirs);
  for (const std::string& k : theirs) {
    EXPECT_NE(keyword_code(k), Tk::kId) << k;
    std::string lower = k;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) {
      return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    EXPECT_EQ(keyword_code(lower), keyword_code(k)) << lower;
    EXPECT_EQ(keyword_code(k + "x"), Tk::kId) << k;
  }
  EXPECT_EQ(keyword_code("SELEC"), Tk::kId);
  EXPECT_EQ(keyword_code(""), Tk::kId);
}

// The first token of `text` that is not a space or a comment.
struct FirstToken {
  bool found = false;
  Tk type = Tk::kIllegal;
  std::string text;
};

FirstToken first_token(const std::string& text) {
  const auto* z = reinterpret_cast<const unsigned char*>(text.c_str());
  for (;;) {
    Tk type = Tk::kIllegal;
    const std::size_t n = get_token(z, &type);
    if (n == 0) return {};  // the end (a NUL)
    if (type != Tk::kSpace && type != Tk::kComment) {
      return {true, type, std::string(reinterpret_cast<const char*>(z), n)};
    }
    z += n;
  }
}

// Keywords that may start a statement (cmd in parse.y).
bool starts_statement(Tk type) {
  switch (type) {
    case Tk::kBegin: case Tk::kCommit: case Tk::kEnd: case Tk::kRollback: case Tk::kSavepoint:
    case Tk::kRelease: case Tk::kCreate: case Tk::kDrop: case Tk::kSelect: case Tk::kValues:
    case Tk::kWith: case Tk::kInsert: case Tk::kReplace: case Tk::kUpdate: case Tk::kDelete:
    case Tk::kVacuum: case Tk::kPragma: case Tk::kReindex: case Tk::kAnalyze: case Tk::kAlter:
    case Tk::kAttach: case Tk::kDetach: case Tk::kExplain: case Tk::kSemi:
      return true;
    default:
      return false;
  }
}

std::string random_text(std::mt19937_64& rng) {
  static const char* const kPieces[] = {
      "'", "\"", "`", "[", "]", "''", "x'", "X'", "ab", "0f", "x", "e", "E", "1", "0x", "0X", "9", "_", "$",
      "@", ":", "::", "#", "?", "(", ")", ".", "-", "--", "/", "*", "/*", "*/", "!", "=", "<", ">", "|", "&",
      "~", "+", "%", ",", ";", " ", "\t", "\n", "\v", "\f", "\r", "\xEF\xBB\xBF", "\xEF", "\xC3\xA9", "\x80",
      "\x01", "\x1F", "\\", "^", "{", "}", "SELECT", "select", "FROM", "window", "over", "filter", "ALL",
      "CURRENT_TIME", "rowid", "Abort", "e5", "1e", "e+", "->", "->>", "\x7F"};
  std::string s;
  const int n = 1 + static_cast<int>(rng() % 8);
  for (int i = 0; i < n; ++i) s += kPieces[rng() % (sizeof kPieces / sizeof kPieces[0])];
  return s;
}

TEST(SqlLexerTest, FirstTokensAreSqlites) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  std::vector<std::string> texts = {"123abc", "1_000", "1__0", "0x1F_", "0x", "0xg", ".5", ".", "1.e5", "1e+",
                                    "x'0'", "x'0g'", "X'00'", "'unterminated", "\"id\"\"x\"", "[a]]", "[open",
                                    "?12x", "?", ":x", ":", "@", "$a(b c)", "$a(b)", "#1", "a::b", "/*",
                                    "/* c", "-- c", "!", "!=", "\xEF\xBB\xBF" "1", "\xEF\xBB" "1", "\v1",
                                    " \v1", "ab$c", "\xC3\xA9t", "1\xC3\xA9", "->>x", "<<", "==", "||"};
  std::mt19937_64 rng(31);
  for (int i = 0; i < 100000; ++i) texts.push_back(random_text(rng));
  int compared = 0;
  for (const std::string& text : texts) {
    const FirstToken ours = first_token(text);
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, text.c_str(), -1, &stmt, nullptr);
    sqlite3_finalize(stmt);
    if (!ours.found) {
      EXPECT_EQ(rc, SQLITE_OK) << text;
      EXPECT_EQ(stmt, nullptr) << text;
      continue;
    }
    if (starts_statement(ours.type)) continue;
    ASSERT_NE(rc, SQLITE_OK) << text;
    const std::string message = sqlite3_errmsg(db);
    const std::string expected = ours.type == Tk::kIllegal ? "unrecognized token: \"" + ours.text + "\""
                                                           : "near \"" + ours.text + "\": syntax error";
    EXPECT_EQ(message, expected) << "text: " << text;
    ++compared;
  }
  EXPECT_GT(compared, 50000);
  sqlite3_close(db);
}

TEST(SqlLexerTest, TokenTypes) {
  const struct {
    const char* text;
    Tk type;
    std::size_t length;
  } kCases[] = {
      {"123", Tk::kInteger, 3},     {"1.5", Tk::kFloat, 3},      {"1e5", Tk::kFloat, 3},
      {".5", Tk::kFloat, 2},        {"1_000", Tk::kQnumber, 5},  {"0x1F", Tk::kInteger, 4},
      {"0x1_F", Tk::kQnumber, 5},   {"0x", Tk::kIllegal, 2},     {"123abc", Tk::kIllegal, 6},
      {"'a''b'", Tk::kString, 6},   {"\"a\"", Tk::kId, 3},       {"`a`", Tk::kId, 3},
      {"[a b]", Tk::kId, 5},        {"x'0A'", Tk::kBlob, 5},     {"x'0'", Tk::kIllegal, 4},
      {"?", Tk::kVariable, 1},      {"?12", Tk::kVariable, 3},   {":a", Tk::kVariable, 2},
      {"select", Tk::kSelect, 6},   {"Left", Tk::kJoinKw, 4},    {"glob", Tk::kLikeKw, 4},
      {"temporary", Tk::kTemp, 9},  {"selectx", Tk::kId, 7},     {"sel1", Tk::kId, 4},
      {"_x", Tk::kId, 2},           {"x", Tk::kId, 1},           {"->", Tk::kPtr, 2},
      {"->>", Tk::kPtr, 3},         {"<>", Tk::kNe, 2},          {"!=", Tk::kNe, 2},
      {"==", Tk::kEq, 2},           {"||", Tk::kConcat, 2},      {"/*x*/", Tk::kComment, 5},
      {"/*", Tk::kSlash, 1},        {"-- x\n", Tk::kComment, 4}, {"\xEF\xBB\xBF", Tk::kSpace, 3},
      {"\v", Tk::kIllegal, 1},      {" \v", Tk::kSpace, 2},      {"", Tk::kIllegal, 0},
  };
  for (const auto& c : kCases) {
    Tk type = Tk::kSpace;
    const std::size_t n = get_token(reinterpret_cast<const unsigned char*>(c.text), &type);
    EXPECT_EQ(type, c.type) << c.text;
    EXPECT_EQ(n, c.length) << c.text;
  }
  EXPECT_TRUE(falls_back_to_id(Tk::kReplace));
  EXPECT_TRUE(falls_back_to_id(Tk::kCtimeKw));
  EXPECT_FALSE(falls_back_to_id(Tk::kSelect));
  EXPECT_FALSE(falls_back_to_id(Tk::kUnion));
  EXPECT_FALSE(falls_back_to_id(Tk::kJoinKw));
}

}  // namespace
}  // namespace sql
}  // namespace sqlite_mt
