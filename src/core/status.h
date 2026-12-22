#ifndef SQLITE_MT_CORE_STATUS_H
#define SQLITE_MT_CORE_STATUS_H

#include "sqlite_mt/config.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace sqlite_mt {

// Outcome classes (docs/architecture.md §2, FR-TX-06). The numeric values
// will be exposed by the C ABI (M4): append new codes at the end and never
// renumber existing ones.
enum class StatusCode : std::uint8_t {
  kOk = 0,
  kConflict = 1,              // serialization conflict; transaction rolled back
  kConstraint = 2,            // constraint violated (e.g. uniqueness)
  kBusyTimeout = 3,           // a wait exceeded the configured timeout
  kInterrupted = 4,           // cancelled through interrupt()
  kSnapshotTooOld = 5,        // snapshot expired by the long-reader limit
  kIoError = 6,               // I/O failed; outcome is known
  kCommitOutcomeUnknown = 7,  // commit may or may not be durable
  kCorrupt = 8,               // file or record content is invalid
  kIncompatibleFormat = 9,    // file format or version not supported
  kUnsupported = 10,          // feature not implemented
  kLimitExceeded = 11,        // a configured resource limit was reached
  kMisuse = 12,               // API used incorrectly by the caller
  kNoMemory = 13,             // allocation failed
  kNotFound = 14,             // file or object does not exist
  kError = 15,                // SQL error: syntax, unknown name, function error (ADR-0008)
  kMismatch = 16,             // datatype mismatch: a rowid, LIMIT or OFFSET that is no integer (SQLITE_MISMATCH)
  kAbort = 17,                // a statement's transaction was rolled back under it (SQLITE_ABORT_ROLLBACK)
  kFull = 18,                 // no rowid or page left (SQLITE_FULL; ADR-0008)
};

inline constexpr int kStatusCodeCount = 19;

// Which of SQLite's extended result codes the C ABI reports for a status
// (ADR-0008's table, ADR-0010) where its code alone does not decide.
enum class StatusDetail : std::uint8_t {
  kNone = 0,
  kPrimaryKey,  // CONSTRAINT: SQLITE_CONSTRAINT_PRIMARYKEY (an INTEGER PRIMARY KEY taken)
  kRowid,       // CONSTRAINT: SQLITE_CONSTRAINT_ROWID (a rowid taken, no INTEGER PRIMARY KEY)
  kReadOnly,    // UNSUPPORTED: SQLITE_READONLY (the file or the connection is read-only)
  kTooBig,      // LIMIT_EXCEEDED: SQLITE_TOOBIG (an SQL text, value or row too long)
  kRange,       // LIMIT_EXCEEDED: SQLITE_RANGE (a bind or column index out of range)
};

// Upper-case name such as "CONFLICT"; "UNKNOWN" for values outside the enum.
const char* status_code_name(StatusCode code) noexcept;

// Result of an operation: a code, a short fixed message and, for the C
// ABI's extended result codes, a detail.
//
// The message is a string literal: the public constructor accepts only
// character arrays, so `Status(code, sql.c_str())` does not compile. That
// keeps user data such as SQL text, values or file paths out of messages
// (NFR-SEC-03) and rules out dangling message pointers. Creating or copying a
// Status never allocates or throws, so it can report kNoMemory and be used on
// every error path.
class [[nodiscard]] Status {
 public:
  constexpr Status() noexcept = default;

  template <std::size_t N>
  constexpr Status(StatusCode code, const char (&message)[N]) noexcept
      : code_(code), message_(message) {}

  template <std::size_t N>
  constexpr Status(StatusCode code, StatusDetail detail, const char (&message)[N]) noexcept
      : code_(code), detail_(detail), message_(message) {}

  // For code that passes a literal through a `const char*` parameter (for
  // example check_limit). The caller guarantees static storage duration and
  // no user data; a null pointer becomes an empty message.
  static constexpr Status FromStaticString(StatusCode code, const char* static_message,
                                           StatusDetail detail = StatusDetail::kNone) noexcept {
    return Status(code, detail, static_message, PointerTag{});
  }

  static constexpr Status Ok() noexcept { return Status(); }

  constexpr bool ok() const noexcept { return code_ == StatusCode::kOk; }
  constexpr StatusCode code() const noexcept { return code_; }
  constexpr const char* message() const noexcept { return message_; }
  constexpr StatusDetail detail() const noexcept { return detail_; }

  // "CODE: message", or "CODE" when the message is empty. Allocates; meant
  // for diagnostics and tests, not for hot paths.
  std::string to_string() const;

  // Statuses are equal when their codes are equal; messages are descriptive
  // only and may change between versions, and details are for the C ABI.
  friend constexpr bool operator==(const Status& a, const Status& b) noexcept {
    return a.code_ == b.code_;
  }
  friend constexpr bool operator!=(const Status& a, const Status& b) noexcept {
    return !(a == b);
  }

 private:
  struct PointerTag {};
  constexpr Status(StatusCode code, StatusDetail detail, const char* message, PointerTag) noexcept
      : code_(code), detail_(detail), message_(message != nullptr ? message : "") {}

  StatusCode code_ = StatusCode::kOk;
  StatusDetail detail_ = StatusDetail::kNone;
  const char* message_ = "";
};

}  // namespace sqlite_mt

// Evaluates `expr` (a Status) once and returns it from the enclosing function
// if it is an error. The enclosing function returns Status or Result<T>.
#define SQLITE_MT_RETURN_IF_ERROR(expr)                       \
  do {                                                          \
    const ::sqlite_mt::Status sqlite_mt_status_ = (expr);   \
    if (!sqlite_mt_status_.ok()) {                            \
      return sqlite_mt_status_;                               \
    }                                                           \
  } while (false)

#endif  // SQLITE_MT_CORE_STATUS_H
