#ifndef SQLIO_STORAGE_TIMESTAMP_H
#define SQLIO_STORAGE_TIMESTAMP_H

#include "sqlio/config.h"

#include <cstdint>

namespace sqlio {

// Commit timestamps (CTS) and snapshots (ADR-0001 "Timestamps"). Commits are
// numbered from 1; a snapshot S sees exactly the commits with CTS <= S.
using Timestamp = std::uint64_t;

// "Before every commit": the snapshot of an empty database, and the CTS
// reported when no version exists.
inline constexpr Timestamp kNoTimestamp = 0;

// "After every commit": a snapshot that sees the newest accepted version of
// every key, used by commit validation.
inline constexpr Timestamp kNewestTimestamp = ~Timestamp{0};

}  // namespace sqlio

#endif  // SQLIO_STORAGE_TIMESTAMP_H
