#include "core/check.h"

#include <cstdio>
#include <cstdlib>

namespace sqlite_mt {
namespace internal {

void check_failed(const char* file, int line, const char* condition,
                  const char* message) noexcept {
  std::fprintf(stderr, "sqlite-mt: check failed: %s [%s] at %s:%d\n",
               message != nullptr ? message : "", condition, file, line);
  std::fflush(stderr);
  std::abort();
}

}  // namespace internal
}  // namespace sqlite_mt
