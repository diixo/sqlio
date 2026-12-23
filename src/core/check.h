#ifndef SQLIO_CORE_CHECK_H
#define SQLIO_CORE_CHECK_H

#include "sqlio/config.h"

namespace sqlio {
namespace internal {

// Reports a violated precondition or invariant on stderr and aborts the
// process. Used for programming errors only; expected failures (I/O, bad
// input, conflicts) are reported through Status instead.
[[noreturn]] void check_failed(const char* file, int line, const char* condition,
                               const char* message) noexcept;

}  // namespace internal
}  // namespace sqlio

// Active in every build type: a violated invariant must never continue into
// undefined behaviour (NFR-REL-01).
#define SQLIO_CHECK(condition, message)                                \
  do {                                                                       \
    if (!(condition)) {                                                      \
      ::sqlio::internal::check_failed(__FILE__, __LINE__, #condition,  \
                                            (message));                      \
    }                                                                        \
  } while (false)

#endif  // SQLIO_CORE_CHECK_H
