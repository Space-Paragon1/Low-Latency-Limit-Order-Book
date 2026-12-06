// Per-session controls applied by the gateway before the engine: request
// rate limiting and pre-trade risk limits.  Portable (the gateway tests
// themselves are POSIX only).

#include "test_framework.h"

#include "lob/net/RateLimiter.h"
#include "lob/net/Risk.h"

#include <cstdint>
#include <limits>

using namespace lob;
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

// ─── Pre-trade risk ───────────────────────────────────────────────────────────

TEST(notional_check_is_exact_and_cannot_overflow) {
    ASSERT_FALSE(exceedsNotional(10000, 10, 100000));   // exactly at the limit
    ASSERT_TRUE(exceedsNotional(10000, 11, 100000));
    ASSERT_TRUE(exceedsNotional(10001, 10, 100000));
    ASSERT_FALSE(exceedsNotional(3, 33, 100));          // 99
    ASSERT_TRUE(exceedsNotional(3, 34, 100));           // 102
    ASSERT_TRUE(exceedsNotional(1, 101, 100));          // one over
    // 2^62 x 4 wraps to 0 in 64 bits; the check must not multiply.
    ASSERT_TRUE(exceedsNotional(Price{1} << 62, 4, std::numeric_limits<Price>::max()));
    ASSERT_FALSE(exceedsNotional(Price{1} << 62, 1, std::numeric_limits<Price>::max()));
    ASSERT_TRUE(exceedsNotional(std::numeric_limits<Price>::max(), std::numeric_limits<Qty>::max(), 1));
    ASSERT_FALSE(exceedsNotional(1, std::numeric_limits<Qty>::max(), 0));   // 0: no limit
    ASSERT_FALSE(exceedsNotional(0, 1'000'000, 1));                         // nothing to value
}

TEST(risk_check_reports_the_first_limit_broken) {
    const RiskLimits l{100, 1'000'000, 2};   // 100 lots, 10,000.00 notional, 2 resting orders
    ASSERT_TRUE(checkOrder(l, 10000, 100, true, 1) == RejectReason::NONE);
    ASSERT_TRUE(checkOrder(l, 10000, 101, true, 0) == RejectReason::RISK_QTY_LIMIT);
    ASSERT_TRUE(checkOrder(l, 10001, 100, true, 0) == RejectReason::RISK_NOTIONAL_LIMIT);
    ASSERT_TRUE(checkOrder(l, 10000, 100, true, 2) == RejectReason::RISK_OPEN_ORDERS_LIMIT);
    ASSERT_TRUE(checkOrder(l, 10000, 100, false, 2) == RejectReason::NONE);   // IOC/market: does not rest
    ASSERT_TRUE(checkOrder(l, 20000, 200, true, 5) == RejectReason::RISK_QTY_LIMIT);
    ASSERT_TRUE(checkOrder(RiskLimits{}, 1'000'000'000, 1'000'000'000, true, 1'000'000) == RejectReason::NONE);
}

TEST(risk_overrides_fall_back_to_the_defaults) {
    const RiskLimits defaults{100, 500, 10};
    RiskOverrides    o;
    const RiskLimits same = o.over(defaults);
    ASSERT_EQ(same.max_order_qty, 100u);
    ASSERT_EQ(same.max_notional, 500);
    ASSERT_EQ(same.max_open_orders, 10u);
    o.max_order_qty   = 0;   // explicitly unlimited
    o.max_open_orders = 3;
    const RiskLimits mine = o.over(defaults);
    ASSERT_EQ(mine.max_order_qty, 0u);
    ASSERT_EQ(mine.max_notional, 500);
    ASSERT_EQ(mine.max_open_orders, 3u);
}
