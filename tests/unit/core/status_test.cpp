// Status and StatusCode (roadmap M1-3; FR-TX-06, NFR-SEC-03).

#include "core/status.h"

#include <gtest/gtest.h>

#include <cstring>
#include <set>
#include <string>
#include <type_traits>

namespace sqlite_mt {
namespace {

// The numeric values become part of the C ABI in M4; changing one is a
// compatibility break that must be decided, not an accident.
TEST(StatusCodeTest, NumericValuesAreStable) {
  EXPECT_EQ(static_cast<int>(StatusCode::kOk), 0);
  EXPECT_EQ(static_cast<int>(StatusCode::kConflict), 1);
  EXPECT_EQ(static_cast<int>(StatusCode::kConstraint), 2);
  EXPECT_EQ(static_cast<int>(StatusCode::kBusyTimeout), 3);
  EXPECT_EQ(static_cast<int>(StatusCode::kInterrupted), 4);
  EXPECT_EQ(static_cast<int>(StatusCode::kSnapshotTooOld), 5);
  EXPECT_EQ(static_cast<int>(StatusCode::kIoError), 6);
  EXPECT_EQ(static_cast<int>(StatusCode::kCommitOutcomeUnknown), 7);
  EXPECT_EQ(static_cast<int>(StatusCode::kCorrupt), 8);
  EXPECT_EQ(static_cast<int>(StatusCode::kIncompatibleFormat), 9);
  EXPECT_EQ(static_cast<int>(StatusCode::kUnsupported), 10);
  EXPECT_EQ(static_cast<int>(StatusCode::kLimitExceeded), 11);
  EXPECT_EQ(static_cast<int>(StatusCode::kMisuse), 12);
  EXPECT_EQ(static_cast<int>(StatusCode::kNoMemory), 13);
  EXPECT_EQ(static_cast<int>(StatusCode::kNotFound), 14);
  EXPECT_EQ(static_cast<int>(StatusCode::kError), 15);
  EXPECT_EQ(static_cast<int>(StatusCode::kMismatch), 16);
  EXPECT_EQ(static_cast<int>(StatusCode::kAbort), 17);
  EXPECT_EQ(static_cast<int>(StatusCode::kFull), 18);
  EXPECT_EQ(kStatusCodeCount, 19);
}

TEST(StatusCodeTest, EveryCodeHasADistinctName) {
  std::set<std::string> names;
  for (int i = 0; i < kStatusCodeCount; ++i) {
    const char* name = status_code_name(static_cast<StatusCode>(i));
    ASSERT_NE(name, nullptr);
    EXPECT_STRNE(name, "UNKNOWN") << "code " << i;
    names.insert(name);
  }
  EXPECT_EQ(names.size(), static_cast<std::size_t>(kStatusCodeCount));
  EXPECT_STREQ(status_code_name(StatusCode::kOk), "OK");
  EXPECT_STREQ(status_code_name(StatusCode::kCommitOutcomeUnknown),
               "COMMIT_OUTCOME_UNKNOWN");
}

TEST(StatusCodeTest, OutOfRangeValueIsNamedUnknown) {
  EXPECT_STREQ(status_code_name(static_cast<StatusCode>(kStatusCodeCount)),
               "UNKNOWN");
  EXPECT_STREQ(status_code_name(static_cast<StatusCode>(255)), "UNKNOWN");
}

TEST(StatusTest, DefaultIsOk) {
  const Status s;
  EXPECT_TRUE(s.ok());
  EXPECT_EQ(s.code(), StatusCode::kOk);
  EXPECT_STREQ(s.message(), "");
  EXPECT_TRUE(Status::Ok().ok());
}

TEST(StatusTest, ErrorKeepsCodeAndMessage) {
  const Status s(StatusCode::kConflict, "write-write conflict");
  EXPECT_FALSE(s.ok());
  EXPECT_EQ(s.code(), StatusCode::kConflict);
  EXPECT_STREQ(s.message(), "write-write conflict");
}

TEST(StatusTest, FromStaticStringKeepsPointerAndMapsNullToEmpty) {
  static const char kMessage[] = "short read";
  const char* pointer = kMessage;
  const Status s = Status::FromStaticString(StatusCode::kIoError, pointer);
  EXPECT_EQ(s.message(), pointer);
  EXPECT_STREQ(Status::FromStaticString(StatusCode::kIoError, nullptr).message(), "");
}

// The public constructor takes only character arrays, so a runtime string
// such as `sql.c_str()` cannot become a message (NFR-SEC-03).
TEST(StatusTest, PublicConstructorRejectsCharPointers) {
  EXPECT_TRUE((std::is_constructible<Status, StatusCode, const char (&)[6]>::value));
  EXPECT_FALSE((std::is_constructible<Status, StatusCode, const char*>::value));
  EXPECT_FALSE((std::is_constructible<Status, StatusCode, std::string>::value));
}

// The detail picks one of SQLite's extended result codes for the C ABI
// (ADR-0010); it is no part of equality, like the message.
TEST(StatusTest, DetailIsKeptAndNoneByDefault) {
  EXPECT_EQ(Status().detail(), StatusDetail::kNone);
  EXPECT_EQ(Status(StatusCode::kConstraint, "x").detail(), StatusDetail::kNone);
  const Status s(StatusCode::kConstraint, StatusDetail::kRowid, "UNIQUE constraint failed: rowid");
  EXPECT_EQ(s.code(), StatusCode::kConstraint);
  EXPECT_EQ(s.detail(), StatusDetail::kRowid);
  EXPECT_STREQ(s.message(), "UNIQUE constraint failed: rowid");
  EXPECT_EQ(s, Status(StatusCode::kConstraint, StatusDetail::kPrimaryKey, "y"));
  static const char kMessage[] = "string or blob too big";
  const char* pointer = kMessage;
  const Status big = Status::FromStaticString(StatusCode::kLimitExceeded, pointer, StatusDetail::kTooBig);
  EXPECT_EQ(big.detail(), StatusDetail::kTooBig);
  EXPECT_EQ(big.message(), pointer);
}

TEST(StatusTest, EqualityComparesCodesOnly) {
  EXPECT_EQ(Status(StatusCode::kCorrupt, "bad checksum"),
            Status(StatusCode::kCorrupt, "bad page type"));
  EXPECT_NE(Status(StatusCode::kCorrupt, "x"), Status(StatusCode::kMisuse, "x"));
  EXPECT_EQ(Status(), Status::Ok());
}

TEST(StatusTest, CopyAndMoveLeaveSourceUnchanged) {
  Status source(StatusCode::kBusyTimeout, "timed out");
  const Status copy = source;
  const Status moved = std::move(source);
  EXPECT_EQ(copy.code(), StatusCode::kBusyTimeout);
  EXPECT_EQ(moved.code(), StatusCode::kBusyTimeout);
  // Status is trivially copyable, so a moved-from Status keeps its value.
  EXPECT_EQ(source.code(), StatusCode::kBusyTimeout);  // NOLINT(bugprone-use-after-move)
  EXPECT_STREQ(source.message(), "timed out");         // NOLINT(bugprone-use-after-move)
}

TEST(StatusTest, ToStringJoinsNameAndMessage) {
  EXPECT_EQ(Status().to_string(), "OK");
  EXPECT_EQ(Status(StatusCode::kLimitExceeded, "SQL text too long").to_string(),
            "LIMIT_EXCEEDED: SQL text too long");
  EXPECT_EQ(Status(StatusCode::kMisuse, "").to_string(), "MISUSE");
}

// Creating or copying a Status must never allocate or throw, so it can report
// NO_MEMORY and be used on any error path.
TEST(StatusTest, IsCheapAndCannotThrow) {
  EXPECT_TRUE(std::is_trivially_copyable<Status>::value);
  EXPECT_TRUE((std::is_nothrow_constructible<Status, StatusCode, const char (&)[6]>::value));
  EXPECT_TRUE(std::is_nothrow_default_constructible<Status>::value);
}

}  // namespace
}  // namespace sqlite_mt
