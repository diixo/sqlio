#ifndef MULTISQLITE_CORE_RESULT_H
#define MULTISQLITE_CORE_RESULT_H

#include "core/check.h"
#include "core/status.h"

#include <type_traits>
#include <utility>
#include <variant>

namespace multisqlite {

// Either a value of type T or an error Status (std::expected is C++23).
//
// - Constructed from a value (implicitly when the value converts implicitly
//   to T), or implicitly from a non-OK Status. Building a
//   Result from an OK Status is a programming error and aborts.
// - value(), operator* and operator-> abort if the Result holds an error;
//   check ok() first. They never fall into undefined behaviour.
// - A moved-from Result keeps whether it held a value or an error; a held
//   value is in T's moved-from state.
template <typename T>
class [[nodiscard]] Result {
  static_assert(!std::is_reference<T>::value, "Result<T&> is not supported");
  static_assert(!std::is_same<std::decay_t<T>, Status>::value,
                "use Status instead of Result<Status>");

  template <typename U>
  using is_value_source = std::integral_constant<
      bool, std::is_constructible<T, U&&>::value &&
                !std::is_same<std::decay_t<U>, Result>::value &&
                !std::is_same<std::decay_t<U>, Status>::value>;

 public:
  // Like std::optional: implicit when U converts implicitly to T, explicit
  // when T only has an explicit constructor from U (so `return 10;` cannot
  // silently build a Result<std::vector<int>> of ten elements).
  template <typename U = T,
            std::enable_if_t<is_value_source<U>::value &&
                                 std::is_convertible<U&&, T>::value,
                             int> = 0>
  Result(U&& value)  // NOLINT(google-explicit-constructor): implicit by design
      : storage_(std::in_place_index<kValue>, std::forward<U>(value)) {}

  template <typename U = T,
            std::enable_if_t<is_value_source<U>::value &&
                                 !std::is_convertible<U&&, T>::value,
                             int> = 0>
  explicit Result(U&& value)
      : storage_(std::in_place_index<kValue>, std::forward<U>(value)) {}

  Result(Status status) noexcept  // NOLINT(google-explicit-constructor)
      : storage_(std::in_place_index<kError>, status) {
    MULTISQLITE_CHECK(!status.ok(), "Result constructed from an OK Status");
  }

  bool ok() const noexcept { return storage_.index() == kValue; }

  // Status::Ok() when a value is held. A Result left without a value by an
  // exception thrown while assigning a new value aborts here instead of
  // reading an empty variant.
  Status status() const noexcept {
    if (ok()) {
      return Status::Ok();
    }
    MULTISQLITE_CHECK(!storage_.valueless_by_exception(),
                      "Result is empty after an exception during assignment");
    return *std::get_if<kError>(&storage_);
  }

  T& value() & {
    check_has_value();
    return *std::get_if<kValue>(&storage_);
  }
  const T& value() const& {
    check_has_value();
    return *std::get_if<kValue>(&storage_);
  }
  T&& value() && {
    check_has_value();
    return std::move(*std::get_if<kValue>(&storage_));
  }

  template <typename U>
  T value_or(U&& fallback) const& {
    return ok() ? *std::get_if<kValue>(&storage_)
                : static_cast<T>(std::forward<U>(fallback));
  }
  template <typename U>
  T value_or(U&& fallback) && {
    return ok() ? std::move(*std::get_if<kValue>(&storage_))
                : static_cast<T>(std::forward<U>(fallback));
  }

  T& operator*() & { return value(); }
  const T& operator*() const& { return value(); }
  T&& operator*() && { return std::move(*this).value(); }
  T* operator->() { return &value(); }
  const T* operator->() const { return &value(); }

 private:
  static constexpr std::size_t kError = 0;
  static constexpr std::size_t kValue = 1;

  void check_has_value() const noexcept {
    MULTISQLITE_CHECK(ok(), "value() called on an error Result");
  }

  std::variant<Status, T> storage_;
};

}  // namespace multisqlite

#define MULTISQLITE_INTERNAL_CONCAT_INNER(a, b) a##b
#define MULTISQLITE_INTERNAL_CONCAT(a, b) MULTISQLITE_INTERNAL_CONCAT_INNER(a, b)

// Evaluates `expr` (a Result<T>) once. On error, returns its Status from the
// enclosing function; otherwise moves the value into `lhs`, which may be a
// declaration (`const int x`) or an existing lvalue (`*out`).
// Limitations: `lhs` must not contain unparenthesised commas, and two uses
// must not share a source line.
#define MULTISQLITE_ASSIGN_OR_RETURN(lhs, expr)                               \
  MULTISQLITE_INTERNAL_ASSIGN_OR_RETURN(                                      \
      MULTISQLITE_INTERNAL_CONCAT(multisqlite_result_, __LINE__), lhs, expr)

#define MULTISQLITE_INTERNAL_ASSIGN_OR_RETURN(tmp, lhs, expr) \
  auto tmp = (expr);                                          \
  if (!tmp.ok()) {                                            \
    return tmp.status();                                      \
  }                                                           \
  lhs = std::move(tmp).value()

#endif  // MULTISQLITE_CORE_RESULT_H
