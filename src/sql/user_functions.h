#ifndef SQLIO_SQL_USER_FUNCTIONS_H
#define SQLIO_SQL_USER_FUNCTIONS_H

// Functions an application registers on a connection (roadmap M6-2,
// sqlite3_create_function_v2): the parser's constant test and the binder
// look them up before the built-in ones, as sqlite3FindFunction searches
// the connection's functions before SQLite's own.

#include "core/result.h"
#include "sql/value.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sqlio {
namespace sql {

// What a registered function runs. Implementations call back into the
// application (the C ABI's xFunc, a Python callable).
class FunctionImpl {
 public:
  virtual ~FunctionImpl() = default;
  // A scalar call: the function's value for `args`, or the error it reported.
  virtual Result<Value> call(const std::vector<Value>& args) = 0;
};

struct FunctionDef {
  std::string name;  // as registered
  int arguments = -1;  // -1: any number
  // SQLITE_DETERMINISTIC: the same result for the same arguments. Such a
  // function counts as constant in the parser's constant test and does not
  // stop an autocommit statement from being retried (ADR-0008).
  bool deterministic = false;
  // Deterministic or SQLITE_INNOCUOUS: a call does not stop an autocommit
  // statement from being retried after a conflict (ADR-0008).
  bool keeps_retry = false;
  // xStep/xFinal: an aggregate (evaluated from M6-8b).
  bool aggregate = false;
  // Null for a removed function: SQLite keeps the removed entry, which still
  // wins the lookup (sqlite3FindFunction's match quality ignores whether it
  // has an implementation), so the name is "no such function" on the
  // connection, a built-in of that name and count included.
  std::shared_ptr<FunctionImpl> impl;
};

// The functions of one connection, by name (ASCII case-insensitive) and
// argument count. Used under the connection's lock only.
class FunctionRegistry {
 public:
  // The definition a call of `name` with `n` arguments uses: one registered
  // with exactly `n`, else one registered with -1 (sqlite3FindFunction's
  // match quality), else null.
  std::shared_ptr<const FunctionDef> find(std::string_view name, int n) const;
  // Whether any function of that name is registered (whatever its count).
  bool has_name(std::string_view name) const;
  // Whether exactly (name, arguments) is registered (a removed one too).
  bool has(std::string_view name, int arguments) const;

  // Adds or replaces (name, arguments); returns the replaced definition.
  std::shared_ptr<const FunctionDef> put(FunctionDef def);
  // Hides a built-in function of that name and count: an entry without an
  // implementation (as removing a built-in does in SQLite).
  void hide(std::string_view name, int arguments);
  // Removes (name, arguments), leaving its entry without an implementation
  // (see FunctionDef::impl); returns the removed definition, or null if it
  // was not there (then nothing changes).
  std::shared_ptr<const FunctionDef> remove(std::string_view name, int arguments);

  // Changes with every put or remove: a statement bound before binds again.
  std::uint64_t version() const noexcept { return version_; }

 private:
  static std::string key(std::string_view name);
  std::map<std::pair<std::string, int>, std::shared_ptr<const FunctionDef>> functions_;
  std::uint64_t version_ = 0;
};

}  // namespace sql
}  // namespace sqlio

#endif  // SQLIO_SQL_USER_FUNCTIONS_H
