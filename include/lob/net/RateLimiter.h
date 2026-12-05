#pragma once
// Per-session request rate limiting.

#include <algorithm>
#include <cstdint>

namespace lob::net {

// Token bucket: holds up to `burst` tokens and gains `per_second` tokens per
// second.  Each request takes one; with none left the request is over the
// limit.  Integer arithmetic (a token is 10^9 units, and every nanosecond adds
// `per_second` units), so it is exact and cannot overflow however long it
// idles.  A bucket with a rate of 0 is disabled and admits everything.
class TokenBucket {
public:
    static constexpr std::uint64_t kUnitsPerToken = 1'000'000'000;

    constexpr TokenBucket() noexcept = default;
    // Starts full at `now_ns` (any monotonic clock).  A burst of 0 means 1.
    TokenBucket(std::uint32_t per_second, std::uint32_t burst, std::uint64_t now_ns) noexcept
        : rate_(per_second),
          cap_(std::uint64_t{std::max<std::uint32_t>(burst, 1)} * kUnitsPerToken),
          level_(cap_),
          last_ns_(now_ns) {}

    [[nodiscard]] bool enabled() const noexcept { return rate_ != 0; }

    // Refills for the time since the last call, then takes a token if a whole
    // one is there.  Time going backwards is ignored.
    bool tryTake(std::uint64_t now_ns) noexcept {
        if (!enabled()) return true;
        if (now_ns > last_ns_) {
            const std::uint64_t dt   = now_ns - last_ns_;
            const std::uint64_t room = cap_ - level_;
            // dt * rate_ < room here, so the product cannot overflow.
            level_   = dt >= (room + rate_ - 1) / rate_ ? cap_ : level_ + dt * rate_;
            last_ns_ = now_ns;
        }
        if (level_ < kUnitsPerToken) return false;
        level_ -= kUnitsPerToken;
        return true;
    }

    // Whole tokens available as of the last call.
    [[nodiscard]] std::uint64_t tokens() const noexcept { return level_ / kUnitsPerToken; }

private:
    std::uint64_t rate_{0};      // units per ns (= tokens per second)
    std::uint64_t cap_{0};       // units
    std::uint64_t level_{0};     // units
    std::uint64_t last_ns_{0};
};

}  // namespace lob::net
