#ifndef MULTISQLITE_CORE_CHECK_H
#define MULTISQLITE_CORE_CHECK_H

#include "multisqlite/config.h"

namespace multisqlite {
namespace internal {

// Reports a violated precondition or invariant on stderr and aborts the
// process. Used for programming errors only; expected failures (I/O, bad
// input, conflicts) are reported through Status instead.
[[noreturn]] void check_failed(const char* file, int line, const char* condition,
                               const char* message) noexcept;

}  // namespace internal
}  // namespace multisqlite

// Active in every build type: a violated invariant must never continue into
// undefined behaviour (NFR-REL-01).
#define MULTISQLITE_CHECK(condition, message)                                \
  do {                                                                       \
    if (!(condition)) {                                                      \
      ::multisqlite::internal::check_failed(__FILE__, __LINE__, #condition,  \
                                            (message));                      \
    }                                                                        \
  } while (false)

#endif  // MULTISQLITE_CORE_CHECK_H
