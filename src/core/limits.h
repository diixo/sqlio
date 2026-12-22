#ifndef SQLITE_MT_CORE_LIMITS_H
#define SQLITE_MT_CORE_LIMITS_H

#include "core/status.h"

#include <cstdint>

namespace sqlite_mt {

// Explicit resource limits for one database (NFR-SEC-02, docs/threat-model.md
// T1 and T3). Each field has a documented default, a lower bound and a hard
// ceiling; a configuration outside them is rejected by validate() with
// kMisuse. max_worker_threads may be 0, meaning the number of hardware threads.
struct Limits {
  // Hard ceilings, chosen so that lengths fit the encodings and C ABI types
  // planned for M3-M4 and recursion stays far from stack exhaustion.
  static constexpr std::uint64_t kMaxSqlLengthCeiling = std::uint64_t{1} << 30;      // 1 GiB
  static constexpr std::uint64_t kMaxValueSizeCeiling = (std::uint64_t{1} << 31) - 1;  // fits int32
  static constexpr std::uint32_t kMaxBindParametersCeiling = 1000000;
  static constexpr std::uint32_t kMaxExpressionDepthCeiling = 10000;
  static constexpr std::uint32_t kMaxWorkerThreadsCeiling = 1024;
  static constexpr std::uint64_t kMaxCacheMemoryCeiling = std::uint64_t{1} << 40;    // 1 TiB
  static constexpr std::uint32_t kMaxActiveSnapshotsCeiling = 1u << 20;              // 1 Mi
  static constexpr std::uint64_t kMaxResultBufferCeiling = std::uint64_t{1} << 32;   // 4 GiB
  static constexpr std::uint32_t kMinPageSize = 512;
  static constexpr std::uint32_t kMaxPageSize = 65536;

  std::uint64_t max_sql_length = 16 * 1024 * 1024;  // bytes of SQL text per statement
  std::uint32_t max_bind_parameters = 32766;        // same default as SQLite
  std::uint64_t max_value_size = 64 * 1024 * 1024;  // bytes per TEXT/BLOB value
  std::uint32_t max_expression_depth = 1000;        // parser nesting depth
  std::uint32_t page_size = 4096;                   // power of two, 512..65536 (M3)
  std::uint64_t max_cache_memory = 256 * 1024 * 1024;  // buffer pool bytes (M3)
  std::uint32_t max_active_snapshots = 4096;           // concurrent snapshots (M2)
  std::uint32_t max_worker_threads = 0;                // 0 = hardware threads
  std::uint64_t max_result_buffer = std::uint64_t{1} << 30;  // bytes one statement buffers (1 GiB)

  Status validate() const noexcept;
};

// kLimitExceeded with `message` (a static string) if `value > limit`.
constexpr Status check_limit(std::uint64_t value, std::uint64_t limit,
                             const char* message) noexcept {
  return value > limit ? Status::FromStaticString(StatusCode::kLimitExceeded, message)
                       : Status::Ok();
}

}  // namespace sqlite_mt

#endif  // SQLITE_MT_CORE_LIMITS_H
