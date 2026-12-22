#ifndef SQLITE_MT_TESTS_CONFORMANCE_SLT_RUNNER_H
#define SQLITE_MT_TESTS_CONFORMANCE_SLT_RUNNER_H

// A SQL Logic Test runner (ADR-0009 layer 2; roadmap M4-11b): sqllogictest's
// verify mode with sqlite-mt as the engine, on a fresh in-memory database
// per script. The script format and the comparison are sqllogictest.c's
// (commit c93ac41 of the mirror, tests/conformance/slt/README.md):
// - records separated by blank lines; lines starting with '#' skipped
//   everywhere; `skipif DB` / `onlyif DB` before a record, matched against
//   "SQLite" in any case; `hash-threshold N` (8 until one: sqllogictest's
//   DEFAULT_HASH_THRESHOLD; 0 never hashes); `halt`;
// - `statement ok|error` with SQL to the blank line (all its statements
//   run, as sqlite3_exec runs them);
// - `query TYPES [nosort|rowsort|valuesort] [label]`, SQL to `----`, then
//   the expected values one per line, or "N values hashing to MD5" when
//   there are more than the hash threshold. Values as slt_sqlite.c renders
//   them: NULL; T the text (empty as "(empty)", bytes outside ' '..'~' as
//   '@', up to a NUL); I sqlite3_column_int (32 bits); R "%.3f" by SQLite's
//   printf.
//
// Each record ends as:
// - pass;
// - not-for-sqlite: skipif/onlyif excluded it (not counted);
// - skip: sqlite-mt refused it as UNSUPPORTED (the reason is its message),
//   or it came after a `statement` that was skipped or failed in the same
//   script, whose state then differs ("after a skipped or failed
//   statement");
// - fail: a wrong result, row count, column count, or error expectation.
//
// As in sqliteQuery, an error while a query steps ends its rows quietly;
// the rows read so far are compared (UNSUPPORTED is a skip). Left out:
// sqllogictest's check that records with the same label give the same
// hash, which compares engines' records with one another and adds nothing
// to comparing each record with its own expected values.

#include <string>
#include <string_view>
#include <vector>

namespace sqlite_mt {
namespace conformance {

enum class SltOutcome { kPass, kSkip, kFail, kNotForSqlite };

struct SltRecord {
  int line = 0;
  SltOutcome outcome = SltOutcome::kPass;
  std::string reason;  // skip and fail
};

struct SltResult {
  std::vector<SltRecord> records;
  int count(SltOutcome outcome) const;
};

SltResult run_slt(std::string_view script);

// sqlite3_snprintf("%.3f", r).
std::string sqlite_format_3f(double r);

}  // namespace conformance
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_CONFORMANCE_SLT_RUNNER_H
