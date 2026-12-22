#include "capi/result_codes.h"

#include "sqlite_mt/sqlite_mt.h"

namespace sqlite_mt {
namespace capi {

int extended_code(const Status& status) noexcept {
  switch (status.code()) {
    case StatusCode::kOk: return SQLITE_MT_OK;
    case StatusCode::kConflict: return SQLITE_MT_BUSY_SNAPSHOT;
    case StatusCode::kBusyTimeout: return SQLITE_MT_BUSY;
    case StatusCode::kSnapshotTooOld: return SQLITE_MT_ABORT;
    case StatusCode::kAbort: return SQLITE_MT_ABORT_ROLLBACK;
    case StatusCode::kConstraint:
      if (status.detail() == StatusDetail::kPrimaryKey) return SQLITE_MT_CONSTRAINT_PRIMARYKEY;
      if (status.detail() == StatusDetail::kRowid) return SQLITE_MT_CONSTRAINT_ROWID;
      return SQLITE_MT_CONSTRAINT;
    case StatusCode::kMismatch: return SQLITE_MT_MISMATCH;
    case StatusCode::kError: return SQLITE_MT_ERROR;
    case StatusCode::kFull: return SQLITE_MT_FULL;
    case StatusCode::kInterrupted: return SQLITE_MT_INTERRUPT;
    case StatusCode::kIoError: return SQLITE_MT_IOERR;
    case StatusCode::kCommitOutcomeUnknown: return SQLITE_MT_IOERR_FSYNC;
    case StatusCode::kCorrupt: return SQLITE_MT_CORRUPT;
    case StatusCode::kIncompatibleFormat: return SQLITE_MT_NOTADB;
    case StatusCode::kUnsupported:
      return status.detail() == StatusDetail::kReadOnly ? SQLITE_MT_READONLY : SQLITE_MT_ERROR;
    case StatusCode::kLimitExceeded:
      if (status.detail() == StatusDetail::kTooBig) return SQLITE_MT_TOOBIG;
      if (status.detail() == StatusDetail::kRange) return SQLITE_MT_RANGE;
      return SQLITE_MT_ERROR;
    case StatusCode::kMisuse: return SQLITE_MT_MISUSE;
    case StatusCode::kNoMemory: return SQLITE_MT_NOMEM;
    case StatusCode::kNotFound: return SQLITE_MT_CANTOPEN;
  }
  return SQLITE_MT_ERROR;
}

const char* error_string(int code) noexcept {
  static const char* const kPrimary[] = {
      "not an error",                          // OK
      "SQL logic error",                       // ERROR
      nullptr,                                 // INTERNAL
      "access permission denied",              // PERM
      "query aborted",                         // ABORT
      "database is locked",                    // BUSY
      "database table is locked",              // LOCKED
      "out of memory",                         // NOMEM
      "attempt to write a readonly database",  // READONLY
      "interrupted",                           // INTERRUPT
      "disk I/O error",                        // IOERR
      "database disk image is malformed",      // CORRUPT
      "unknown operation",                     // NOTFOUND
      "database or disk is full",              // FULL
      "unable to open database file",          // CANTOPEN
      "locking protocol",                      // PROTOCOL
      nullptr,                                 // EMPTY
      "database schema has changed",           // SCHEMA
      "string or blob too big",                // TOOBIG
      "constraint failed",                     // CONSTRAINT
      "datatype mismatch",                     // MISMATCH
      "bad parameter or other API misuse",     // MISUSE
      nullptr,                                 // NOLFS
      "authorization denied",                  // AUTH
      nullptr,                                 // FORMAT
      "column index out of range",             // RANGE
      "file is not a database",                // NOTADB
      "notification message",                  // NOTICE
      "warning message",                       // WARNING
  };
  switch (code) {
    case SQLITE_MT_ABORT_ROLLBACK: return "abort due to ROLLBACK";
    case SQLITE_MT_ROW: return "another row available";
    case SQLITE_MT_DONE: return "no more rows available";
    default: break;
  }
  const int primary = code & 0xff;
  if (primary < static_cast<int>(sizeof(kPrimary) / sizeof(kPrimary[0])) && kPrimary[primary] != nullptr) {
    return kPrimary[primary];
  }
  return "unknown error";
}

}  // namespace capi
}  // namespace sqlite_mt
