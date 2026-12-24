// Engine resource limits (roadmap M1-3; NFR-SEC-02).

#include "core/limits.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

namespace sqlio {
namespace {

TEST(LimitsTest, DefaultsAreValid) {
  const Limits limits;
  EXPECT_TRUE(limits.validate().ok());
}

TEST(LimitsTest, DefaultsAreDocumentedValues) {
  const Limits limits;
  EXPECT_EQ(limits.max_sql_length, 1000000000u);  // SQLite's
  EXPECT_EQ(limits.max_bind_parameters, 32766u);
  EXPECT_EQ(limits.max_value_size, 1000000000u);  // SQLite's
  EXPECT_EQ(limits.max_expression_depth, 1000u);
  EXPECT_EQ(limits.page_size, 4096u);
  EXPECT_EQ(limits.max_cache_memory, 256u * 1024 * 1024);
  EXPECT_EQ(limits.max_active_snapshots, 4096u);
  EXPECT_EQ(limits.max_worker_threads, 0u);  // 0 = number of hardware threads
  EXPECT_EQ(limits.max_result_buffer, std::uint64_t{1} << 30);
}

// Each limit must be positive (where 0 has no special meaning) and below its
// hard ceiling; an invalid configuration is a caller error (MISUSE).
TEST(LimitsTest, ZeroIsRejectedWhereItHasNoMeaning) {
  auto expect_misuse = [](void (*mutate)(Limits&)) {
    Limits limits;
    mutate(limits);
    EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);
  };
  expect_misuse([](Limits& l) { l.max_sql_length = 0; });
  expect_misuse([](Limits& l) { l.max_bind_parameters = 0; });
  expect_misuse([](Limits& l) { l.max_value_size = 0; });
  expect_misuse([](Limits& l) { l.max_expression_depth = 0; });
  expect_misuse([](Limits& l) { l.max_cache_memory = 0; });
  expect_misuse([](Limits& l) { l.max_active_snapshots = 0; });
  expect_misuse([](Limits& l) { l.max_result_buffer = 0; });
}

TEST(LimitsTest, ValuesAboveHardCeilingsAreRejected) {
  Limits limits;
  limits.max_sql_length = Limits::kMaxSqlLengthCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);

  limits = Limits();
  limits.max_value_size = Limits::kMaxValueSizeCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);

  limits = Limits();
  limits.max_bind_parameters = Limits::kMaxBindParametersCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);

  limits = Limits();
  limits.max_expression_depth = Limits::kMaxExpressionDepthCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);

  limits = Limits();
  limits.max_worker_threads = Limits::kMaxWorkerThreadsCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);

  limits = Limits();
  limits.max_cache_memory = Limits::kMaxCacheMemoryCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);

  limits = Limits();
  limits.max_active_snapshots = Limits::kMaxActiveSnapshotsCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);

  limits = Limits();
  limits.max_result_buffer = Limits::kMaxResultBufferCeiling + 1;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);
}

TEST(LimitsTest, CeilingsThemselvesAreAccepted) {
  Limits limits;
  limits.max_sql_length = Limits::kMaxSqlLengthCeiling;
  limits.max_value_size = Limits::kMaxValueSizeCeiling;
  limits.max_bind_parameters = Limits::kMaxBindParametersCeiling;
  limits.max_expression_depth = Limits::kMaxExpressionDepthCeiling;
  limits.max_worker_threads = Limits::kMaxWorkerThreadsCeiling;
  limits.max_cache_memory = Limits::kMaxCacheMemoryCeiling;
  limits.max_active_snapshots = Limits::kMaxActiveSnapshotsCeiling;
  limits.max_result_buffer = Limits::kMaxResultBufferCeiling;
  EXPECT_TRUE(limits.validate().ok());
}

TEST(LimitsTest, PageSizeMustBePowerOfTwoBetween512And65536) {
  Limits limits;
  for (std::uint32_t ok : {512u, 1024u, 4096u, 65536u}) {
    limits.page_size = ok;
    EXPECT_TRUE(limits.validate().ok()) << ok;
  }
  for (std::uint32_t bad : {0u, 256u, 3000u, 4095u, 131072u}) {
    limits.page_size = bad;
    EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse) << bad;
  }
}

TEST(LimitsTest, ResultBufferMustHoldAtLeastOneValue) {
  Limits limits;
  limits.max_value_size = 1024;
  limits.max_result_buffer = 1023;
  EXPECT_EQ(limits.validate().code(), StatusCode::kMisuse);
  limits.max_result_buffer = 1024;
  EXPECT_TRUE(limits.validate().ok());
}

TEST(LimitsTest, CheckReportsLimitExceededOnlyAboveTheLimit) {
  EXPECT_TRUE(check_limit(10, 10, "SQL text is too long").ok());
  const Status s = check_limit(11, 10, "SQL text is too long");
  EXPECT_EQ(s.code(), StatusCode::kLimitExceeded);
  EXPECT_STREQ(s.message(), "SQL text is too long");
  EXPECT_EQ(check_limit(std::numeric_limits<std::uint64_t>::max(), 10, "x").code(),
            StatusCode::kLimitExceeded);
}

}  // namespace
}  // namespace sqlio
