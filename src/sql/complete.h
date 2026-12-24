#ifndef SQLIO_SQL_COMPLETE_H
#define SQLIO_SQL_COMPLETE_H

namespace sqlio {
namespace sql {

// Whether `sql` (NUL-terminated) ends with a complete statement: a
// semicolon outside strings, quoted names and comments, and, after CREATE
// [TEMP] TRIGGER, the semicolon after the trigger's END (roadmap M5-5).
// SQLite 3.55's sqlite3_complete (complete.c: sqlite3_incomplete() == 0):
// the same tokens and state machine, and a string, quoted name or comment
// still open at the end (even an SQL comment) makes the text incomplete,
// so it answers alike for any text, also SQL sqlio cannot run.
bool complete(const char* sql) noexcept;

}  // namespace sql
}  // namespace sqlio

#endif  // SQLIO_SQL_COMPLETE_H
