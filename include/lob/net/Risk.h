#pragma once
// Pre-trade risk limits, checked by the gateway before an order reaches the
// engine.  Per-user values come from the users file (see Auth.h); anything a
// user does not set falls back to the gateway's defaults.

#include "lob/Types.h"

#include <cstdint>
#include <optional>

namespace lob::net {

struct RiskLimits {
    Qty           max_order_qty{0};     // largest single order; 0 = no limit
    Price         max_notional{0};      // largest price × quantity of one order, in price ticks; 0 = no limit
    std::uint32_t max_open_orders{0};   // most resting orders at once, across the user's sessions; 0 = no limit
};

// A user's own settings; unset ones fall back to the defaults.  An explicit
// 0 means no limit for that user.
struct RiskOverrides {
    std::optional<Qty>           max_order_qty;
    std::optional<Price>         max_notional;
    std::optional<std::uint32_t> max_open_orders;

    [[nodiscard]] RiskLimits over(const RiskLimits& defaults) const noexcept {
        return RiskLimits{max_order_qty.value_or(defaults.max_order_qty),
                          max_notional.value_or(defaults.max_notional),
                          max_open_orders.value_or(defaults.max_open_orders)};
    }
};

// price × qty > limit, for positive price and limit, without overflow.
[[nodiscard]] constexpr bool exceedsNotional(Price price, Qty qty, Price limit) noexcept {
    if (price <= 0 || limit <= 0) return false;
    return qty > static_cast<Qty>(limit / price);   // qty·price > L  ⇔  qty > ⌊L / price⌋
}

// Checks one order.  `price`: its limit price or, for a market order, the
// highest price it could trade at (0 if there is nothing to trade against).
// `rests`: whether it can rest on the book (only those count toward
// max_open_orders, so IOC and market orders can always reduce a position).
// `open`: orders the user has resting now.
[[nodiscard]] constexpr RejectReason checkOrder(const RiskLimits& l, Price price, Qty qty, bool rests,
                                                std::uint32_t open) noexcept {
    if (l.max_order_qty != 0 && qty > l.max_order_qty) return RejectReason::RISK_QTY_LIMIT;
    if (exceedsNotional(price, qty, l.max_notional)) return RejectReason::RISK_NOTIONAL_LIMIT;
    if (rests && l.max_open_orders != 0 && open >= l.max_open_orders) return RejectReason::RISK_OPEN_ORDERS_LIMIT;
    return RejectReason::NONE;
}

}  // namespace lob::net
