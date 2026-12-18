#include "sqlite_mt/version.h"

namespace sqlite_mt {

Version version() noexcept {
  return Version{SQLITE_MT_VERSION_MAJOR, SQLITE_MT_VERSION_MINOR,
                 SQLITE_MT_VERSION_PATCH};
}

const char* version_string() noexcept { return SQLITE_MT_VERSION_STRING; }

}  // namespace sqlite_mt
