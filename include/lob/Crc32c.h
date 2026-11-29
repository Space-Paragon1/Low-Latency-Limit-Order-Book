#pragma once

#include <cstddef>
#include <cstdint>

namespace lob {

// CRC-32C (Castagnoli, reflected polynomial 0x82F63B78), as used by iSCSI,
// ext4, RocksDB and Kafka.  Uses the CPU's CRC instructions when the build
// targets them (AArch64 CRC extension, x86 SSE4.2) and a slice-by-8 table
// otherwise.  `crc` chains calls: crc32c(b, nb, crc32c(a, na)) == crc32c(a+b).
std::uint32_t crc32c(const void* data, std::size_t size, std::uint32_t crc = 0) noexcept;

// Portable implementation, always available (used to cross-check the
// hardware path in tests).
std::uint32_t crc32cSoftware(const void* data, std::size_t size, std::uint32_t crc = 0) noexcept;

// "hardware (aarch64)", "hardware (sse4.2)" or "software (slice-by-8)".
const char* crc32cImplementation() noexcept;

}  // namespace lob
