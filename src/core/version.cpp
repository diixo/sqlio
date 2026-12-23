#include "sqlio/version.h"

namespace sqlio {

Version version() noexcept {
  return Version{SQLIO_VERSION_MAJOR, SQLIO_VERSION_MINOR,
                 SQLIO_VERSION_PATCH};
}

const char* version_string() noexcept { return SQLIO_VERSION_STRING; }

}  // namespace sqlio
