#include "core/check.h"

#include <cstdio>
#include <cstdlib>

namespace multisqlite {
namespace internal {

void check_failed(const char* file, int line, const char* condition,
                  const char* message) noexcept {
  std::fprintf(stderr, "multisqlite: check failed: %s [%s] at %s:%d\n",
               message != nullptr ? message : "", condition, file, line);
  std::fflush(stderr);
  std::abort();
}

}  // namespace internal
}  // namespace multisqlite
