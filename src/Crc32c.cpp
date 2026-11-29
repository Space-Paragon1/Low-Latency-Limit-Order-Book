#include "lob/Crc32c.h"

#include <array>
#include <cstring>

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define LOB_CRC32C_ARM 1
#elif defined(__SSE4_2__)
#include <nmmintrin.h>
#define LOB_CRC32C_SSE42 1
#endif

namespace lob {

namespace {

constexpr std::uint32_t kPoly = 0x82F63B78u;

struct Tables {
    std::array<std::array<std::uint32_t, 256>, 8> t{};
    constexpr Tables() {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ kPoly : c >> 1;
            t[0][i] = c;
        }
        for (std::size_t i = 0; i < 256; ++i)
            for (std::size_t s = 1; s < 8; ++s) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
    }
};

constexpr Tables kTables{};

}  // namespace

std::uint32_t crc32cSoftware(const void* data, std::size_t size, std::uint32_t crc) noexcept {
    const auto* p = static_cast<const unsigned char*>(data);
    const auto& t = kTables.t;
    crc           = ~crc;
    while (size >= 8) {
        // Little-endian assembly of the next 8 bytes, independent of host order.
        const std::uint32_t lo = crc ^ (static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
                                        static_cast<std::uint32_t>(p[2]) << 16 |
                                        static_cast<std::uint32_t>(p[3]) << 24);
        crc = t[7][lo & 0xFF] ^ t[6][(lo >> 8) & 0xFF] ^ t[5][(lo >> 16) & 0xFF] ^ t[4][lo >> 24] ^
              t[3][p[4]] ^ t[2][p[5]] ^ t[1][p[6]] ^ t[0][p[7]];
        p += 8;
        size -= 8;
    }
    while (size-- > 0) crc = (crc >> 8) ^ t[0][(crc ^ *p++) & 0xFF];
    return ~crc;
}

std::uint32_t crc32c(const void* data, std::size_t size, std::uint32_t crc) noexcept {
#if defined(LOB_CRC32C_ARM) || defined(LOB_CRC32C_SSE42)
    const auto* p = static_cast<const unsigned char*>(data);
    crc           = ~crc;
    while (size >= 8) {
        std::uint64_t w;
        std::memcpy(&w, p, 8);   // both targets are little-endian
#if defined(LOB_CRC32C_ARM)
        crc = __crc32cd(crc, w);
#else
        crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, w));
#endif
        p += 8;
        size -= 8;
    }
    while (size-- > 0) {
#if defined(LOB_CRC32C_ARM)
        crc = __crc32cb(crc, *p++);
#else
        crc = _mm_crc32_u8(crc, *p++);
#endif
    }
    return ~crc;
#else
    return crc32cSoftware(data, size, crc);
#endif
}

const char* crc32cImplementation() noexcept {
#if defined(LOB_CRC32C_ARM)
    return "hardware (aarch64)";
#elif defined(LOB_CRC32C_SSE42)
    return "hardware (sse4.2)";
#else
    return "software (slice-by-8)";
#endif
}

}  // namespace lob
