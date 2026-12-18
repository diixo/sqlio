#ifndef MULTISQLITE_VERSION_H
#define MULTISQLITE_VERSION_H

#include "multisqlite/config.h"

namespace multisqlite {

struct Version {
  int major;
  int minor;
  int patch;
};

// Version of the engine library that is linked, which may differ from the
// headers the caller was compiled with.
Version version() noexcept;

// The same version as "major.minor.patch". The string has static storage
// duration and must not be freed.
const char* version_string() noexcept;

}  // namespace multisqlite

#endif  // MULTISQLITE_VERSION_H
