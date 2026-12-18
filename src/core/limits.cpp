#include "core/limits.h"

#include <cstddef>

namespace multisqlite {
namespace {

constexpr bool is_power_of_two(std::uint32_t v) noexcept {
  return v != 0 && (v & (v - 1)) == 0;
}

template <std::size_t N>
constexpr Status misuse(const char (&message)[N]) noexcept {
  return Status(StatusCode::kMisuse, message);
}

}  // namespace

Status Limits::validate() const noexcept {
  if (max_sql_length == 0 || max_sql_length > kMaxSqlLengthCeiling) {
    return misuse("max_sql_length must be between 1 and 1 GiB");
  }
  if (max_bind_parameters == 0 || max_bind_parameters > kMaxBindParametersCeiling) {
    return misuse("max_bind_parameters must be between 1 and 1000000");
  }
  if (max_value_size == 0 || max_value_size > kMaxValueSizeCeiling) {
    return misuse("max_value_size must be between 1 and 2^31-1 bytes");
  }
  if (max_expression_depth == 0 || max_expression_depth > kMaxExpressionDepthCeiling) {
    return misuse("max_expression_depth must be between 1 and 10000");
  }
  if (!is_power_of_two(page_size) || page_size < kMinPageSize || page_size > kMaxPageSize) {
    return misuse("page_size must be a power of two between 512 and 65536");
  }
  if (max_cache_memory == 0 || max_cache_memory > kMaxCacheMemoryCeiling) {
    return misuse("max_cache_memory must be between 1 byte and 1 TiB");
  }
  if (max_active_snapshots == 0 || max_active_snapshots > kMaxActiveSnapshotsCeiling) {
    return misuse("max_active_snapshots must be between 1 and 1048576");
  }
  if (max_worker_threads > kMaxWorkerThreadsCeiling) {
    return misuse("max_worker_threads must be at most 1024 (0 = hardware threads)");
  }
  if (max_result_buffer == 0 || max_result_buffer > kMaxResultBufferCeiling) {
    return misuse("max_result_buffer must be between 1 byte and 4 GiB");
  }
  if (max_result_buffer < max_value_size) {
    return misuse("max_result_buffer must be at least max_value_size");
  }
  return Status::Ok();
}

}  // namespace multisqlite
