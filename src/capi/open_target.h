#ifndef SQLITE_MT_CAPI_OPEN_TARGET_H
#define SQLITE_MT_CAPI_OPEN_TARGET_H

// What sqlite_mt_open_v2 opens (roadmap M4-10; ADR-0008 "M4": open flags,
// ":memory:" and URI filenames), decided as sqlite3_open_v2 and
// sqlite3ParseUri decide it:
// - flags: READONLY, READWRITE or READWRITE|CREATE, else MISUSE; NOMUTEX,
//   PRIVATECACHE, EXRESCODE, URI and MEMORY may be added; any other flag is
//   MISUSE (sqlite-mt has no shared cache, no full mutex and no other
//   flags to honour).
// - with URI, a name starting "file:" is a URI: the authority must be
//   empty or "localhost" ("invalid uri authority"); %HH escapes are
//   decoded (%00 ends the part it is in); the path ends at '?' or '#'.
//   Parameters: mode=ro|rw|rwc|memory ("no such access mode", or PERM
//   "access mode not allowed" when it asks for more than the flags);
//   cache=private, while cache=shared is refused (ERROR, no shared cache
//   until M6) and any other value is "no such cache mode"; vfs is
//   refused ("no such vfs": only the default); others are ignored, as
//   SQLite leaves them to its VFS. On Windows "/C:/x" is the path "C:/x".
// - ":memory:", an empty name and MEMORY (or mode=memory) give a private
//   in-memory database.

#include <string>

namespace sqlite_mt {
namespace capi {

struct OpenTarget {
  bool memory = false;
  std::string path;  // the file, unless memory
  bool read_only = false;
  bool create = false;
};

struct OpenDecision {
  int code = 0;               // SQLITE_MT_OK, or the open's result code
  const char* message = "";   // a fixed text for errmsg when code != OK
  OpenTarget target;
};

OpenDecision decide_open(const char* filename, int flags);

}  // namespace capi
}  // namespace sqlite_mt

#endif  // SQLITE_MT_CAPI_OPEN_TARGET_H
