#ifndef SQLIO_CORE_CRC32C_H
#define SQLIO_CORE_CRC32C_H

#include "sqlio/config.h"

#include <cstddef>
#include <cstdint>

namespace sqlio {

// CRC-32C (Castagnoli polynomial 0x1EDC6F41, reflected 0x82F63B78), as used
// by iSCSI (RFC 3720) and many storage formats. Detects torn and corrupted
// pages and WAL records (FR-DUR-05). Portable table-driven implementation;
// a hardware-accelerated path may be added after measurement (M7).
std::uint32_t crc32c(const std::uint8_t* data, std::size_t size) noexcept;

// Continues a checksum: crc32c_extend(crc32c(a), b) == crc32c(a + b).
std::uint32_t crc32c_extend(std::uint32_t crc, const std::uint8_t* data,
                            std::size_t size) noexcept;

}  // namespace sqlio

#endif  // SQLIO_CORE_CRC32C_H
