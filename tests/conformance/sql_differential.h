#ifndef SQLITE_MT_TESTS_CONFORMANCE_SQL_DIFFERENTIAL_H
#define SQLITE_MT_TESTS_CONFORMANCE_SQL_DIFFERENTIAL_H

// The SQL differential harness (ADR-0009 layer 1; roadmap M4-11a): one
// workload of SQL statements runs on the pinned SQLite 3.55.0 and on
// sqlite-mt, statement by statement, and every outcome is compared.
//
// Per statement:
// - the error class: both succeed, or both fail with the same primary and
//   extended SQLite result code (sqlite-mt's status mapped as the C ABI
//   maps it, ADR-0008). A statement sqlite-mt refuses as UNSUPPORTED is counted apart:
//   fine where SQLite fails too, a gap where SQLite runs it;
// - the rows, values compared exactly (type and bits); in order when the
//   statement has ORDER BY, else as multisets (spec §2.4); when both fail,
//   the rows each gave before the error, in order;
// - the column names;
// - changes() after INSERT, UPDATE and DELETE, total_changes() and the
//   autocommit state after every statement.
// Not compared, by design (spec §9): rowids the engines allocate
// themselves and last_insert_rowid(), so workloads give rowids explicitly
// where they read them back.

#include "api/session.h"
#include "format/sqlite_codec.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace sqlite_mt {
namespace conformance {

struct SqlOutcome {
  int code = 0;              // primary SQLite result code; 0 when it ran
  int extended = 0;          // the extended result code (SQLITE_CONSTRAINT_PRIMARYKEY, ...)
  bool unsupported = false;  // sqlite-mt only: refused as UNSUPPORTED
  std::string message;
  std::vector<std::string> columns;           // after it ran (sqlite-mt binds each run again)
  std::vector<std::string> prepared_columns;  // sqlite-mt: right after prepare
  std::vector<std::vector<sqlite_format::Value>> rows;
  std::int64_t changes = 0;
  std::int64_t total_changes = 0;
  bool autocommit = true;
};

// The statements of `script`, split as sqlite-mt's parser splits them
// (each with its ';'); a text that does not parse runs to the next ';'.
std::vector<std::string> split_statements(std::string_view script);

// One statement on a SQLite connection or a sqlite-mt session.
SqlOutcome run_on(sqlite3* db, const std::string& statement);
SqlOutcome run_on(api::Session& session, const std::string& statement);

// One in-memory database per engine, or one file each.
class SqlDifferential {
 public:
  SqlDifferential();
  // Files in `directory`: SQLite's sqlite.db, sqlite-mt's sqlite_mt.db (on
  // the OS VFS), so that SQLite can read sqlite-mt's file afterwards.
  explicit SqlDifferential(const std::string& directory);
  ~SqlDifferential();
  SqlDifferential(const SqlDifferential&) = delete;
  SqlDifferential& operator=(const SqlDifferential&) = delete;

  SqlOutcome run_sqlite(const std::string& statement);
  SqlOutcome run_sqlite_mt(const std::string& statement);

  enum class Verdict {
    kSame,         // both ran with the same results
    kBothFailed,   // both failed with the same class
    kUnsupported,  // sqlite-mt refused it as UNSUPPORTED and SQLite failed too
    kGap,          // sqlite-mt refused it as UNSUPPORTED, SQLite ran it
    kDifferent,    // a difference: a bug, or a documented one
  };
  struct Result {
    Verdict verdict = Verdict::kSame;
    std::string detail;  // what differed (kDifferent, kGap)
    SqlOutcome sqlite;
    SqlOutcome sqlite_mt;
  };

  // Runs `statement` on both and compares.
  Result run(const std::string& statement);

  // Closes sqlite-mt's database (an open transaction rolls back); then its
  // file is SQLite's to open. The SQLite connection stays.
  void close_sqlite_mt();
  sqlite3* sqlite() const { return sqlite_; }

 private:
  sqlite3* sqlite_ = nullptr;
  std::unique_ptr<Vfs> vfs_;
  std::unique_ptr<Database> db_;
  std::unique_ptr<api::Session> session_;
};

const char* verdict_name(SqlDifferential::Verdict verdict);

// The comparison SqlDifferential::run makes, of outcomes obtained
// elsewhere; total_changes() only if `total_changes` (it counts a whole
// connection's changes).
SqlDifferential::Result compare_outcomes(const std::string& statement, SqlOutcome sqlite, SqlOutcome sqlite_mt,
                                         bool total_changes);

// The oracle's version ("3.55.0").
const char* sqlite_version();

// A value as text for reports: NULL, 5, 1.5r (shortest round-trip), 'text',
// x'0a'.
std::string show_value(const sqlite_format::Value& value);
std::string show_rows(const std::vector<std::vector<sqlite_format::Value>>& rows);

}  // namespace conformance
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_CONFORMANCE_SQL_DIFFERENTIAL_H
