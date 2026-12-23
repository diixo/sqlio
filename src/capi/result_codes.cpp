#include "capi/result_codes.h"

#include "sqlio/sqlio.h"

namespace sqlio {
namespace capi {

int extended_code(const Status& status) noexcept {
  switch (status.code()) {
    case StatusCode::kOk: return SQLIO_OK;
    case StatusCode::kConflict: return SQLIO_BUSY_SNAPSHOT;
    case StatusCode::kBusyTimeout: return SQLIO_BUSY;
    case StatusCode::kSnapshotTooOld: return SQLIO_ABORT;
    case StatusCode::kAbort: return SQLIO_ABORT_ROLLBACK;
    case StatusCode::kConstraint:
      if (status.detail() == StatusDetail::kPrimaryKey) return SQLIO_CONSTRAINT_PRIMARYKEY;
      if (status.detail() == StatusDetail::kRowid) return SQLIO_CONSTRAINT_ROWID;
      return SQLIO_CONSTRAINT;
    case StatusCode::kMismatch: return SQLIO_MISMATCH;
    case StatusCode::kError: return SQLIO_ERROR;
    case StatusCode::kFull: return SQLIO_FULL;
    case StatusCode::kInterrupted: return SQLIO_INTERRUPT;
    case StatusCode::kIoError: return SQLIO_IOERR;
    case StatusCode::kCommitOutcomeUnknown: return SQLIO_IOERR_FSYNC;
    case StatusCode::kCorrupt: return SQLIO_CORRUPT;
    case StatusCode::kIncompatibleFormat: return SQLIO_NOTADB;
    case StatusCode::kUnsupported:
      return status.detail() == StatusDetail::kReadOnly ? SQLIO_READONLY : SQLIO_ERROR;
    case StatusCode::kLimitExceeded:
      if (status.detail() == StatusDetail::kTooBig) return SQLIO_TOOBIG;
      if (status.detail() == StatusDetail::kRange) return SQLIO_RANGE;
      return SQLIO_ERROR;
    case StatusCode::kMisuse: return SQLIO_MISUSE;
    case StatusCode::kNoMemory: return SQLIO_NOMEM;
    case StatusCode::kNotFound: return SQLIO_CANTOPEN;
  }
  return SQLIO_ERROR;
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
    case SQLIO_ABORT_ROLLBACK: return "abort due to ROLLBACK";
    case SQLIO_ROW: return "another row available";
    case SQLIO_DONE: return "no more rows available";
    default: break;
  }
  const int primary = code & 0xff;
  if (primary < static_cast<int>(sizeof(kPrimary) / sizeof(kPrimary[0])) && kPrimary[primary] != nullptr) {
    return kPrimary[primary];
  }
  return "unknown error";
}

}  // namespace capi
}  // namespace sqlio
