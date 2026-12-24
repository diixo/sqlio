#ifndef SQLIO_CAPI_TESTING_H
#define SQLIO_CAPI_TESTING_H

// For tests only (not exported): a C ABI connection over an engine the
// caller opened, for example on a MemoryVfs with fault injection, so the
// I/O rows of the result-code table can be provoked. The engine must
// outlive the connection; `flags` as sqlio_open_v2's (READONLY makes
// the connection read-only; EXRESCODE turns extended codes on).

#include "sqlio/sqlio.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

namespace sqlio {
namespace capi {

int open_over(Database& engine, int flags, sqlio_db** db);

// The MemoryVfs under a ":memory:" connection, or null for a file's.
const sqlio::MemoryVfs* memory_vfs_of(const sqlio_db* db);

// The live session's timeout, or -1 before a deferred open completes.
int busy_timeout_ms(const sqlio_db* db);

}  // namespace capi
}  // namespace sqlio

#endif  // SQLIO_CAPI_TESTING_H
