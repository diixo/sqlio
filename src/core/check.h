#ifndef SQLITE_MT_CORE_CHECK_H
#define SQLITE_MT_CORE_CHECK_H

#include "sqlite_mt/config.h"

namespace sqlite_mt {
namespace internal {

// Reports a violated precondition or invariant on stderr and aborts the
// process. Used for programming errors only; expected failures (I/O, bad
// input, conflicts) are reported through Status instead.
[[noreturn]] void check_failed(const char* file, int line, const char* condition,
                               const char* message) noexcept;

}  // namespace internal
}  // namespace sqlite_mt

// Active in every build type: a violated invariant must never continue into
// undefined behaviour (NFR-REL-01).
#define SQLITE_MT_CHECK(condition, message)                                \
  do {                                                                       \
    if (!(condition)) {                                                      \
      ::sqlite_mt::internal::check_failed(__FILE__, __LINE__, #condition,  \
                                            (message));                      \
    }                                                                        \
  } while (false)

#endif  // SQLITE_MT_CORE_CHECK_H
