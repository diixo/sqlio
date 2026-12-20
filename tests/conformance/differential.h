#ifndef SQLITE_MT_TESTS_CONFORMANCE_DIFFERENTIAL_H
#define SQLITE_MT_TESTS_CONFORMANCE_DIFFERENTIAL_H

// The differential harness (ADR-0009, layer 1): one database image read by
// sqlite-mt and by the pinned SQLite, and the two readings compared.
//
// What is compared, per image:
// - whether each engine opens it, and SQLite's PRAGMA integrity_check;
// - for every rowid table both engines list (by name): whether each reads
//   it to the end, and if both do, the same rowids in the same order and the
//   same values. Values are compared as SQLite returns them from
//   `SELECT rowid, *`, against the stored record: a record may be shorter
//   than the column list (columns added later read their default), an
//   INTEGER PRIMARY KEY is stored as NULL and reads as the rowid, and a
//   REAL column returns stored integers as reals. Tables whose stored and
//   declared columns differ (generated columns) and databases in UTF-16 are
//   compared by rowids only.

#include "format/sqlite_codec.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace conformance {

struct TableReading {
  std::string error;  // empty: read to the end
  std::vector<std::int64_t> rowids;
  std::vector<std::vector<sqlite_format::Value>> values;  // per row
  // SQLite's side only:
  bool values_comparable = true;      // false: compare rowids only (VIRTUAL generated columns)
  bool clean = true;                  // integrity_check of this table alone said "ok"
  int integer_primary_key = -1;       // the column that reads as the rowid, if any
  std::vector<bool> real_affinity;    // per column: stored integers read as reals
};

struct Reading {
  std::string open_error;      // empty: opened
  std::string integrity;       // SQLite: integrity_check's first line ("ok"); sqlite-mt: empty
  std::string read_only;       // sqlite-mt: why it would not write the file (empty: writable)
  bool utf8 = true;
  std::map<std::string, TableReading> tables;  // rowid tables, by name
};

Reading read_with_sqlite(const std::vector<std::uint8_t>& image);
Reading read_with_sqlite_mt(const std::vector<std::uint8_t>& image);

// The outcome of comparing the two readings of one image. `category` is one
// of the names below; `detail` says what differed.
struct Comparison {
  std::string category;
  std::string detail;
};

// Categories that are fine by design.
inline constexpr const char* kSame = "same";                    // SQLite reads it, so do we, identically
inline constexpr const char* kBothRefuse = "both-refuse";       // neither opens it
inline constexpr const char* kCorruptForBoth = "corrupt";      // SQLite finds it corrupt; nothing we both read differs
// Categories that are a bug, or a manifest entry with a reason.
inline constexpr const char* kWeRefuse = "we-refuse";           // SQLite reads it cleanly, we do not open it
inline constexpr const char* kWeFailTable = "we-fail-table";    // SQLite reads a table cleanly, we fail on it
inline constexpr const char* kRowsDiffer = "rows-differ";       // both read a table, with different rows
inline constexpr const char* kWeFailCleanTable = "we-fail-clean-table";  // in a damaged file, SQLite reads a
                                                                          // table it checks clean, we do not
inline constexpr const char* kUnsupported = "unsupported";      // SQLite reads it cleanly, we refuse it as unsupported
inline constexpr const char* kSqliteBudget = "sqlite-budget";   // informational: SQLite's check or scan was cut off
// Informational, by design: in a file SQLite's integrity_check rejects, we
// refuse with CORRUPT what SQLite still reads (our page checks of M3-8c and
// whole-record decoding are stricter than SQLite's lazy reading). Never
// different data: rows that both read are still compared.
inline constexpr const char* kStricterOnDamage = "stricter-on-damage";
inline constexpr const char* kWeOpenWhatSqliteRefuses = "we-open-refused";  // informational

Comparison compare(const Reading& sqlite, const Reading& ours);
bool is_failure(const std::string& category);

}  // namespace conformance
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_CONFORMANCE_DIFFERENTIAL_H
