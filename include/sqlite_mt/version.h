#ifndef SQLITE_MT_VERSION_H
#define SQLITE_MT_VERSION_H

#include "sqlite_mt/config.h"

namespace sqlite_mt {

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

}  // namespace sqlite_mt

#endif  // SQLITE_MT_VERSION_H
