#ifndef SQLITE_MT_TESTS_SUPPORT_SQLITE_VERDICT_H
#define SQLITE_MT_TESTS_SUPPORT_SQLITE_VERDICT_H

// What an error of SQLite's sqlite3_prepare says about a text's syntax, for
// the parser's differential tests (roadmap M4-3, M4-4): a parse error means
// SQLite rejects the text; any other error means nothing either way. SQLite's messages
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

// Any other error says nothing about the text's syntax: SQLite checks names,
// constants, collations and more inside its grammar's actions, and reduces
// rules before it meets a later syntax error, so such an error may come
// from a text that is not well-formed after the point where it was raised.
// The differential tests skip those texts.

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_SQLITE_VERDICT_H
