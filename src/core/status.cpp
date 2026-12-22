#include "core/status.h"

namespace sqlite_mt {

const char* status_code_name(StatusCode code) noexcept {
  switch (code) {
    case StatusCode::kOk: return "OK";
    case StatusCode::kConflict: return "CONFLICT";
    case StatusCode::kConstraint: return "CONSTRAINT";
    case StatusCode::kBusyTimeout: return "BUSY_TIMEOUT";
    case StatusCode::kInterrupted: return "INTERRUPTED";
    case StatusCode::kSnapshotTooOld: return "SNAPSHOT_TOO_OLD";
    case StatusCode::kIoError: return "IO_ERROR";
    case StatusCode::kCommitOutcomeUnknown: return "COMMIT_OUTCOME_UNKNOWN";
    case StatusCode::kCorrupt: return "CORRUPT";
    case StatusCode::kIncompatibleFormat: return "INCOMPATIBLE_FORMAT";
    case StatusCode::kUnsupported: return "UNSUPPORTED";
    case StatusCode::kLimitExceeded: return "LIMIT_EXCEEDED";
    case StatusCode::kMisuse: return "MISUSE";
    case StatusCode::kNoMemory: return "NO_MEMORY";
    case StatusCode::kNotFound: return "NOT_FOUND";
    case StatusCode::kError: return "ERROR";
    case StatusCode::kMismatch: return "MISMATCH";
    case StatusCode::kAbort: return "ABORT";
    case StatusCode::kFull: return "FULL";
  }
  return "UNKNOWN";
}

std::string Status::to_string() const {
  std::string text = status_code_name(code_);
  if (message_[0] != '\0') {
    text += ": ";
    text += message_;
  }
  return text;
}

}  // namespace sqlite_mt
