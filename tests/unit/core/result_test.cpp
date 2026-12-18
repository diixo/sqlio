// Result<T> and the propagation macros (roadmap M1-3; FR-TX-06).

#include "core/result.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace multisqlite {
namespace {

Result<int> parse_digit(char c) {
  if (c < '0' || c > '9') {
    return Status(StatusCode::kCorrupt, "not a digit");
  }
  return c - '0';
}

TEST(ResultTest, HoldsValue) {
  const Result<int> r = parse_digit('7');
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.status(), Status::Ok());
  EXPECT_EQ(r.value(), 7);
  EXPECT_EQ(*r, 7);
}

TEST(ResultTest, HoldsError) {
  const Result<int> r = parse_digit('x');
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.status().code(), StatusCode::kCorrupt);
  EXPECT_STREQ(r.status().message(), "not a digit");
}

TEST(ResultTest, ValueOrReturnsFallbackOnError) {
  EXPECT_EQ(parse_digit('3').value_or(-1), 3);
  EXPECT_EQ(parse_digit('?').value_or(-1), -1);
}

TEST(ResultTest, ArrowAccessesMembers) {
  const Result<std::string> r(std::string("abc"));
  EXPECT_EQ(r->size(), 3u);
}

TEST(ResultTest, MutableValueCanBeChanged) {
  Result<std::string> r(std::string("abc"));
  r.value() += "d";
  *r += "e";
  EXPECT_EQ(r.value(), "abcde");
}

TEST(ResultTest, MutableArrowAndRvalueStar) {
  Result<std::string> r(std::string("ab"));
  r->push_back('c');
  EXPECT_EQ(r.value(), "abc");
  const std::string moved = *std::move(r);
  EXPECT_EQ(moved, "abc");
}

// Only conversions that are implicit for T itself are implicit for Result<T>.
TEST(ResultTest, ExplicitConversionsStayExplicit) {
  EXPECT_FALSE((std::is_convertible<int, Result<std::vector<int>>>::value));
  EXPECT_FALSE((std::is_convertible<std::optional<int>, Result<bool>>::value));
  EXPECT_FALSE((std::is_convertible<int*, Result<std::unique_ptr<int>>>::value));
  EXPECT_TRUE((std::is_convertible<const char*, Result<std::string>>::value));
  EXPECT_TRUE((std::is_convertible<int, Result<long long>>::value));
  // Still available when spelled out.
  const Result<std::vector<int>> r(3);
  EXPECT_EQ(r.value().size(), 3u);
}

TEST(ResultTest, ValueOrOnRvalueMovesMoveOnlyValue) {
  std::unique_ptr<int> p =
      Result<std::unique_ptr<int>>(std::make_unique<int>(4)).value_or(nullptr);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(*p, 4);
  std::unique_ptr<int> q =
      Result<std::unique_ptr<int>>(Status(StatusCode::kCorrupt, "x")).value_or(nullptr);
  EXPECT_EQ(q, nullptr);
}

TEST(ResultTest, MoveOnlyValueCanBeMovedOut) {
  Result<std::unique_ptr<int>> r(std::make_unique<int>(5));
  ASSERT_TRUE(r.ok());
  std::unique_ptr<int> p = std::move(r).value();
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(*p, 5);
}

TEST(ResultTest, MovedFromResultKeepsItsState) {
  Result<std::string> source(std::string("payload"));
  Result<std::string> target = std::move(source);
  EXPECT_EQ(target.value(), "payload");
  // The moved-from Result still holds a value (a moved-from string); it can
  // be inspected and reassigned safely.
  EXPECT_TRUE(source.ok());  // NOLINT(bugprone-use-after-move)
  source = Result<std::string>(std::string("again"));
  EXPECT_EQ(source.value(), "again");

  Result<std::string> error_source(Status(StatusCode::kIoError, "short read"));
  Result<std::string> error_target = std::move(error_source);
  EXPECT_EQ(error_target.status().code(), StatusCode::kIoError);
  EXPECT_EQ(error_source.status().code(), StatusCode::kIoError);  // NOLINT(bugprone-use-after-move)
}

TEST(ResultTest, CopyAndAssignBetweenValueAndError) {
  Result<std::string> a(std::string("x"));
  const Result<std::string> b(Status(StatusCode::kMisuse, "bad call"));
  a = b;
  EXPECT_FALSE(a.ok());
  EXPECT_EQ(a.status().code(), StatusCode::kMisuse);
  a = Result<std::string>(std::string("y"));
  EXPECT_EQ(a.value(), "y");
}

// --- Propagation macros -----------------------------------------------------

Status check_digit(char c) {
  MULTISQLITE_RETURN_IF_ERROR(parse_digit(c).status());
  return Status::Ok();
}

TEST(PropagationTest, ReturnIfErrorPassesErrorsThrough) {
  EXPECT_TRUE(check_digit('1').ok());
  EXPECT_EQ(check_digit('z').code(), StatusCode::kCorrupt);
}

Result<int> digit_plus_one(char c) {
  MULTISQLITE_RETURN_IF_ERROR(check_digit(c));
  return parse_digit(c).value() + 1;
}

TEST(PropagationTest, ReturnIfErrorWorksInResultFunctions) {
  EXPECT_EQ(digit_plus_one('4').value(), 5);
  EXPECT_EQ(digit_plus_one('q').status().code(), StatusCode::kCorrupt);
}

Result<int> add_digits(char a, char b) {
  MULTISQLITE_ASSIGN_OR_RETURN(const int x, parse_digit(a));
  MULTISQLITE_ASSIGN_OR_RETURN(const int y, parse_digit(b));
  return x + y;
}

TEST(PropagationTest, AssignOrReturnUnwrapsOrReturnsFirstError) {
  EXPECT_EQ(add_digits('2', '3').value(), 5);
  EXPECT_EQ(add_digits('a', '3').status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(add_digits('2', 'b').status().code(), StatusCode::kCorrupt);
}

Status take_ownership(std::unique_ptr<int>* out) {
  MULTISQLITE_ASSIGN_OR_RETURN(*out, Result<std::unique_ptr<int>>(std::make_unique<int>(9)));
  return Status::Ok();
}

Status store_digit(char c, int* out) {
  MULTISQLITE_ASSIGN_OR_RETURN(*out, parse_digit(c));
  return Status::Ok();
}

TEST(PropagationTest, AssignOrReturnInStatusFunctionReturnsErrorUntouched) {
  int out = -1;
  EXPECT_TRUE(store_digit('8', &out).ok());
  EXPECT_EQ(out, 8);
  out = -1;
  EXPECT_EQ(store_digit('!', &out).code(), StatusCode::kCorrupt);
  EXPECT_EQ(out, -1);
}

TEST(PropagationTest, AssignOrReturnMovesIntoExistingVariable) {
  std::unique_ptr<int> p;
  ASSERT_TRUE(take_ownership(&p).ok());
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(*p, 9);
}

int evaluations = 0;
Result<int> counted() {
  ++evaluations;
  return 1;
}

Status use_counted() {
  MULTISQLITE_ASSIGN_OR_RETURN(const int v, counted());
  return v == 1 ? Status::Ok() : Status(StatusCode::kMisuse, "wrong value");
}

TEST(PropagationTest, ExpressionIsEvaluatedOnce) {
  evaluations = 0;
  ASSERT_TRUE(use_counted().ok());
  EXPECT_EQ(evaluations, 1);
}

// --- Misuse is a fail-fast abort, never undefined behaviour -----------------

using ResultDeathTest = ::testing::Test;

TEST_F(ResultDeathTest, ValueOfErrorAborts) {
  const Result<int> r(Status(StatusCode::kIoError, "x"));
  EXPECT_DEATH((void)r.value(), "value\\(\\) called on an error Result");
}

TEST_F(ResultDeathTest, EveryValueAccessorAbortsOnError) {
  EXPECT_DEATH(
      {
        Result<std::string> r(Status(StatusCode::kIoError, "x"));
        (void)r.value();
      },
      "value\\(\\) called on an error Result");
  EXPECT_DEATH((void)Result<std::string>(Status(StatusCode::kIoError, "x")).value(),
               "value\\(\\) called on an error Result");
  EXPECT_DEATH(
      {
        Result<std::string> r(Status(StatusCode::kIoError, "x"));
        (void)*r;
      },
      "value\\(\\) called on an error Result");
  EXPECT_DEATH(
      {
        Result<std::string> r(Status(StatusCode::kIoError, "x"));
        (void)r->size();
      },
      "value\\(\\) called on an error Result");
}

TEST_F(ResultDeathTest, ConstructingFromOkStatusAborts) {
  EXPECT_DEATH((void)Result<int>(Status::Ok()), "constructed from an OK Status");
}

}  // namespace
}  // namespace multisqlite
