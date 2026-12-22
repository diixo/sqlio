#ifndef SQLITE_MT_CAPI_TESTING_H
#define SQLITE_MT_CAPI_TESTING_H

// For tests only (not exported): a C ABI connection over an engine the
// caller opened, for example on a MemoryVfs with fault injection, so the
// I/O rows of the result-code table can be provoked. The engine must
// outlive the connection; `flags` as sqlite_mt_open_v2's (READONLY makes
// the connection read-only; EXRESCODE turns extended codes on).

#include "sqlite_mt/sqlite_mt.h"
#include "transaction/database.h"

namespace sqlite_mt {
namespace capi {

int open_over(Database& engine, int flags, sqlite_mt_db** db);

}  // namespace capi
}  // namespace sqlite_mt

#endif  // SQLITE_MT_CAPI_TESTING_H
