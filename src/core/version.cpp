#include "multisqlite/version.h"

namespace multisqlite {

Version version() noexcept {
  return Version{MULTISQLITE_VERSION_MAJOR, MULTISQLITE_VERSION_MINOR,
                 MULTISQLITE_VERSION_PATCH};
}

const char* version_string() noexcept { return MULTISQLITE_VERSION_STRING; }

}  // namespace multisqlite
