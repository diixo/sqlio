// An application's view of the C++ facade (M4-10b): the public headers
// compiled as C++20, without the engine's own build definitions, with all
// warnings as errors. It also runs a statement, so the link is checked too.

#include "sqlite_mt/sqlite_mt.hpp"

#include <cstdio>

int main() {
  try {
    sqlite_mt::cxx::Connection db(":memory:");
    db.exec("CREATE TABLE t(a)");
    sqlite_mt::cxx::Statement insert = db.prepare("INSERT INTO t VALUES (?)");
    insert.bind(1, 42u).step();
    sqlite_mt::cxx::Statement select = db.prepare("SELECT a FROM t");
    if (!select.step() || select.column_int64(0) != 42) return 1;
    return 0;
  } catch (const sqlite_mt::cxx::Error& e) {
    std::fprintf(stderr, "%d: %s\n", e.extended_code(), e.what());
    return 1;
  }
}
