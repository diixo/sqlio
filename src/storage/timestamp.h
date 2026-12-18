#ifndef MULTISQLITE_STORAGE_TIMESTAMP_H
#define MULTISQLITE_STORAGE_TIMESTAMP_H

#include "multisqlite/config.h"

#include <cstdint>

namespace multisqlite {

// Commit timestamps (CTS) and snapshots (ADR-0001 "Timestamps"). Commits are
// numbered from 1; a snapshot S sees exactly the commits with CTS <= S.
using Timestamp = std::uint64_t;

// "Before every commit": the snapshot of an empty database, and the CTS
// reported when no version exists.
inline constexpr Timestamp kNoTimestamp = 0;

}  // namespace multisqlite

#endif  // MULTISQLITE_STORAGE_TIMESTAMP_H
