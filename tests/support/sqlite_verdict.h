#ifndef SQLITE_MT_TESTS_SUPPORT_SQLITE_VERDICT_H
#define SQLITE_MT_TESTS_SUPPORT_SQLITE_VERDICT_H

// What an error of SQLite's sqlite3_prepare says about a text's syntax, for
// the parser's differential tests (roadmap M4-3, M4-4). SQLite's messages
// hold user names ("no such column: x"), so they are matched by their exact
// form, from the start (and the end where a name sits inside), never by a
// substring a name could contain.

#include <string>

namespace sqlite_mt {
namespace test_support {

inline bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

inline bool ends_with(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// SQLite rejects the text itself (its tokens or grammar, or a limit it
// checks while parsing).
inline bool is_sqlite_parse_error(const std::string& m) {
  if (starts_with(m, "near \"") && ends_with(m, "\": syntax error")) return true;
  static const char* const kPrefixes[] = {
      "unrecognized token: \"", "Expression tree is too large (maximum depth ", "variable number must be between ?1 and ?",
      "too many arguments on function ", "syntax error after column name \"", "syntax error near \""};
  for (const char* p : kPrefixes) {
    if (starts_with(m, p)) return true;
  }
  static const char* const kExact[] = {"incomplete input", "Recursion limit", "too many SQL variables",
                                       "all VALUES must have the same number of terms", "string or blob too big",
                                       "statement too long", "too many columns in set list"};
  for (const char* e : kExact) {
    if (m == e) return true;
  }
  return false;
}

// A check SQLite makes in the middle of parsing (in a grammar action, as a
// CREATE TABLE is built): the rest of the text was never parsed, so such an
// error says nothing about whether it is well-formed.
inline bool is_sqlite_mid_parse_error(const std::string& m) {
  if ((starts_with(m, "table ") || starts_with(m, "view ") || starts_with(m, "index ") || starts_with(m, "trigger ")) &&
      ends_with(m, " already exists")) {
    return true;
  }
  if (starts_with(m, "table \"") && ends_with(m, "\" has more than one primary key")) return true;
  static const char* const kPrefixes[] = {"duplicate column name: ",
                                          "too many columns on ",
                                          "there is already an index named ",
                                          "object name reserved for internal use: ",
                                          "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY",
                                          "AUTOINCREMENT not allowed on WITHOUT ROWID tables",
                                          "unknown table option: ",
                                          "unknown database ",
                                          "expressions prohibited in PRIMARY KEY and UNIQUE constraints",
                                          "unsupported use of NULLS ",
                                          "a JOIN clause is required before ",
                                          "ORDER BY clause should come after ",
                                          "LIMIT clause should come after ",
                                          "error in generated column \"",
                                          "no such collation sequence: "};
  for (const char* p : kPrefixes) {
    if (starts_with(m, p)) return true;
  }
  static const char* const kExact[] = {"generated columns cannot be part of the PRIMARY KEY",
                                       "must have at least one non-generated column",
                                       "too many terms in compound SELECT"};
  for (const char* e : kExact) {
    if (m == e) return true;
  }
  return false;
}

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_SQLITE_VERDICT_H
