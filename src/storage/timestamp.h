#ifndef SQLITE_MT_STORAGE_TIMESTAMP_H
#define SQLITE_MT_STORAGE_TIMESTAMP_H

#include "sqlite_mt/config.h"

#include <cstdint>

namespace sqlite_mt {

// Commit timestamps (CTS) and snapshots (ADR-0001 "Timestamps"). Commits are
// numbered from 1; a snapshot S sees exactly the commits with CTS <= S.
using Timestamp = std::uint64_t;

// "Before every commit": the snapshot of an empty database, and the CTS
// reported when no version exists.
inline constexpr Timestamp kNoTimestamp = 0;

// "After every commit": a snapshot that sees the newest accepted version of
// every key, used by commit validation.
inline constexpr Timestamp kNewestTimestamp = ~Timestamp{0};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_TIMESTAMP_H
