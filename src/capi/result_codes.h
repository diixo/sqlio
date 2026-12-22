#ifndef SQLITE_MT_CAPI_RESULT_CODES_H
#define SQLITE_MT_CAPI_RESULT_CODES_H

// sqlite-mt statuses as SQLite's result codes (ADR-0008's table, ADR-0010;
// roadmap M4-10), and SQLite's generic texts for them (sqlite3ErrStr).

#include "core/status.h"

namespace sqlite_mt {
namespace capi {

// The extended result code for `status` (SQLITE_MT_OK for OK):
//   CONFLICT              SQLITE_BUSY_SNAPSHOT
//   BUSY_TIMEOUT          SQLITE_BUSY
//   SNAPSHOT_TOO_OLD      SQLITE_ABORT
//   ABORT                 SQLITE_ABORT_ROLLBACK
//   CONSTRAINT            SQLITE_CONSTRAINT_PRIMARYKEY or _ROWID by its
//                         detail, else SQLITE_CONSTRAINT
//   MISMATCH, ERROR, FULL, INTERRUPTED, CORRUPT, NO_MEMORY, MISUSE
//                         SQLITE_MISMATCH, _ERROR, _FULL, _INTERRUPT,
//                         _CORRUPT, _NOMEM, _MISUSE
//   IO_ERROR              SQLITE_IOERR
//   COMMIT_OUTCOME_UNKNOWN SQLITE_IOERR_FSYNC
//   INCOMPATIBLE_FORMAT   SQLITE_NOTADB
//   UNSUPPORTED           SQLITE_READONLY with the read-only detail, else
//                         SQLITE_ERROR
//   LIMIT_EXCEEDED        SQLITE_TOOBIG or SQLITE_RANGE by its detail,
//                         else SQLITE_ERROR
//   NOT_FOUND             SQLITE_CANTOPEN
int extended_code(const Status& status) noexcept;

// sqlite3ErrStr: SQLite's text for a result code (primary or extended).
const char* error_string(int code) noexcept;

}  // namespace capi
}  // namespace sqlite_mt

#endif  // SQLITE_MT_CAPI_RESULT_CODES_H
