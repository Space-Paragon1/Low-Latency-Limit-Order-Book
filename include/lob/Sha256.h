#pragma once
// SHA-256 (FIPS 180-4), for hashing gateway logon tokens.  Self-contained so
// the project has no crypto library dependency.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace lob {

class Sha256 {
public:
    using Digest = std::array<std::uint8_t, 32>;

    Sha256() noexcept { reset(); }

    void   reset() noexcept;
    void   update(const void* data, std::size_t size) noexcept;
    void   update(std::string_view s) noexcept { update(s.data(), s.size()); }
    Digest finish() noexcept;   // the object must be reset() before reuse

    [[nodiscard]] static Digest hash(std::string_view s) noexcept {
        Sha256 h;
        h.update(s);
        return h.finish();
    }

    // Lower-case hex (64 characters).
    [[nodiscard]] static std::string toHex(const Digest& d);
    // Parses 64 hex digits (either case); nullopt otherwise.
    [[nodiscard]] static std::optional<Digest> fromHex(std::string_view hex) noexcept;

    // Compares in time independent of where the digests differ.
    [[nodiscard]] static bool equal(const Digest& a, const Digest& b) noexcept;

private:
    void compress(const std::uint8_t* block) noexcept;

    std::array<std::uint32_t, 8> state_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t                  buffered_{0};
    std::uint64_t                length_{0};   // bytes hashed so far
};

}  // namespace lob
