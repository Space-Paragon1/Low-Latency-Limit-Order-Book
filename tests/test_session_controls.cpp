// Per-session controls applied by the gateway before the engine: request
// rate limiting.  Portable (the gateway tests themselves are POSIX only).

#include "test_framework.h"

#include "lob/net/RateLimiter.h"

#include <cstdint>
#include <limits>

using namespace lob::net;

namespace {
constexpr std::uint64_t kMs = 1'000'000;
}  // namespace

// ─── Token bucket ─────────────────────────────────────────────────────────────

TEST(token_bucket_allows_a_burst_then_the_rate) {
    TokenBucket b(10, 3, 0);   // 10 per second, bursts of 3
    ASSERT_TRUE(b.enabled());
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(b.tryTake(0));
    ASSERT_FALSE(b.tryTake(0));
    ASSERT_FALSE(b.tryTake(50 * kMs));   // half a token so far
    ASSERT_TRUE(b.tryTake(100 * kMs));   // exactly one: integer arithmetic, no drift
    ASSERT_FALSE(b.tryTake(100 * kMs));
    ASSERT_TRUE(b.tryTake(250 * kMs));   // 1.5 tokens accrued: take one, keep half
    ASSERT_TRUE(b.tryTake(300 * kMs));   // the half plus 0.5 more
    ASSERT_FALSE(b.tryTake(300 * kMs));
}

TEST(token_bucket_refills_only_up_to_the_burst) {
    TokenBucket b(1000, 5, 0);
    for (int i = 0; i < 5; ++i) ASSERT_TRUE(b.tryTake(0));
    const std::uint64_t much_later = std::numeric_limits<std::uint64_t>::max() / 2;   // no overflow
    ASSERT_TRUE(b.tryTake(much_later));
    ASSERT_EQ(b.tokens(), 4u);
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(b.tryTake(much_later));
    ASSERT_FALSE(b.tryTake(much_later));
    ASSERT_FALSE(b.tryTake(much_later - kMs));   // time going backwards adds nothing
    ASSERT_TRUE(b.tryTake(much_later + kMs));    // 1 ms at 1000/s: one token
}

TEST(token_bucket_edge_cases) {
    TokenBucket off;   // rate 0: disabled
    ASSERT_FALSE(off.enabled());
    for (int i = 0; i < 1000; ++i) ASSERT_TRUE(off.tryTake(0));
    TokenBucket one(1, 0, 0);   // burst 0 means 1
    ASSERT_TRUE(one.tryTake(0));
    ASSERT_FALSE(one.tryTake(999 * kMs));
    ASSERT_TRUE(one.tryTake(1000 * kMs));
    TokenBucket fast(std::numeric_limits<std::uint32_t>::max(), std::numeric_limits<std::uint32_t>::max(), 0);
    for (int i = 0; i < 1000; ++i) ASSERT_TRUE(fast.tryTake(static_cast<std::uint64_t>(i)));
}
