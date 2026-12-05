#pragma once
// Explicit-byte-order integer load/store.  Wire and file formats never memcpy
// structs, so they are independent of host endianness, padding and ABI.
// Compilers turn these loops into single (byte-swapped) loads and stores.

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace lob::detail {

template <class T>
inline void storeLE(unsigned char* p, T v) noexcept {
    static_assert(std::is_integral_v<T>);
    using U = std::make_unsigned_t<T>;
    auto u  = static_cast<U>(v);
    for (std::size_t i = 0; i < sizeof(T); ++i) p[i] = static_cast<unsigned char>(u >> (8 * i));
}

template <class T>
[[nodiscard]] inline T loadLE(const unsigned char* p) noexcept {
    static_assert(std::is_integral_v<T>);
    using U = std::make_unsigned_t<T>;
    U u     = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) u |= static_cast<U>(static_cast<U>(p[i]) << (8 * i));
    return static_cast<T>(u);
}

template <class T>
inline void storeBE(unsigned char* p, T v) noexcept {
    static_assert(std::is_integral_v<T>);
    using U = std::make_unsigned_t<T>;
    auto u  = static_cast<U>(v);
    for (std::size_t i = 0; i < sizeof(T); ++i)
        p[sizeof(T) - 1 - i] = static_cast<unsigned char>(u >> (8 * i));
}

template <class T>
[[nodiscard]] inline T loadBE(const unsigned char* p) noexcept {
    static_assert(std::is_integral_v<T>);
    using U = std::make_unsigned_t<T>;
    U u     = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) u = static_cast<U>((u << 8) | p[i]);
    return static_cast<T>(u);
}

// Big-endian unsigned integer of `n` bytes (n <= 8), e.g. ITCH's 6-byte timestamps.
[[nodiscard]] inline std::uint64_t loadBEn(const unsigned char* p, std::size_t n) noexcept {
    std::uint64_t u = 0;
    for (std::size_t i = 0; i < n; ++i) u = (u << 8) | p[i];
    return u;
}

}  // namespace lob::detail
