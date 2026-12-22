#include "capi/open_target.h"

#include "sqlite_mt/sqlite_mt.h"

#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace capi {
namespace {

constexpr int kAccessMask = SQLITE_MT_OPEN_READONLY | SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_CREATE;
constexpr int kAllowed = kAccessMask | SQLITE_MT_OPEN_URI | SQLITE_MT_OPEN_MEMORY | SQLITE_MT_OPEN_NOMUTEX |
                         SQLITE_MT_OPEN_PRIVATECACHE | SQLITE_MT_OPEN_EXRESCODE;

OpenDecision failure(int code, const char* message) {
  OpenDecision d;
  d.code = code;
  d.message = message;
  return d;
}

int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

struct Uri {
  std::string path;
  std::vector<std::pair<std::string, std::string>> parameters;
};

// sqlite3ParseUri's copy loop: the path, then name=value parameters split
// at '&', with %HH decoded; %00 drops the rest of the part it is in; a
// parameter with an empty name is dropped (SQLite skips it while copying,
// which ends in the same parameters).
Uri split_uri(const char* uri, std::size_t start) {
  Uri out;
  enum State { kPath, kName, kValue } state = kPath;
  std::string name;
  std::string value;
  std::string* part = &out.path;
  const auto end_parameter = [&] {
    if (!name.empty()) out.parameters.emplace_back(std::move(name), std::move(value));
    name.clear();
    value.clear();
  };
  std::size_t i = start;
  while (uri[i] != '\0' && uri[i] != '#') {
    char c = uri[i++];
    if (c == '%' && hex_value(uri[i]) >= 0 && hex_value(uri[i + 1]) >= 0) {
      const int octet = hex_value(uri[i]) * 16 + hex_value(uri[i + 1]);
      i += 2;
      if (octet == 0) {
        while (uri[i] != '\0' && uri[i] != '#' && (state != kPath || uri[i] != '?') &&
               (state != kName || (uri[i] != '=' && uri[i] != '&')) && (state != kValue || uri[i] != '&')) {
          ++i;
        }
        continue;
      }
      part->push_back(static_cast<char>(octet));
      continue;
    }
    if (state == kName && (c == '&' || c == '=')) {
      if (c == '&') {
        end_parameter();
      } else {
        state = kValue;
        part = &value;
      }
      continue;
    }
    if ((state == kPath && c == '?') || (state == kValue && c == '&')) {
      if (state == kValue) end_parameter();
      state = kName;
      part = &name;
      continue;
    }
    part->push_back(c);
  }
  if (state != kPath) end_parameter();
  return out;
}

}  // namespace

OpenDecision decide_open(const char* filename, int flags) {
  // sqlite3_open_v2: the access bits must be RO, RW or RW|CREATE.
  if (((1 << (flags & 7)) & 0x46) == 0 || (flags & ~kAllowed) != 0) {
    return failure(SQLITE_MT_MISUSE, "bad parameter or other API misuse");
  }
  const char* name = filename != nullptr ? filename : "";
  OpenTarget target;
  int access = flags & kAccessMask;
  bool memory = (flags & SQLITE_MT_OPEN_MEMORY) != 0;
  if ((flags & SQLITE_MT_OPEN_URI) != 0 && std::strncmp(name, "file:", 5) == 0) {
    std::size_t start = 5;
    if (name[5] == '/' && name[6] == '/') {
      std::size_t i = 7;
      while (name[i] != '\0' && name[i] != '/') ++i;
      if (i != 7 && (i != 16 || std::strncmp(name + 7, "localhost", 9) != 0)) {
        return failure(SQLITE_MT_ERROR, "invalid uri authority");
      }
      start = i;
    }
    Uri uri = split_uri(name, start);
    for (const auto& [key, value] : uri.parameters) {
      if (key == "vfs") return failure(SQLITE_MT_ERROR, "no such vfs");
      if (key == "cache") {
        if (value == "shared") return failure(SQLITE_MT_ERROR, "shared cache is not supported");
        if (value != "private") return failure(SQLITE_MT_ERROR, "no such cache mode");
        continue;
      }
      if (key != "mode") continue;
      int mode = 0;
      if (value == "ro") mode = SQLITE_MT_OPEN_READONLY;
      if (value == "rw") mode = SQLITE_MT_OPEN_READWRITE;
      if (value == "rwc") mode = SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_CREATE;
      if (value == "memory") mode = SQLITE_MT_OPEN_MEMORY;
      if (mode == 0) return failure(SQLITE_MT_ERROR, "no such access mode");
      // As sqlite3ParseUri compares them: more access than the flags give.
      const int limit = (kAccessMask | SQLITE_MT_OPEN_MEMORY) & (access | (memory ? SQLITE_MT_OPEN_MEMORY : 0));
      if ((mode & ~SQLITE_MT_OPEN_MEMORY) > limit) return failure(SQLITE_MT_PERM, "access mode not allowed");
      if (mode == SQLITE_MT_OPEN_MEMORY) {
        memory = true;
        access = 0;  // the flags' access bits are replaced, as in SQLite
      } else {
        memory = false;
        access = mode;
      }
    }
    target.path = std::move(uri.path);
#if defined(_WIN32)
    // winFullPathname: "/C:/x" names the drive path "C:/x".
    if (target.path.size() >= 3 && target.path[0] == '/' && target.path[2] == ':' &&
        ((target.path[1] >= 'A' && target.path[1] <= 'Z') || (target.path[1] >= 'a' && target.path[1] <= 'z'))) {
      target.path.erase(0, 1);
    }
#endif
  } else {
    target.path = name;
  }
  if (target.path.empty() || target.path == ":memory:") memory = true;
  target.memory = memory;
  // mode=memory clears the access bits; such a database is read-write.
  target.read_only = (access & SQLITE_MT_OPEN_READONLY) != 0;
  target.create = (access & SQLITE_MT_OPEN_CREATE) != 0;
  if (memory) target.path.clear();
  OpenDecision d;
  d.code = SQLITE_MT_OK;
  d.target = std::move(target);
  return d;
}

}  // namespace capi
}  // namespace sqlite_mt
