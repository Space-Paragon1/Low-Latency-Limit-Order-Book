#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iosfwd>
#include <stdexcept>
#include <string>
#include <string_view>

namespace lob {

// ─── Primitive aliases ────────────────────────────────────────────────────────
using OrderId   = std::uint64_t;
using Price     = std::int64_t;    // integer ticks: 1 tick = 0.01, so 150.25 → 15025
using Qty       = std::uint64_t;
using Timestamp = std::uint64_t;   // nanoseconds, any monotonic origin
using OwnerId   = std::uint32_t;   // trading participant (session/firm); 0 = anonymous

inline constexpr Price kTicksPerUnit = 100;

// ─── Enumerations ─────────────────────────────────────────────────────────────
enum class Side : std::uint8_t { BUY = 0, SELL = 1 };

enum class OrderType : std::uint8_t {
    LIMIT,
    MARKET,
    CANCEL,
    REPLACE,
    STOP_MARKET,   // releases a market order once the stop price trades
    STOP_LIMIT,    // releases a limit order once the stop price trades
    // Administrative events (no order id): part of the sequenced input stream
    // so that replaying a journal reproduces them exactly.
    EXPIRE,        // remove every GTD order whose expiry is <= the event timestamp
    HALT,          // stop trading the symbol: only cancels (and expiries) are accepted
    RESUME,        // resume trading after a halt
};

enum class TimeInForce : std::uint8_t {
    GTC,        // rest any unfilled remainder (default)
    IOC,        // immediate-or-cancel: take what is available, cancel the rest
    FOK,        // fill-or-kill: fill the whole quantity immediately or do nothing
    POST_ONLY,  // maker-only: rejected if any part would execute on entry
    GTD,        // good-till-date: like GTC, but expires at OrderEvent::expire_time
};

// Highest enumerator of each enum that is written to files or the wire.
// Decoders reject anything above these.
inline constexpr OrderType   kLastOrderType   = OrderType::RESUME;
inline constexpr TimeInForce kLastTimeInForce = TimeInForce::GTD;

// Self-trade prevention: what happens when an incoming order would execute
// against a resting order with the same (non-zero) owner.  The incoming
// order's mode decides.
enum class StpMode : std::uint8_t {
    NONE,              // self-trades are allowed
    CANCEL_RESTING,    // cancel the resting order and keep matching ("cancel oldest")
    CANCEL_AGGRESSOR,  // cancel the incoming order's remaining quantity ("cancel newest")
    CANCEL_BOTH,       // cancel the resting order and the incoming remainder
};

enum class OrderStatus : std::uint8_t {
    ACTIVE,            // working (resting limit or pending stop), nothing filled
    PARTIALLY_FILLED,  // some quantity filled, remainder resting
    FILLED,            // fully executed
    CANCELLED,         // removed: user cancel, unfilled IOC/FOK/market remainder, or STP
    REJECTED,          // not accepted; see RejectReason
};

enum class RejectReason : std::uint8_t {
    NONE,
    INVALID_QUANTITY,       // qty == 0, or outside the instrument's min/max
    INVALID_PRICE,          // price / stop price / limit price <= 0
    INVALID_TIME_IN_FORCE,  // e.g. POST_ONLY on a market order
    DUPLICATE_ORDER_ID,     // id collides with a live order (resting or pending stop)
    UNKNOWN_ORDER,          // cancel/replace target is not live
    POST_ONLY_WOULD_CROSS,  // post-only order would have taken liquidity
    INVALID_DISPLAY_QUANTITY,  // iceberg display qty > qty, or on an order that cannot rest
    INVALID_EXPIRE_TIME,    // GTD without a future expiry, or an expiry on a non-GTD order
    INVALID_TICK_SIZE,      // a price is not a multiple of the instrument's tick size
    INVALID_LOT_SIZE,       // a quantity is not a multiple of the instrument's lot size
    UNKNOWN_SYMBOL,         // the engine only trades configured instruments
    PRICE_OUT_OF_BAND,      // an aggressive limit price beyond the instrument's price band
    MARKET_HALTED,          // the symbol is halted: only cancels are accepted
    // Gateway only (never produced by the engine):
    NOT_AUTHORIZED,         // the request needs a role the session's user does not have
    RATE_LIMITED,           // the session is over its request rate
    RISK_QTY_LIMIT,         // order quantity above the user's max_qty
    RISK_NOTIONAL_LIMIT,    // price × quantity above the user's max_notional
    RISK_OPEN_ORDERS_LIMIT, // the user already has max_open resting orders
};
inline constexpr std::size_t kRejectReasonCount = 19;

enum class TradingStatus : std::uint8_t { TRADING, HALTED };
enum class HaltReason : std::uint8_t {
    NONE,              // trading
    ADMIN,             // a HALT event
    CIRCUIT_BREAKER,   // a trade too far from the session reference price
};

constexpr Side opposite(Side s) noexcept {
    return s == Side::BUY ? Side::SELL : Side::BUY;
}

constexpr bool isStop(OrderType t) noexcept {
    return t == OrderType::STOP_MARKET || t == OrderType::STOP_LIMIT;
}

// Administrative events carry no order and are never rejected for order reasons.
constexpr bool isAdmin(OrderType t) noexcept {
    return t == OrderType::EXPIRE || t == OrderType::HALT || t == OrderType::RESUME;
}

constexpr std::string_view toString(Side s) noexcept {
    return s == Side::BUY ? "BUY" : "SELL";
}

constexpr std::string_view toString(OrderType t) noexcept {
    switch (t) {
        case OrderType::LIMIT:       return "LIMIT";
        case OrderType::MARKET:      return "MARKET";
        case OrderType::CANCEL:      return "CANCEL";
        case OrderType::REPLACE:     return "REPLACE";
        case OrderType::STOP_MARKET: return "STOP_MARKET";
        case OrderType::STOP_LIMIT:  return "STOP_LIMIT";
        case OrderType::EXPIRE:      return "EXPIRE";
        case OrderType::HALT:        return "HALT";
        case OrderType::RESUME:      return "RESUME";
    }
    return "?";
}

constexpr std::string_view toString(TimeInForce t) noexcept {
    switch (t) {
        case TimeInForce::GTC:       return "GTC";
        case TimeInForce::IOC:       return "IOC";
        case TimeInForce::FOK:       return "FOK";
        case TimeInForce::POST_ONLY: return "POST_ONLY";
        case TimeInForce::GTD:       return "GTD";
    }
    return "?";
}

constexpr std::string_view toString(StpMode m) noexcept {
    switch (m) {
        case StpMode::NONE:             return "NONE";
        case StpMode::CANCEL_RESTING:   return "CANCEL_RESTING";
        case StpMode::CANCEL_AGGRESSOR: return "CANCEL_AGGRESSOR";
        case StpMode::CANCEL_BOTH:      return "CANCEL_BOTH";
    }
    return "?";
}

constexpr std::string_view toString(OrderStatus s) noexcept {
    switch (s) {
        case OrderStatus::ACTIVE:           return "ACTIVE";
        case OrderStatus::PARTIALLY_FILLED: return "PARTIALLY_FILLED";
        case OrderStatus::FILLED:           return "FILLED";
        case OrderStatus::CANCELLED:        return "CANCELLED";
        case OrderStatus::REJECTED:         return "REJECTED";
    }
    return "?";
}

constexpr std::string_view toString(RejectReason r) noexcept {
    switch (r) {
        case RejectReason::NONE:                  return "NONE";
        case RejectReason::INVALID_QUANTITY:      return "INVALID_QUANTITY";
        case RejectReason::INVALID_PRICE:         return "INVALID_PRICE";
        case RejectReason::INVALID_TIME_IN_FORCE: return "INVALID_TIME_IN_FORCE";
        case RejectReason::DUPLICATE_ORDER_ID:    return "DUPLICATE_ORDER_ID";
        case RejectReason::UNKNOWN_ORDER:         return "UNKNOWN_ORDER";
        case RejectReason::POST_ONLY_WOULD_CROSS: return "POST_ONLY_WOULD_CROSS";
        case RejectReason::INVALID_DISPLAY_QUANTITY: return "INVALID_DISPLAY_QUANTITY";
        case RejectReason::INVALID_EXPIRE_TIME:      return "INVALID_EXPIRE_TIME";
        case RejectReason::INVALID_TICK_SIZE:        return "INVALID_TICK_SIZE";
        case RejectReason::INVALID_LOT_SIZE:         return "INVALID_LOT_SIZE";
        case RejectReason::UNKNOWN_SYMBOL:           return "UNKNOWN_SYMBOL";
        case RejectReason::PRICE_OUT_OF_BAND:        return "PRICE_OUT_OF_BAND";
        case RejectReason::MARKET_HALTED:            return "MARKET_HALTED";
        case RejectReason::NOT_AUTHORIZED:           return "NOT_AUTHORIZED";
        case RejectReason::RATE_LIMITED:             return "RATE_LIMITED";
        case RejectReason::RISK_QTY_LIMIT:           return "RISK_QTY_LIMIT";
        case RejectReason::RISK_NOTIONAL_LIMIT:      return "RISK_NOTIONAL_LIMIT";
        case RejectReason::RISK_OPEN_ORDERS_LIMIT:   return "RISK_OPEN_ORDERS_LIMIT";
    }
    return "?";
}

constexpr std::string_view toString(TradingStatus s) noexcept {
    return s == TradingStatus::TRADING ? "TRADING" : "HALTED";
}

constexpr std::string_view toString(HaltReason r) noexcept {
    switch (r) {
        case HaltReason::NONE:            return "NONE";
        case HaltReason::ADMIN:           return "ADMIN";
        case HaltReason::CIRCUIT_BREAKER: return "CIRCUIT_BREAKER";
    }
    return "?";
}

std::ostream& operator<<(std::ostream& os, Side s);
std::ostream& operator<<(std::ostream& os, OrderType t);
std::ostream& operator<<(std::ostream& os, TimeInForce t);
std::ostream& operator<<(std::ostream& os, StpMode m);
std::ostream& operator<<(std::ostream& os, OrderStatus s);
std::ostream& operator<<(std::ostream& os, RejectReason r);
std::ostream& operator<<(std::ostream& os, TradingStatus s);
std::ostream& operator<<(std::ostream& os, HaltReason r);

// ─── Symbol ───────────────────────────────────────────────────────────────────
// Fixed-capacity instrument name (up to 16 bytes, zero-padded).  Trivially
// copyable and compared/hashed as two machine words, so trades, TOB updates and
// events stay allocation-free POD types.
class Symbol {
public:
    static constexpr std::size_t kMaxLength = 16;

    constexpr Symbol() noexcept = default;

    // Throws std::length_error if `name` is longer than kMaxLength.
    Symbol(std::string_view name) {   // NOLINT(google-explicit-constructor): value type
        if (!tryAssign(name))
            throw std::length_error("lob::Symbol: name longer than 16 characters");
    }
    Symbol(const char* name) : Symbol(std::string_view(name)) {}   // NOLINT

    // Non-throwing construction for parsers.  Fails on over-long names or
    // names containing NUL.
    [[nodiscard]] static bool tryParse(std::string_view name, Symbol& out) noexcept {
        Symbol s;
        if (!s.tryAssign(name)) return false;
        out = s;
        return true;
    }

    [[nodiscard]] std::size_t length() const noexcept {
        std::size_t n = 0;
        while (n < kMaxLength && data_[n] != '\0') ++n;
        return n;
    }
    [[nodiscard]] bool             empty() const noexcept { return data_[0] == '\0'; }
    [[nodiscard]] std::string_view view()  const noexcept { return {data_, length()}; }
    [[nodiscard]] std::string      str()   const { return std::string(view()); }

    [[nodiscard]] std::size_t hash() const noexcept {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        std::memcpy(&a, data_, 8);
        std::memcpy(&b, data_ + 8, 8);
        std::uint64_t h = a * 0x9E3779B97F4A7C15ULL ^ (b + 0x632BE59BD9B4E019ULL);
        h ^= h >> 32;
        return static_cast<std::size_t>(h);
    }

    friend bool operator==(const Symbol& x, const Symbol& y) noexcept {
        return std::memcmp(x.data_, y.data_, kMaxLength) == 0;
    }
    friend bool operator!=(const Symbol& x, const Symbol& y) noexcept { return !(x == y); }

private:
    bool tryAssign(std::string_view name) noexcept {
        if (name.size() > kMaxLength) return false;
        if (name.find('\0') != std::string_view::npos) return false;
        std::memset(data_, 0, kMaxLength);
        if (!name.empty()) std::memcpy(data_, name.data(), name.size());
        return true;
    }

    char data_[kMaxLength] = {};
};

std::ostream& operator<<(std::ostream& os, const Symbol& s);

struct SymbolHash {
    std::size_t operator()(const Symbol& s) const noexcept { return s.hash(); }
};

// ─── Output structures ────────────────────────────────────────────────────────
struct Trade {
    Timestamp timestamp{0};
    Symbol    symbol;
    Price     price{0};                // always the resting order's price
    Qty       qty{0};
    Side      aggressor_side{Side::BUY};
    OrderId   resting_order_id{0};
    OrderId   aggressing_order_id{0};

    friend bool operator==(const Trade& a, const Trade& b) noexcept {
        return a.timestamp == b.timestamp && a.symbol == b.symbol && a.price == b.price &&
               a.qty == b.qty && a.aggressor_side == b.aggressor_side &&
               a.resting_order_id == b.resting_order_id &&
               a.aggressing_order_id == b.aggressing_order_id;
    }
    friend bool operator!=(const Trade& a, const Trade& b) noexcept { return !(a == b); }
};

// A book's trading status changed (halt or resume).
struct StatusUpdate {
    Timestamp     timestamp{0};
    Symbol        symbol;
    TradingStatus status{TradingStatus::TRADING};
    HaltReason    reason{HaltReason::NONE};
};

struct TOBUpdate {
    Timestamp timestamp{0};
    Symbol    symbol;
    Price     best_bid_price{0};   // 0 if no bids
    Qty       best_bid_qty{0};     // aggregate qty at the best bid
    Price     best_ask_price{0};   // 0 if no asks
    Qty       best_ask_qty{0};     // aggregate qty at the best ask
};

// A working order removed by the book itself rather than by its owner: by
// self-trade prevention, or because its GTD expiry passed.  `qty` is the open
// quantity removed (incl. hidden).
struct EngineCancel {
    OrderId order_id{0};
    Qty     qty{0};

    friend bool operator==(const EngineCancel& a, const EngineCancel& b) noexcept {
        return a.order_id == b.order_id && a.qty == b.qty;
    }
    friend bool operator!=(const EngineCancel& a, const EngineCancel& b) noexcept { return !(a == b); }
};

// Non-owning view over a contiguous run of book outputs.
template <class T>
class Span {
public:
    constexpr Span() noexcept = default;
    constexpr Span(const T* data, std::size_t size) noexcept : data_(data), size_(size) {}

    [[nodiscard]] constexpr const T*    begin() const noexcept { return data_; }
    [[nodiscard]] constexpr const T*    end()   const noexcept { return data_ + size_; }
    [[nodiscard]] constexpr std::size_t size()  const noexcept { return size_; }
    [[nodiscard]] constexpr bool        empty() const noexcept { return size_ == 0; }
    [[nodiscard]] constexpr const T& operator[](std::size_t i) const noexcept { return data_[i]; }
    [[nodiscard]] constexpr const T& front() const noexcept { return data_[0]; }
    [[nodiscard]] constexpr const T& back()  const noexcept { return data_[size_ - 1]; }

private:
    const T*    data_{nullptr};
    std::size_t size_{0};
};

using TradeSpan  = Span<Trade>;
using CancelSpan = Span<EngineCancel>;

// Outcome of one OrderBook / MatchingEngine operation.
//
// `trades` contains every execution caused by the call, including those of
// stop orders it triggered; `stp_cancels` lists resting orders that
// self-trade prevention removed; `expired` lists GTD orders whose expiry had
// passed when the event arrived.  Expiry runs first, before the event itself
// is applied (so an expired order never trades), and is reported even when
// the event is then rejected.  All three point into buffers owned by the book
// and are valid until the next mutating call on the same book; copy them out
// if you need them longer.
//
// Administrative events (EXPIRE, HALT, RESUME) report status ACTIVE.
// `status_changed` is set when the book halted (by a HALT event or the
// circuit breaker) or resumed.
struct MatchResult {
    OrderStatus  status{OrderStatus::ACTIVE};   // final state of the submitted order
    RejectReason reject_reason{RejectReason::NONE};
    Qty          filled_qty{0};                 // qty of the submitted order executed
    Qty          leaves_qty{0};                 // qty still working, incl. iceberg reserve
    TradeSpan    trades;
    CancelSpan   stp_cancels;
    CancelSpan   expired;                       // GTD orders expired by this event's time
    bool         tob_changed{false};            // best bid/ask price or qty changed
    bool         status_changed{false};         // trading status changed (see OrderBook::status())

    [[nodiscard]] bool accepted() const noexcept { return status != OrderStatus::REJECTED; }
};

}  // namespace lob

template <>
struct std::hash<lob::Symbol> {
    std::size_t operator()(const lob::Symbol& s) const noexcept { return s.hash(); }
};
