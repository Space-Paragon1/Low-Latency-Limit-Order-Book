#pragma once

#include "lob/Instrument.h"
#include "lob/OrderEvent.h"
#include "lob/Types.h"
#include "lob/detail/ObjectPool.h"
#include "lob/detail/OrderIdMap.h"
#include "lob/detail/PriceLadder.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace lob {

// Snapshot of one working order, as returned by OrderBook::findOrder().
struct OrderInfo {
    OrderId     id{0};
    Side        side{Side::BUY};
    OrderType   type{OrderType::LIMIT};   // LIMIT, or STOP_* while the stop is pending
    TimeInForce tif{TimeInForce::GTC};
    Price       price{0};                 // limit price, or stop price for a pending stop
    Price       limit_price{0};           // STOP_LIMIT only
    Qty         qty{0};                   // open displayed quantity
    Qty         hidden_qty{0};            // iceberg reserve not yet displayed
    Qty         display_qty{0};           // iceberg peak size; 0 = not an iceberg
    Timestamp   timestamp{0};             // time of entry (kept across priority-preserving replaces)
    Timestamp   expire_time{0};           // GTD only
    OwnerId     owner{0};
    StpMode     stp{StpMode::NONE};

    friend bool operator==(const OrderInfo& a, const OrderInfo& b) noexcept {
        return a.id == b.id && a.side == b.side && a.type == b.type && a.tif == b.tif &&
               a.price == b.price && a.limit_price == b.limit_price && a.qty == b.qty &&
               a.hidden_qty == b.hidden_qty && a.display_qty == b.display_qty &&
               a.timestamp == b.timestamp && a.expire_time == b.expire_time &&
               a.owner == b.owner && a.stp == b.stp;
    }
    friend bool operator!=(const OrderInfo& a, const OrderInfo& b) noexcept { return !(a == b); }
};

// Complete, order-preserving description of a book: everything needed to
// rebuild it exactly (snapshots, crash recovery, migration).  `orders` lists
// bids best → worst, then asks, buy stops and sell stops, each level in time
// priority.
struct BookState {
    Symbol                 symbol;
    Price                  last_trade_price{0};
    Price                  session_reference{0};   // circuit-breaker reference
    TradingStatus          status{TradingStatus::TRADING};
    HaltReason             halt_reason{HaltReason::NONE};
    std::vector<OrderInfo> orders;

    friend bool operator==(const BookState& a, const BookState& b) {
        return a.symbol == b.symbol && a.last_trade_price == b.last_trade_price &&
               a.session_reference == b.session_reference && a.status == b.status &&
               a.halt_reason == b.halt_reason && a.orders == b.orders;
    }
    friend bool operator!=(const BookState& a, const BookState& b) { return !(a == b); }
};

// One aggregated price level of an L2 snapshot.
struct DepthLevel {
    Price         price{0};
    Qty           qty{0};
    std::uint32_t orders{0};
};

// ─── Per-symbol limit order book with price-time priority matching ───────────
//
// Single-threaded by design: an exchange matching core is a deterministic
// state machine, and one thread per book (sharded by symbol) avoids every lock
// and cache-line handoff on the hot path.
//
// Complexity (L = number of price levels on a side, k = distance of the
// touched level from the top of the book, f = number of fills):
//   add (passive)            O(1) expected at an existing level; O(k + log L) to open one
//   cancel / reduce-replace  O(1) expected; O(k + log L) when it empties a level
//   match                    O(f)
//   best bid/ask price & qty O(1)
// No heap allocation on the hot path once the pools are warm.
//
// Icebergs: a GTC/POST_ONLY limit with 0 < display_qty <= qty shows at most
// display_qty.  When the shown slice is filled, the next slice is taken from
// the reserve and the order goes to the back of its level (it loses time
// priority).  An aggressing iceberg executes its full quantity.  Hidden
// reserve is never in TOB/depth, but FOK checks count it.  Once the reserve is
// used up the order is an ordinary order.
//
// Self-trade prevention: when an aggressor with owner != 0 and a StpMode other
// than NONE meets a resting order with the same owner, the resting order and/or
// the aggressor's remainder is cancelled instead of trading (see StpMode).
// Cancelled resting orders are reported in MatchResult::stp_cancels.
//
// Good-till-date: a LIMIT with tif GTD and expire_time > its timestamp rests
// like GTC until time reaches expire_time.  The book has no clock: every
// mutation first removes the GTD orders due at its event timestamp (in order
// of expiry time, then order id) and reports them in MatchResult::expired, so
// an expired order never trades.  expire(now) does only that (an EXPIRE
// event), for timers.  Event timestamps are expected to be non-decreasing.
//
// Instrument rules (tick size, lot size, min/max quantity, price band and
// market-order protection) are checked as orders enter; see InstrumentRules.
//
// Halts: halt() (a HALT event) or the circuit breaker stops trading; while
// halted every new order and replace is rejected with MARKET_HALTED, and only
// cancels and expiries are processed.  resume() (RESUME) restarts continuous
// trading and resets the circuit-breaker reference to the last trade.
class OrderBook {
public:
    // Throws std::invalid_argument if `rules` is not valid().
    explicit OrderBook(Symbol symbol, std::size_t expected_orders = 1024, InstrumentRules rules = {});

    OrderBook(const OrderBook&)            = delete;
    OrderBook& operator=(const OrderBook&) = delete;
    OrderBook(OrderBook&&) noexcept            = default;
    OrderBook& operator=(OrderBook&&) noexcept = default;
    ~OrderBook()                               = default;

    // ── Mutations ─────────────────────────────────────────────────────────────
    MatchResult apply    (const OrderEvent& event);   // dispatches on event.type
    MatchResult addLimit (const OrderEvent& event);
    MatchResult addMarket(const OrderEvent& event);
    MatchResult addStop  (const OrderEvent& event);   // STOP_MARKET or STOP_LIMIT
    MatchResult cancel   (OrderId id, Timestamp now = 0);   // resting order or pending stop
    MatchResult replace  (const OrderEvent& event);
    MatchResult expire   (Timestamp now);             // remove GTD orders due at `now`
    MatchResult halt     (Timestamp now);             // HALT
    MatchResult resume   (Timestamp now);             // RESUME

    [[nodiscard]] TradingStatus status()     const noexcept { return status_; }
    [[nodiscard]] HaltReason    haltReason() const noexcept { return halt_reason_; }
    [[nodiscard]] bool          halted()     const noexcept { return status_ == TradingStatus::HALTED; }
    // Circuit-breaker reference (0 until there is one).
    [[nodiscard]] Price         sessionReference() const noexcept { return session_reference_; }
    [[nodiscard]] StatusUpdate  makeStatus(Timestamp ts) const noexcept {
        return StatusUpdate{ts, symbol_, status_, halt_reason_};
    }

    // ── Top of book ───────────────────────────────────────────────────────────
    [[nodiscard]] bool  hasBid()       const noexcept { return !bids_.empty(); }
    [[nodiscard]] bool  hasAsk()       const noexcept { return !asks_.empty(); }
    [[nodiscard]] Price bestBidPrice() const noexcept { return bids_.empty() ? 0 : bids_.bestPrice(); }
    [[nodiscard]] Price bestAskPrice() const noexcept { return asks_.empty() ? 0 : asks_.bestPrice(); }
    [[nodiscard]] Qty   bestBidQty()   const noexcept { return bids_.empty() ? 0 : bids_.best()->total_qty; }
    [[nodiscard]] Qty   bestAskQty()   const noexcept { return asks_.empty() ? 0 : asks_.best()->total_qty; }
    [[nodiscard]] TOBUpdate makeTOB(Timestamp ts) const noexcept;

    // Total iceberg reserve resting on a side (not part of displayed depth).
    [[nodiscard]] Qty hiddenQty(Side side) const noexcept;

    // True if best bid >= best ask.  Never true between operations.
    [[nodiscard]] bool isCrossed() const noexcept;

    // Price of the most recent trade; 0 before the first trade.
    [[nodiscard]] Price lastTradePrice() const noexcept { return last_trade_price_; }

    // Earliest scheduled GTD expiry, 0 if none.  May be earlier than any live
    // GTD order: entries for orders that already left the book are discarded
    // lazily, by the next mutation at or after that time.
    [[nodiscard]] Timestamp nextExpiry() const noexcept {
        return expiry_heap_.empty() ? 0 : expiry_heap_.front().at;
    }
    [[nodiscard]] std::size_t gtdCount() const noexcept { return gtd_.size(); }

    // ── Inspection ────────────────────────────────────────────────────────────
    [[nodiscard]] const Symbol& symbol()           const noexcept { return symbol_; }
    [[nodiscard]] std::size_t   bidLevels()        const noexcept { return bids_.size(); }
    [[nodiscard]] std::size_t   askLevels()        const noexcept { return asks_.size(); }
    [[nodiscard]] std::size_t   orderCount()       const noexcept { return orders_.size(); }  // incl. stops
    [[nodiscard]] std::size_t   pendingStopCount() const noexcept { return pending_stops_; }
    [[nodiscard]] bool          contains(OrderId id) const noexcept { return orders_.find(id) != nullptr; }
    [[nodiscard]] std::optional<OrderInfo> findOrder(OrderId id) const;

    // Full state, in priority order.  OrderBook::fromState(exportState())
    // yields a book that behaves identically from here on.
    [[nodiscard]] BookState exportState() const;

    // Rebuilds a book from exportState() output (e.g. read back from a
    // snapshot).  Orders keep their relative priority within each level.
    // Throws std::invalid_argument if the state is inconsistent (duplicate
    // ids, zero quantities, malformed icebergs or stops, a crossed book...).
    static OrderBook fromState(const BookState& state, std::size_t expected_orders = 1024,
                               InstrumentRules rules = {});

    [[nodiscard]] const InstrumentRules& rules() const noexcept { return rules_; }
    // Applies to orders entered from now on.  Throws std::invalid_argument if
    // `rules` is not valid().
    void setRules(const InstrumentRules& rules);

    // Aggregated L2 depth, best level first, up to `max_levels` levels.
    [[nodiscard]] std::vector<DepthLevel> depth(Side side, std::size_t max_levels) const;

    // Full O(n) consistency check of every internal invariant (level ordering,
    // FIFO links, aggregate quantities, id-map coverage, pool accounting, no
    // crossed book).  For tests and debugging; returns false and fills `error`
    // on the first violation found.
    bool validate(std::string* error = nullptr) const;

private:
    using BidLadder = detail::PriceLadder<true>;    // highest first
    using AskLadder = detail::PriceLadder<false>;   // lowest first

    struct Top {
        Price bid_px, ask_px;
        Qty   bid_qty, ask_qty;
        bool operator==(const Top& o) const noexcept {
            return bid_px == o.bid_px && ask_px == o.ask_px && bid_qty == o.bid_qty &&
                   ask_qty == o.ask_qty;
        }
    };

    [[nodiscard]] Top top() const noexcept;
    void              beginOp() noexcept;
    MatchResult       finish(MatchResult r, const Top& before) noexcept;
    MatchResult       reject(RejectReason why, const Top& before) noexcept;

    // Everything needed to execute (and possibly rest) one incoming order.
    struct Aggressor {
        OrderId     id;
        Side        side;
        Price       limit;     // used only when `limited`
        Qty         qty;       // total quantity
        Qty         display;   // iceberg peak; 0 = fully displayed
        TimeInForce tif;
        OwnerId     owner;
        StpMode     stp;
        Timestamp   ts;
        Timestamp   expire;    // GTD expiry; 0 otherwise
        bool        limited;   // has a price limit: a limit order, or a band-protected market order
        bool        market;    // never rests (market / released stop-market)
        bool        killed;    // set by match(): STP cancelled the remainder
    };
    struct Iceberg {
        Qty peak;      // size of each displayed slice
        Qty reserve;   // quantity not yet displayed (> 0 while tracked)
    };
    struct Gtd {
        Timestamp at;   // expiry of a resting GTD order
    };
    // Min-heap entry.  Stale entries (the order left, or the id now names a
    // different order) are skipped when they reach the top: an entry is live
    // only while gtd_ maps its id to the same expiry.
    struct Expiry {
        Timestamp at;
        OrderId   id;
        bool operator>(const Expiry& o) const noexcept { return at != o.at ? at > o.at : id > o.id; }
    };

    [[nodiscard]] RejectReason checkNewOrder(OrderId id, Qty qty) const noexcept;
    [[nodiscard]] bool         wouldCross(Side side, Price price) const noexcept;
    [[nodiscard]] bool         band(Price& lower, Price& upper) const noexcept;
    [[nodiscard]] bool         outOfBand(Side side, Price price) const noexcept;
    void                       protect(Aggressor& a) const noexcept;   // market-order band cap
    [[nodiscard]] bool         canFill(const Aggressor& a) const noexcept;
    [[nodiscard]] Qty          reserveOf(const detail::OrderNode* n) const noexcept;
    [[nodiscard]] Timestamp    expiryOf(const detail::OrderNode* n) const noexcept;
    [[nodiscard]] OrderInfo    infoOf(const detail::OrderNode* n) const noexcept;

    void execute     (Aggressor& a, MatchResult& r);
    void releaseStop (const detail::OrderNode& stop, Timestamp ts, MatchResult& r);
    void rest        (const Aggressor& a, Qty remaining);
    void removeNode  (detail::OrderNode* n) noexcept;
    void dropIceberg (detail::OrderNode* n) noexcept;   // forget reserve (cancel paths)
    void scheduleGtd (OrderId id, Timestamp at);
    void dropGtd     (OrderId id) noexcept;
    // Fast inline check (one compare when nothing is due); the work is out of line.
    void expireDue   (Timestamp now) {
        if (!expiry_heap_.empty() && expiry_heap_.front().at <= now) expireDueSlow(now);
    }
    void expireDueSlow(Timestamp now);
    void compactExpiries();
    bool replenish   (detail::OrderNode* n) noexcept;   // next slice; false if no reserve
    void stpCancel   (detail::OrderNode* n);            // unlink + record; leaves level in place
    void recordTrade (Price px) noexcept;
    void checkBreaker(MatchResult& r) noexcept;
    void runStops    (Timestamp ts);

    template <class Ladder>
    Qty match(Ladder& book, Aggressor& a);
    template <class Ladder, class Elected>
    void collectStops(Ladder& stops, Elected elected);

    Symbol          symbol_;
    InstrumentRules rules_;
    BidLadder bids_;
    AskLadder asks_;
    AskLadder buy_stops_;    // elected when a trade prints at or above the stop: lowest first
    BidLadder sell_stops_;   // elected when a trade prints at or below the stop: highest first

    detail::OrderIdMap<detail::OrderNode*> orders_;   // every working order, incl. stops
    detail::ObjectPool<detail::OrderNode>  order_pool_;
    detail::ObjectPool<detail::PriceLevel> level_pool_;
    detail::OrderIdMap<Iceberg*>           icebergs_;   // resting orders with reserve > 0
    detail::ObjectPool<Iceberg>            iceberg_pool_;
    detail::OrderIdMap<Gtd*>               gtd_;        // resting GTD orders
    detail::ObjectPool<Gtd>                gtd_pool_;
    std::vector<Expiry>                    expiry_heap_;   // min-heap on (at, id)

    std::vector<Trade>             trades_;    // per-operation output buffer (capacity reused)
    std::vector<EngineCancel>      cancels_;   // per-operation STP cancels
    std::vector<EngineCancel>      expired_;   // per-operation GTD expiries
    std::vector<detail::OrderNode> elected_;   // scratch: stops released this round

    std::size_t pending_stops_{0};
    Price       last_trade_price_{0};
    Price       session_reference_{0};
    TradingStatus status_{TradingStatus::TRADING};
    HaltReason    halt_reason_{HaltReason::NONE};
    // Trade price range of the whole current operation (circuit breaker).
    Price       op_high_{0};
    Price       op_low_{0};
    bool        op_traded_{false};
    // Trade price range of the current stop-election round.
    Price       round_high_{0};
    Price       round_low_{0};
    bool        round_traded_{false};
};

}  // namespace lob
