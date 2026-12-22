// sqlite-mt statuses as SQLite's result codes (ADR-0008's table, ADR-0010;
// roadmap M4-10): every status, and SQLite's texts for the codes, checked
// against SQLite 3.55.0's own sqlite3_errstr.

#include "capi/result_codes.h"

#include "sqlite_mt/sqlite_mt.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <vector>

namespace sqlite_mt {
namespace capi {
namespace {

TEST(ResultCodesTest, EveryStatusHasItsSqliteCode) {
  struct Row {
    Status status;
    int code;
  };
  const std::vector<Row> rows = {
      {Status(), SQLITE_OK},
      {Status(StatusCode::kConflict, "x"), SQLITE_BUSY_SNAPSHOT},
      {Status(StatusCode::kBusyTimeout, "x"), SQLITE_BUSY},
      {Status(StatusCode::kSnapshotTooOld, "x"), SQLITE_ABORT},
      {Status(StatusCode::kAbort, "x"), SQLITE_ABORT_ROLLBACK},
      {Status(StatusCode::kConstraint, "x"), SQLITE_CONSTRAINT},
      {Status(StatusCode::kConstraint, StatusDetail::kPrimaryKey, "x"), SQLITE_CONSTRAINT_PRIMARYKEY},
      {Status(StatusCode::kConstraint, StatusDetail::kRowid, "x"), SQLITE_CONSTRAINT_ROWID},
      {Status(StatusCode::kMismatch, "x"), SQLITE_MISMATCH},
      {Status(StatusCode::kError, "x"), SQLITE_ERROR},
      {Status(StatusCode::kFull, "x"), SQLITE_FULL},
      {Status(StatusCode::kInterrupted, "x"), SQLITE_INTERRUPT},
      {Status(StatusCode::kIoError, "x"), SQLITE_IOERR},
      {Status(StatusCode::kCommitOutcomeUnknown, "x"), SQLITE_IOERR_FSYNC},
      {Status(StatusCode::kCorrupt, "x"), SQLITE_CORRUPT},
      {Status(StatusCode::kIncompatibleFormat, "x"), SQLITE_NOTADB},
      {Status(StatusCode::kUnsupported, "x"), SQLITE_ERROR},
      {Status(StatusCode::kUnsupported, StatusDetail::kReadOnly, "x"), SQLITE_READONLY},
      {Status(StatusCode::kLimitExceeded, "x"), SQLITE_ERROR},
      {Status(StatusCode::kLimitExceeded, StatusDetail::kTooBig, "x"), SQLITE_TOOBIG},
      {Status(StatusCode::kLimitExceeded, StatusDetail::kRange, "x"), SQLITE_RANGE},
      {Status(StatusCode::kMisuse, "x"), SQLITE_MISUSE},
      {Status(StatusCode::kNoMemory, "x"), SQLITE_NOMEM},
      {Status(StatusCode::kNotFound, "x"), SQLITE_CANTOPEN},
  };
  std::vector<bool> covered(kStatusCodeCount, false);
  for (const Row& row : rows) {
    EXPECT_EQ(extended_code(row.status), row.code) << row.status.to_string();
    covered[static_cast<std::size_t>(row.status.code())] = true;
  }
  for (int i = 0; i < kStatusCodeCount; ++i) EXPECT_TRUE(covered[static_cast<std::size_t>(i)]) << "status " << i;
}

// The header's values are SQLite's.
TEST(ResultCodesTest, HeaderValuesAreSqlites) {
  EXPECT_EQ(SQLITE_MT_BUSY_SNAPSHOT, SQLITE_BUSY_SNAPSHOT);
  EXPECT_EQ(SQLITE_MT_ABORT_ROLLBACK, SQLITE_ABORT_ROLLBACK);
  EXPECT_EQ(SQLITE_MT_IOERR_FSYNC, SQLITE_IOERR_FSYNC);
  EXPECT_EQ(SQLITE_MT_CONSTRAINT_PRIMARYKEY, SQLITE_CONSTRAINT_PRIMARYKEY);
  EXPECT_EQ(SQLITE_MT_CONSTRAINT_ROWID, SQLITE_CONSTRAINT_ROWID);
  EXPECT_EQ(SQLITE_MT_WARNING, SQLITE_WARNING);
  EXPECT_EQ(SQLITE_MT_ROW, SQLITE_ROW);
  EXPECT_EQ(SQLITE_MT_DONE, SQLITE_DONE);
  EXPECT_EQ(SQLITE_MT_OPEN_URI, SQLITE_OPEN_URI);
  EXPECT_EQ(SQLITE_MT_OPEN_MEMORY, SQLITE_OPEN_MEMORY);
  EXPECT_EQ(SQLITE_MT_OPEN_NOMUTEX, SQLITE_OPEN_NOMUTEX);
  EXPECT_EQ(SQLITE_MT_OPEN_PRIVATECACHE, SQLITE_OPEN_PRIVATECACHE);
  EXPECT_EQ(SQLITE_MT_OPEN_EXRESCODE, SQLITE_OPEN_EXRESCODE);
  EXPECT_EQ(SQLITE_MT_LIMIT_CTES, SQLITE_LIMIT_CTES);
  EXPECT_EQ(SQLITE_MT_LIMIT_PARSER_DEPTH, SQLITE_LIMIT_PARSER_DEPTH);
  EXPECT_EQ(SQLITE_MT_TXN_WRITE, SQLITE_TXN_WRITE);
  EXPECT_EQ(SQLITE_MT_NULL, SQLITE_NULL);
}

TEST(ResultCodesTest, TextsAreSqlites) {
  std::vector<int> codes = {-1, 255, 256, 999, SQLITE_ROW, SQLITE_DONE, SQLITE_ABORT_ROLLBACK, SQLITE_BUSY_SNAPSHOT,
                            SQLITE_IOERR_FSYNC, SQLITE_CONSTRAINT_PRIMARYKEY, SQLITE_CONSTRAINT_ROWID};
  for (int c = 0; c <= 30; ++c) codes.push_back(c);
  for (const int c : codes) EXPECT_STREQ(error_string(c), sqlite3_errstr(c)) << "code " << c;
}

}  // namespace
}  // namespace capi
}  // namespace sqlite_mt
