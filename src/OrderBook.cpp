#include "lob/OrderBook.h"

#include <algorithm>
#include <functional>
#include <stdexcept>

namespace lob {

using detail::OrderNode;
using detail::PriceLevel;

namespace {

// Does an aggressor with limit `limit` reach a resting level at `resting`?
constexpr bool reaches(Side aggressor, Price limit, Price resting) noexcept {
    return aggressor == Side::BUY ? limit >= resting : limit <= resting;
}

constexpr std::size_t kOrderChunk   = 4096;   // growth increment once the reservation is used up
constexpr std::size_t kLevelChunk   = 1024;
constexpr std::size_t kIcebergChunk = 256;
constexpr std::size_t kGtdChunk     = 256;

}  // namespace

OrderBook::OrderBook(Symbol symbol, std::size_t expected_orders, InstrumentRules rules)
    : symbol_(symbol),
      rules_(rules),
      orders_(expected_orders),
      order_pool_(kOrderChunk),
      level_pool_(kLevelChunk),
      icebergs_(16),
      iceberg_pool_(kIcebergChunk),
      gtd_(16),
      gtd_pool_(kGtdChunk) {
    order_pool_.reserve(expected_orders);
    trades_.reserve(256);
    cancels_.reserve(16);
    expired_.reserve(16);
    elected_.reserve(64);
    expiry_heap_.reserve(64);
    if (!rules_.valid()) throw std::invalid_argument("OrderBook: invalid instrument rules");
    session_reference_ = rules_.reference_price;
}

void OrderBook::setRules(const InstrumentRules& rules) {
    if (!rules.valid()) throw std::invalid_argument("OrderBook::setRules: invalid instrument rules");
    rules_ = rules;
    if (session_reference_ == 0) session_reference_ = rules_.reference_price;
}

// ─── Per-operation bookkeeping ────────────────────────────────────────────────

OrderBook::Top OrderBook::top() const noexcept {
    Top t{0, 0, 0, 0};
    if (!bids_.empty()) {
        const PriceLevel* l = bids_.best();
        t.bid_px  = l->price;
        t.bid_qty = l->total_qty;
    }
    if (!asks_.empty()) {
        const PriceLevel* l = asks_.best();
        t.ask_px  = l->price;
        t.ask_qty = l->total_qty;
    }
    return t;
}

void OrderBook::beginOp() noexcept {
    trades_.clear();
    cancels_.clear();
    expired_.clear();
    round_traded_ = false;
}

MatchResult OrderBook::finish(MatchResult r, const Top& before) noexcept {
    r.trades      = TradeSpan(trades_.data(), trades_.size());
    r.stp_cancels = CancelSpan(cancels_.data(), cancels_.size());
    r.expired     = CancelSpan(expired_.data(), expired_.size());
    r.tob_changed = !(top() == before);
    if (rules_.halt_bps != 0 && !trades_.empty() && status_ == TradingStatus::TRADING) checkBreaker(r);
    return r;
}

// Halts the book if this operation printed beyond the circuit-breaker range.
// The operation itself (including its stop cascade) has already completed.
// Only called when the breaker is on and the operation traded, so the hot
// path pays nothing for it otherwise.
void OrderBook::checkBreaker(MatchResult& r) noexcept {
    const Price w  = rules_.haltWidth(session_reference_);
    const Price hi = session_reference_ + w;
    const Price lo = session_reference_ - w;
    const bool breached = std::any_of(trades_.begin(), trades_.end(),
                                      [&](const Trade& t) { return t.price > hi || t.price < lo; });
    if (breached) {
        status_         = TradingStatus::HALTED;
        halt_reason_    = HaltReason::CIRCUIT_BREAKER;
        r.status_changed = true;
    }
}

MatchResult OrderBook::reject(RejectReason why, const Top& before) noexcept {
    MatchResult r;
    r.status        = OrderStatus::REJECTED;
    r.reject_reason = why;
    return finish(r, before);
}

RejectReason OrderBook::checkNewOrder(OrderId id, Qty qty) const noexcept {
    if (const RejectReason why = rules_.checkQty(qty); why != RejectReason::NONE) return why;
    if (orders_.find(id) != nullptr) return RejectReason::DUPLICATE_ORDER_ID;
    return RejectReason::NONE;
}

bool OrderBook::wouldCross(Side side, Price price) const noexcept {
    if (side == Side::BUY) return !asks_.empty() && price >= asks_.bestPrice();
    return !bids_.empty() && price <= bids_.bestPrice();
}

// ─── Price band ───────────────────────────────────────────────────────────────

bool OrderBook::band(Price& lower, Price& upper) const noexcept {
    if (rules_.band_bps == 0) return false;
    const Price ref = last_trade_price_ != 0 ? last_trade_price_ : rules_.reference_price;
    if (ref == 0) return false;
    const Price w = rules_.bandWidth(ref);
    lower = ref - w;
    upper = ref + w;
    return true;
}

// Only the aggressive direction is banded: a buy far below the market or a
// sell far above it is harmless.
bool OrderBook::outOfBand(Side side, Price price) const noexcept {
    Price lower = 0, upper = 0;
    if (!band(lower, upper)) return false;
    return side == Side::BUY ? price > upper : price < lower;
}

// A market order may execute only up to the band edge on its side.
void OrderBook::protect(Aggressor& a) const noexcept {
    Price lower = 0, upper = 0;
    if (!band(lower, upper)) return;
    a.limited = true;
    a.limit   = a.side == Side::BUY ? upper : lower;
}

// Reserve of a resting order.  A level with no hidden quantity cannot hold an
// iceberg, which keeps the side-table lookup off the common path.
Qty OrderBook::reserveOf(const OrderNode* n) const noexcept {
    if (n->level->hidden_qty == 0) return 0;
    const Iceberg* ice = icebergs_.find(n->id);
    return ice != nullptr ? ice->reserve : 0;
}

Timestamp OrderBook::expiryOf(const OrderNode* n) const noexcept {
    if (n->tif != TimeInForce::GTD) return 0;
    const Gtd* g = gtd_.find(n->id);
    return g != nullptr ? g->at : 0;
}

// Would a fill-or-kill aggressor fill completely?  Mirrors match() exactly,
// including iceberg replenishment and self-trade prevention, without
// modifying the book.
bool OrderBook::canFill(const Aggressor& a) const noexcept {
    const bool stp = a.owner != 0 && a.stp != StpMode::NONE;
    auto scan = [&](const auto& book) {
        Qty available = 0;
        for (std::size_t i = 0; i < book.size(); ++i) {
            const PriceLevel* l = book.at(i);
            if (a.limited && !reaches(a.side, a.limit, l->price)) return false;
            if (!stp) {
                available += l->total_qty + l->hidden_qty;
                if (available >= a.qty) return true;
                continue;
            }
            // Walk the queue as match() would.  A same-owner order either drops
            // out (CANCEL_RESTING) or ends the sweep; replenished iceberg slices
            // re-queue behind everything at the level, so reserve only counts
            // if the sweep gets through the whole level.
            Qty hidden = l->hidden_qty;
            for (const OrderNode* n = l->head; n != nullptr; n = n->next) {
                if (n->owner == a.owner) {
                    if (a.stp != StpMode::CANCEL_RESTING) return false;
                    hidden -= reserveOf(n);
                    continue;
                }
                available += n->qty;
                if (available >= a.qty) return true;
            }
            available += hidden;
            if (available >= a.qty) return true;
        }
        return false;
    };
    return a.side == Side::BUY ? scan(asks_) : scan(bids_);
}

void OrderBook::recordTrade(Price px) noexcept {
    last_trade_price_ = px;
    if (session_reference_ == 0) session_reference_ = px;   // first trade of the session
    if (!round_traded_) {
        round_high_   = px;
        round_low_    = px;
        round_traded_ = true;
    } else {
        round_high_ = std::max(round_high_, px);
        round_low_  = std::min(round_low_, px);
    }
}

// ─── Icebergs and self-trade prevention ──────────────────────────────────────

void OrderBook::dropIceberg(OrderNode* n) noexcept {
    PriceLevel* lvl = n->level;
    if (lvl->hidden_qty == 0) return;
    Iceberg* ice = icebergs_.find(n->id);
    if (ice == nullptr) return;
    lvl->hidden_qty -= ice->reserve;
    icebergs_.erase(n->id);
    iceberg_pool_.release(ice);
}

// The shown slice of `n` has just been filled.  If it has reserve, display the
// next slice at the back of the level (losing time priority) and return true.
bool OrderBook::replenish(OrderNode* n) noexcept {
    Iceberg* ice = icebergs_.find(n->id);
    if (ice == nullptr) return false;
    PriceLevel* lvl   = n->level;
    const Qty   slice = std::min(ice->peak, ice->reserve);
    ice->reserve -= slice;
    lvl->hidden_qty -= slice;
    lvl->unlink(n);
    n->qty = slice;
    lvl->pushBack(n);
    if (ice->reserve == 0) {   // last slice: from here on an ordinary order
        icebergs_.erase(n->id);
        iceberg_pool_.release(ice);
    }
    return true;
}

// Removes a resting order on behalf of self-trade prevention.  The level is
// left in its ladder (possibly empty) for the matching loop to retire.
void OrderBook::stpCancel(OrderNode* n) {
    cancels_.push_back(EngineCancel{n->id, n->qty + reserveOf(n)});
    dropIceberg(n);
    if (n->tif == TimeInForce::GTD) dropGtd(n->id);
    n->level->unlink(n);
    orders_.erase(n->id);
    order_pool_.release(n);
}

// ─── Matching core ────────────────────────────────────────────────────────────
//
// Sweeps the opposite side from the best level outward while the aggressor has
// quantity and (for limit orders) the level is within its limit.  Fully filled
// resting orders are unlinked and recycled on the spot (or replenished, for
// icebergs); emptied levels are popped off the back of the ladder.  Returns the
// aggressor's unfilled quantity.
template <class Ladder>
Qty OrderBook::match(Ladder& book, Aggressor& a) {
    // Copy the aggressor into locals: trades_.push_back() stores through
    // pointers the compiler cannot prove distinct from `a`, which would
    // otherwise force every field to be reloaded on every fill.
    const OrderId   id      = a.id;
    const Side      side    = a.side;
    const Price     limit   = a.limit;
    const bool      limited = a.limited;
    const Timestamp ts      = a.ts;
    const OwnerId   owner   = a.owner;
    const StpMode   mode    = a.stp;
    const bool      stp     = owner != 0 && mode != StpMode::NONE;
    bool            killed  = false;
    Qty             qty     = a.qty;

    while (qty > 0 && !book.empty()) {
        PriceLevel* lvl = book.best();
        const Price px  = lvl->price;
        if (limited && !reaches(side, limit, px)) break;

        bool traded = false;
        while (qty > 0 && !lvl->empty()) {
            OrderNode* resting = lvl->head;
            if (stp && resting->owner == owner) {
                if (mode != StpMode::CANCEL_AGGRESSOR) stpCancel(resting);
                if (mode != StpMode::CANCEL_RESTING) {
                    killed = true;
                    break;
                }
                continue;
            }
            const Qty fill = std::min(qty, resting->qty);
            trades_.push_back(Trade{ts, symbol_, px, fill, side, resting->id, id});
            traded          = true;
            qty            -= fill;
            resting->qty   -= fill;
            lvl->total_qty -= fill;
            if (resting->qty == 0 && !(lvl->hidden_qty != 0 && replenish(resting))) {
                lvl->unlink(resting);
                if (resting->tif == TimeInForce::GTD) dropGtd(resting->id);
                orders_.erase(resting->id);
                order_pool_.release(resting);
            }
        }

        if (traded) recordTrade(px);
        if (lvl->empty()) {
            book.popBest();
            level_pool_.release(lvl);
        }
        if (killed) break;
    }
    a.killed = killed;
    return qty;
}

void OrderBook::rest(const Aggressor& a, Qty remaining) {
    const Qty shown = (a.display != 0 && a.display < remaining) ? a.display : remaining;
    OrderNode* n    = order_pool_.acquire();
    n->id           = a.id;
    n->qty          = shown;
    n->limit_price  = 0;
    n->timestamp    = a.ts;
    n->side         = a.side;
    n->type         = OrderType::LIMIT;
    n->tif          = a.tif;
    n->stp          = a.stp;
    n->owner        = a.owner;
    PriceLevel* lvl = a.side == Side::BUY ? bids_.findOrCreate(a.limit, level_pool_)
                                          : asks_.findOrCreate(a.limit, level_pool_);
    lvl->pushBack(n);
    orders_.insert(a.id, n);
    if (shown < remaining) {
        Iceberg* ice = iceberg_pool_.acquire();
        *ice         = Iceberg{a.display, remaining - shown};
        icebergs_.insert(a.id, ice);
        lvl->hidden_qty += ice->reserve;
    }
    if (a.tif == TimeInForce::GTD) scheduleGtd(a.id, a.expire);
}

// ─── Good-till-date ───────────────────────────────────────────────────────────

void OrderBook::scheduleGtd(OrderId id, Timestamp at) {
    Gtd* g = gtd_pool_.acquire();
    g->at  = at;
    gtd_.insert(id, g);
    expiry_heap_.push_back(Expiry{at, id});
    std::push_heap(expiry_heap_.begin(), expiry_heap_.end(), std::greater<>{});
    // Cancelled and filled GTD orders leave stale entries behind; keep them
    // from piling up when expiries are far in the future.
    if (expiry_heap_.size() > 2 * gtd_.size() + 64) compactExpiries();
}

void OrderBook::dropGtd(OrderId id) noexcept {
    Gtd* g = gtd_.find(id);
    if (g == nullptr) return;
    gtd_.erase(id);
    gtd_pool_.release(g);
}

void OrderBook::compactExpiries() {
    const auto stale = [this](const Expiry& e) {
        const Gtd* g = gtd_.find(e.id);
        return g == nullptr || g->at != e.at;
    };
    expiry_heap_.erase(std::remove_if(expiry_heap_.begin(), expiry_heap_.end(), stale),
                       expiry_heap_.end());
    std::make_heap(expiry_heap_.begin(), expiry_heap_.end(), std::greater<>{});
}

// Removes every GTD order due at `now`, earliest expiry first (then lowest id).
void OrderBook::expireDueSlow(Timestamp now) {
    while (!expiry_heap_.empty() && expiry_heap_.front().at <= now) {
        const Expiry e = expiry_heap_.front();
        std::pop_heap(expiry_heap_.begin(), expiry_heap_.end(), std::greater<>{});
        expiry_heap_.pop_back();
        const Gtd* g = gtd_.find(e.id);
        if (g == nullptr || g->at != e.at) continue;   // stale entry
        OrderNode* n = orders_.find(e.id);
        expired_.push_back(EngineCancel{n->id, n->qty + reserveOf(n)});
        removeNode(n);   // also drops the GTD entry and any iceberg reserve
    }
}

void OrderBook::removeNode(OrderNode* n) noexcept {
    PriceLevel* lvl = n->level;
    if (!isStop(n->type)) dropIceberg(n);
    if (n->tif == TimeInForce::GTD) dropGtd(n->id);
    lvl->unlink(n);
    if (lvl->empty()) {
        if (isStop(n->type)) {
            if (n->side == Side::BUY) buy_stops_.erase(lvl);
            else                      sell_stops_.erase(lvl);
        } else {
            if (n->side == Side::BUY) bids_.erase(lvl);
            else                      asks_.erase(lvl);
        }
        level_pool_.release(lvl);
    }
    if (isStop(n->type)) --pending_stops_;
    orders_.erase(n->id);
    order_pool_.release(n);
}

// Runs one incoming limit or market order: TIF checks, matching, then rest or
// cancel the remainder.
void OrderBook::execute(Aggressor& a, MatchResult& r) {
    if (a.limited && a.tif == TimeInForce::POST_ONLY && wouldCross(a.side, a.limit)) {
        r.status        = OrderStatus::REJECTED;
        r.reject_reason = RejectReason::POST_ONLY_WOULD_CROSS;
        return;
    }
    if (a.tif == TimeInForce::FOK && !canFill(a)) {
        r.status = OrderStatus::CANCELLED;
        return;
    }

    const Qty remaining = a.side == Side::BUY ? match(asks_, a) : match(bids_, a);
    r.filled_qty = a.qty - remaining;

    if (remaining == 0) {
        r.status = OrderStatus::FILLED;
    } else if (a.market || a.killed || a.tif == TimeInForce::IOC || a.tif == TimeInForce::FOK) {
        r.status = OrderStatus::CANCELLED;
    } else {
        rest(a, remaining);
        r.status     = r.filled_qty > 0 ? OrderStatus::PARTIALLY_FILLED : OrderStatus::ACTIVE;
        r.leaves_qty = remaining;
    }
}

// ─── Stop orders ──────────────────────────────────────────────────────────────
//
// A stop is *elected* by any trade that prints at or through its stop price
// (buy: price >= stop, sell: price <= stop).  After each operation the range of
// prices that traded is used to elect stops; elected stops are released in
// priority order (buy stops lowest-stop first, then sell stops highest-stop
// first, FIFO within a stop price) as market or limit orders.  Their trades
// form the next round's range, so cascades resolve iteratively.

template <class Ladder, class Elected>
void OrderBook::collectStops(Ladder& stops, Elected elected) {
    while (!stops.empty() && elected(stops.bestPrice())) {
        PriceLevel* lvl = stops.best();
        for (OrderNode* n = lvl->head; n != nullptr;) {
            OrderNode* next = n->next;
            elected_.push_back(*n);
            orders_.erase(n->id);
            order_pool_.release(n);
            --pending_stops_;
            n = next;
        }
        stops.popBest();
        level_pool_.release(lvl);
    }
}

void OrderBook::releaseStop(const OrderNode& stop, Timestamp ts, MatchResult& r) {
    const bool market = stop.type == OrderType::STOP_MARKET;
    Aggressor  a{stop.id,  stop.side, stop.limit_price, stop.qty, 0,
                 TimeInForce::GTC, stop.owner, stop.stp, ts, 0,
                 !market, market, false};
    if (market) protect(a);   // band from the last trade at release time
    execute(a, r);
}

void OrderBook::runStops(Timestamp ts) {
    while (round_traded_ && pending_stops_ > 0) {
        const Price high = round_high_;
        const Price low  = round_low_;
        round_traded_    = false;

        elected_.clear();
        collectStops(buy_stops_,  [high](Price stop) { return stop <= high; });
        collectStops(sell_stops_, [low](Price stop) { return stop >= low; });
        if (elected_.empty()) break;

        // releaseStop() never touches elected_, so iterating it here is safe.
        for (const OrderNode& stop : elected_) {
            MatchResult released;
            releaseStop(stop, ts, released);
        }
    }
}

// ─── Public mutations ─────────────────────────────────────────────────────────

MatchResult OrderBook::apply(const OrderEvent& ev) {
    switch (ev.type) {
        case OrderType::LIMIT:       return addLimit(ev);
        case OrderType::MARKET:      return addMarket(ev);
        case OrderType::CANCEL:      return cancel(ev.order_id, ev.timestamp);
        case OrderType::REPLACE:     return replace(ev);
        case OrderType::STOP_MARKET:
        case OrderType::STOP_LIMIT:  return addStop(ev);
        case OrderType::EXPIRE:      return expire(ev.timestamp);
        case OrderType::HALT:        return halt(ev.timestamp);
        case OrderType::RESUME:      return resume(ev.timestamp);
    }
    beginOp();   // unreachable for valid enum values
    return reject(RejectReason::NONE, top());
}

MatchResult OrderBook::addLimit(const OrderEvent& ev) {
    const Top before = top();
    beginOp();
    expireDue(ev.timestamp);
    if (halted()) return reject(RejectReason::MARKET_HALTED, before);
    if (const RejectReason why = checkNewOrder(ev.order_id, ev.qty); why != RejectReason::NONE)
        return reject(why, before);
    if (const RejectReason why = rules_.checkPrice(ev.price); why != RejectReason::NONE)
        return reject(why, before);
    if (outOfBand(ev.side, ev.price)) return reject(RejectReason::PRICE_OUT_OF_BAND, before);
    if (ev.tif == TimeInForce::GTD ? ev.expire_time <= ev.timestamp : ev.expire_time != 0)
        return reject(RejectReason::INVALID_EXPIRE_TIME, before);
    if (ev.display_qty != 0 && (ev.display_qty > ev.qty || ev.display_qty % rules_.lot_size != 0 ||
                                ev.tif == TimeInForce::IOC || ev.tif == TimeInForce::FOK))
        return reject(RejectReason::INVALID_DISPLAY_QUANTITY, before);

    Aggressor a{ev.order_id, ev.side, ev.price,     ev.qty,         ev.display_qty, ev.tif,
                ev.owner,    ev.stp,  ev.timestamp, ev.expire_time, true,           false, false};
    MatchResult r;
    execute(a, r);
    runStops(ev.timestamp);
    return finish(r, before);
}

MatchResult OrderBook::addMarket(const OrderEvent& ev) {
    const Top before = top();
    beginOp();
    expireDue(ev.timestamp);
    if (halted()) return reject(RejectReason::MARKET_HALTED, before);
    if (const RejectReason why = checkNewOrder(ev.order_id, ev.qty); why != RejectReason::NONE)
        return reject(why, before);
    if (ev.tif == TimeInForce::POST_ONLY || ev.tif == TimeInForce::GTD)
        return reject(RejectReason::INVALID_TIME_IN_FORCE, before);
    if (ev.expire_time != 0) return reject(RejectReason::INVALID_EXPIRE_TIME, before);
    if (ev.display_qty != 0) return reject(RejectReason::INVALID_DISPLAY_QUANTITY, before);

    Aggressor a{ev.order_id, ev.side, 0, ev.qty, 0, ev.tif, ev.owner, ev.stp, ev.timestamp, 0,
                false, true, false};
    protect(a);
    MatchResult r;
    execute(a, r);
    runStops(ev.timestamp);
    return finish(r, before);
}

MatchResult OrderBook::addStop(const OrderEvent& ev) {
    const Top before = top();
    beginOp();
    expireDue(ev.timestamp);
    if (halted()) return reject(RejectReason::MARKET_HALTED, before);
    if (const RejectReason why = checkNewOrder(ev.order_id, ev.qty); why != RejectReason::NONE)
        return reject(why, before);
    if (const RejectReason why = rules_.checkPrice(ev.price); why != RejectReason::NONE)
        return reject(why, before);
    if (ev.type == OrderType::STOP_LIMIT)
        if (const RejectReason why = rules_.checkPrice(ev.limit_price); why != RejectReason::NONE)
            return reject(why, before);
    if (ev.tif == TimeInForce::GTD) return reject(RejectReason::INVALID_TIME_IN_FORCE, before);
    if (ev.expire_time != 0) return reject(RejectReason::INVALID_EXPIRE_TIME, before);
    if (ev.display_qty != 0) return reject(RejectReason::INVALID_DISPLAY_QUANTITY, before);

    OrderNode stop;
    stop.id          = ev.order_id;
    stop.qty         = ev.qty;
    stop.limit_price = ev.type == OrderType::STOP_LIMIT ? ev.limit_price : 0;
    stop.timestamp   = ev.timestamp;
    stop.side        = ev.side;
    stop.type        = ev.type;
    stop.stp         = ev.stp;
    stop.owner       = ev.owner;

    MatchResult r;
    // The market has already traded through the stop: release immediately.
    // (No trade yet → the stop simply waits; there is no reference price.)
    const bool already_elected =
        last_trade_price_ != 0 &&
        (ev.side == Side::BUY ? last_trade_price_ >= ev.price : last_trade_price_ <= ev.price);
    if (already_elected) {
        releaseStop(stop, ev.timestamp, r);
        runStops(ev.timestamp);
        return finish(r, before);
    }

    OrderNode* n = order_pool_.acquire();
    *n           = stop;
    PriceLevel* lvl = ev.side == Side::BUY ? buy_stops_.findOrCreate(ev.price, level_pool_)
                                           : sell_stops_.findOrCreate(ev.price, level_pool_);
    lvl->pushBack(n);
    orders_.insert(n->id, n);
    ++pending_stops_;

    r.status     = OrderStatus::ACTIVE;
    r.leaves_qty = ev.qty;
    return finish(r, before);
}

MatchResult OrderBook::cancel(OrderId id, Timestamp now) {
    const Top before = top();
    beginOp();
    expireDue(now);
    OrderNode* n = orders_.find(id);
    if (n == nullptr) return reject(RejectReason::UNKNOWN_ORDER, before);
    removeNode(n);
    MatchResult r;
    r.status = OrderStatus::CANCELLED;
    return finish(r, before);
}

MatchResult OrderBook::expire(Timestamp now) {
    const Top before = top();
    beginOp();
    expireDue(now);
    return finish(MatchResult{}, before);
}

MatchResult OrderBook::halt(Timestamp now) {
    const Top before = top();
    beginOp();
    expireDue(now);
    MatchResult r;
    if (!halted()) {
        status_          = TradingStatus::HALTED;
        halt_reason_     = HaltReason::ADMIN;
        r.status_changed = true;
    }
    return finish(r, before);
}

MatchResult OrderBook::resume(Timestamp now) {
    const Top before = top();
    beginOp();
    expireDue(now);
    MatchResult r;
    if (halted()) {
        status_      = TradingStatus::TRADING;
        halt_reason_ = HaltReason::NONE;
        if (last_trade_price_ != 0) session_reference_ = last_trade_price_;
        r.status_changed = true;
    }
    return finish(r, before);
}

// Cancel/replace of a resting limit order.  Side, time-in-force, expiry, owner, STP
// mode and iceberg peak are taken from the original order.  A replace that
// keeps the price and does not increase the open quantity (shown + reserve) is
// applied in place and keeps time priority (as on most exchanges), trimming
// reserve before the shown slice; anything else cancels the original and
// enters a new order at the back of the queue, which may trade immediately.
// The request is validated in full before the original is touched, so a
// rejected replace leaves the book unchanged.
MatchResult OrderBook::replace(const OrderEvent& ev) {
    const Top before = top();
    beginOp();
    expireDue(ev.timestamp);
    if (halted()) return reject(RejectReason::MARKET_HALTED, before);
    OrderNode* n = orders_.find(ev.order_id);
    if (n == nullptr || n->type != OrderType::LIMIT) return reject(RejectReason::UNKNOWN_ORDER, before);
    if (const RejectReason why = rules_.checkQty(ev.new_qty); why != RejectReason::NONE)
        return reject(why, before);
    if (const RejectReason why = rules_.checkPrice(ev.new_price); why != RejectReason::NONE)
        return reject(why, before);
    if (outOfBand(n->side, ev.new_price)) return reject(RejectReason::PRICE_OUT_OF_BAND, before);
    const OrderId new_id = ev.new_order_id;
    if (new_id != n->id && orders_.find(new_id) != nullptr)
        return reject(RejectReason::DUPLICATE_ORDER_ID, before);

    PriceLevel* lvl     = n->level;
    Iceberg*    ice     = lvl->hidden_qty != 0 ? icebergs_.find(n->id) : nullptr;
    const Qty   reserve = ice != nullptr ? ice->reserve : 0;

    MatchResult r;
    if (ev.new_price == lvl->price && ev.new_qty <= n->qty + reserve) {
        const Qty shown       = std::min(n->qty, ev.new_qty);
        const Qty new_reserve = ev.new_qty - shown;
        lvl->total_qty -= n->qty - shown;
        n->qty = shown;
        if (ice != nullptr) {
            lvl->hidden_qty -= reserve - new_reserve;
            if (new_reserve == 0) {
                icebergs_.erase(n->id);
                iceberg_pool_.release(ice);
                ice = nullptr;
            } else {
                ice->reserve = new_reserve;
            }
        }
        if (new_id != n->id) {
            const Timestamp at = expiryOf(n);
            orders_.erase(n->id);
            if (ice != nullptr) {
                icebergs_.erase(n->id);
                icebergs_.insert(new_id, ice);
            }
            if (at != 0) dropGtd(n->id);
            n->id = new_id;
            orders_.insert(new_id, n);
            if (at != 0) scheduleGtd(new_id, at);
        }
        r.status     = OrderStatus::ACTIVE;
        r.leaves_qty = ev.new_qty;
        return finish(r, before);
    }

    Aggressor a{new_id,  n->side,  ev.new_price, ev.new_qty,   ice != nullptr ? ice->peak : 0,
                n->tif,  n->owner, n->stp,       ev.timestamp, expiryOf(n), true, false, false};
    if (a.tif == TimeInForce::POST_ONLY && wouldCross(a.side, a.limit))
        return reject(RejectReason::POST_ONLY_WOULD_CROSS, before);

    removeNode(n);
    execute(a, r);
    runStops(ev.timestamp);
    return finish(r, before);
}

// ─── Queries ──────────────────────────────────────────────────────────────────

TOBUpdate OrderBook::makeTOB(Timestamp ts) const noexcept {
    const Top t = top();
    return TOBUpdate{ts, symbol_, t.bid_px, t.bid_qty, t.ask_px, t.ask_qty};
}

bool OrderBook::isCrossed() const noexcept {
    return !bids_.empty() && !asks_.empty() && bids_.bestPrice() >= asks_.bestPrice();
}

Qty OrderBook::hiddenQty(Side side) const noexcept {
    Qty sum = 0;
    if (side == Side::BUY)
        for (std::size_t i = 0; i < bids_.size(); ++i) sum += bids_.at(i)->hidden_qty;
    else
        for (std::size_t i = 0; i < asks_.size(); ++i) sum += asks_.at(i)->hidden_qty;
    return sum;
}

OrderInfo OrderBook::infoOf(const OrderNode* n) const noexcept {
    const Iceberg* ice =
        (!isStop(n->type) && n->level->hidden_qty != 0) ? icebergs_.find(n->id) : nullptr;
    OrderInfo info;
    info.id          = n->id;
    info.side        = n->side;
    info.type        = n->type;
    info.tif         = n->tif;
    info.price       = n->level->price;
    info.limit_price = n->limit_price;
    info.qty         = n->qty;
    info.hidden_qty  = ice != nullptr ? ice->reserve : 0;
    info.display_qty = ice != nullptr ? ice->peak : 0;
    info.timestamp   = n->timestamp;
    info.expire_time = expiryOf(n);
    info.owner       = n->owner;
    info.stp         = n->stp;
    return info;
}

std::optional<OrderInfo> OrderBook::findOrder(OrderId id) const {
    const OrderNode* n = orders_.find(id);
    if (n == nullptr) return std::nullopt;
    return infoOf(n);
}

BookState OrderBook::exportState() const {
    BookState st;
    st.symbol            = symbol_;
    st.last_trade_price  = last_trade_price_;
    st.session_reference = session_reference_;
    st.status            = status_;
    st.halt_reason       = halt_reason_;
    st.orders.reserve(orders_.size());
    auto collect = [&](const auto& ladder) {
        for (std::size_t i = 0; i < ladder.size(); ++i)
            for (const OrderNode* n = ladder.at(i)->head; n != nullptr; n = n->next)
                st.orders.push_back(infoOf(n));
    };
    collect(bids_);
    collect(asks_);
    collect(buy_stops_);
    collect(sell_stops_);
    return st;
}

OrderBook OrderBook::fromState(const BookState& st, std::size_t expected_orders, InstrumentRules rules) {
    OrderBook b(st.symbol, std::max(expected_orders, st.orders.size()), rules);
    auto fail = [](const OrderInfo& o, const char* why) {
        throw std::invalid_argument("OrderBook::fromState: order " + std::to_string(o.id) + ": " + why);
    };
    if (st.last_trade_price < 0 || st.session_reference < 0)
        throw std::invalid_argument("OrderBook::fromState: negative price");
    if ((st.status == TradingStatus::TRADING) != (st.halt_reason == HaltReason::NONE))
        throw std::invalid_argument("OrderBook::fromState: inconsistent trading status");
    b.last_trade_price_  = st.last_trade_price;
    b.session_reference_ = st.session_reference;
    b.status_            = st.status;
    b.halt_reason_       = st.halt_reason;

    for (const OrderInfo& o : st.orders) {
        const bool stop = isStop(o.type);
        if (!stop && o.type != OrderType::LIMIT) fail(o, "not a LIMIT or STOP order");
        if (o.qty == 0)                          fail(o, "zero quantity");
        if (o.price <= 0)                        fail(o, "non-positive price");
        if (b.orders_.find(o.id) != nullptr)     fail(o, "duplicate id");
        if (o.type == OrderType::STOP_LIMIT && o.limit_price <= 0) fail(o, "stop-limit without a limit price");
        if (stop && (o.hidden_qty != 0 || o.display_qty != 0))     fail(o, "stop with iceberg fields");
        if (o.hidden_qty != 0 && (o.display_qty == 0 || o.qty > o.display_qty))
            fail(o, "inconsistent iceberg (shown slice must be <= peak)");
        if (o.hidden_qty == 0 && o.display_qty != 0) fail(o, "iceberg peak without reserve");
        if (o.tif == TimeInForce::GTD && (stop || o.expire_time == 0)) fail(o, "GTD needs a resting limit and an expiry");
        if (o.tif != TimeInForce::GTD && o.expire_time != 0)           fail(o, "expiry on a non-GTD order");

        OrderNode* n   = b.order_pool_.acquire();
        n->id          = o.id;
        n->qty         = o.qty;
        n->limit_price = o.type == OrderType::STOP_LIMIT ? o.limit_price : 0;
        n->timestamp   = o.timestamp;
        n->side        = o.side;
        n->type        = o.type;
        n->tif         = o.tif;
        n->stp         = o.stp;
        n->owner       = o.owner;
        PriceLevel* lvl =
            stop ? (o.side == Side::BUY ? b.buy_stops_.findOrCreate(o.price, b.level_pool_)
                                        : b.sell_stops_.findOrCreate(o.price, b.level_pool_))
                 : (o.side == Side::BUY ? b.bids_.findOrCreate(o.price, b.level_pool_)
                                        : b.asks_.findOrCreate(o.price, b.level_pool_));
        lvl->pushBack(n);
        b.orders_.insert(o.id, n);
        if (stop) ++b.pending_stops_;
        if (o.hidden_qty != 0) {
            Iceberg* ice = b.iceberg_pool_.acquire();
            *ice         = Iceberg{o.display_qty, o.hidden_qty};
            b.icebergs_.insert(o.id, ice);
            lvl->hidden_qty += o.hidden_qty;
        }
        if (o.tif == TimeInForce::GTD) b.scheduleGtd(o.id, o.expire_time);
    }
    std::string err;
    if (!b.validate(&err)) throw std::invalid_argument("OrderBook::fromState: " + err);
    return b;
}

std::vector<DepthLevel> OrderBook::depth(Side side, std::size_t max_levels) const {
    std::vector<DepthLevel> out;
    auto collect = [&](const auto& book) {
        const std::size_t n = std::min(max_levels, book.size());
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            const PriceLevel* l = book.at(i);
            out.push_back(DepthLevel{l->price, l->total_qty, l->order_count});
        }
    };
    if (side == Side::BUY) collect(bids_);
    else                   collect(asks_);
    return out;
}

bool OrderBook::validate(std::string* error) const {
    std::string msg;
    std::size_t nodes    = 0;
    std::size_t stops    = 0;
    std::size_t levels   = 0;
    std::size_t icebergs = 0;
    std::size_t gtds     = 0;
    std::vector<Expiry> heap = expiry_heap_;
    std::sort(heap.begin(), heap.end(), [](const Expiry& a, const Expiry& b) { return b > a; });

    auto check_ladder = [&](const auto& ladder, Side side, bool stop_ladder, const char* name) {
        for (std::size_t i = 0; i < ladder.size(); ++i) {
            const PriceLevel* l = ladder.at(i);
            const std::string where = std::string(name) + " level " + std::to_string(l->price);
            if (i > 0 && !ladder.isBetter(ladder.at(i - 1)->price, l->price)) {
                msg = where + ": levels not strictly ordered";
                return false;
            }
            if (l->empty()) {
                msg = where + ": empty level left in ladder";
                return false;
            }
            Qty              sum    = 0;
            Qty              hidden = 0;
            std::uint32_t    count  = 0;
            const OrderNode* prev   = nullptr;
            for (const OrderNode* n = l->head; n != nullptr; n = n->next) {
                const std::string who = where + " order " + std::to_string(n->id);
                if (n->level != l)                 { msg = who + ": bad level back-pointer"; return false; }
                if (n->prev != prev)               { msg = who + ": broken prev link"; return false; }
                if (n->side != side)               { msg = who + ": on the wrong side"; return false; }
                if (n->qty == 0)                   { msg = who + ": zero open quantity"; return false; }
                if (isStop(n->type) != stop_ladder) { msg = who + ": wrong order type for ladder"; return false; }
                if (orders_.find(n->id) != n)      { msg = who + ": missing from id map"; return false; }
                if (const Iceberg* ice = icebergs_.find(n->id)) {
                    if (stop_ladder)           { msg = who + ": stop with iceberg state"; return false; }
                    if (ice->reserve == 0)     { msg = who + ": tracked iceberg with no reserve"; return false; }
                    if (n->qty > ice->peak)    { msg = who + ": shown slice larger than peak"; return false; }
                    hidden += ice->reserve;
                    ++icebergs;
                }
                if (n->tif == TimeInForce::GTD) {
                    const Gtd* g = gtd_.find(n->id);
                    if (g == nullptr) { msg = who + ": GTD order without an expiry"; return false; }
                    const Expiry key{g->at, n->id};
                    if (!std::binary_search(heap.begin(), heap.end(), key,
                                            [](const Expiry& a, const Expiry& b) { return b > a; })) {
                        msg = who + ": GTD order not scheduled";
                        return false;
                    }
                    ++gtds;
                }
                sum += n->qty;
                ++count;
                prev = n;
            }
            if (l->tail != prev)          { msg = where + ": bad tail pointer"; return false; }
            if (sum != l->total_qty)      { msg = where + ": total_qty mismatch"; return false; }
            if (hidden != l->hidden_qty)  { msg = where + ": hidden_qty mismatch"; return false; }
            if (count != l->order_count)  { msg = where + ": order_count mismatch"; return false; }
            nodes += count;
            if (stop_ladder) stops += count;
            ++levels;
        }
        return true;
    };

    const bool ok = check_ladder(bids_, Side::BUY, false, "bid") &&
                    check_ladder(asks_, Side::SELL, false, "ask") &&
                    check_ladder(buy_stops_, Side::BUY, true, "buy-stop") &&
                    check_ladder(sell_stops_, Side::SELL, true, "sell-stop");
    if (ok) {
        if (nodes != orders_.size())                  msg = "id map size does not match linked orders";
        else if (stops != pending_stops_)             msg = "pending stop count mismatch";
        else if (order_pool_.inUse() != nodes)        msg = "order pool leak";
        else if (level_pool_.inUse() != levels)       msg = "price level pool leak";
        else if (icebergs != icebergs_.size())        msg = "iceberg table has orphaned entries";
        else if (iceberg_pool_.inUse() != icebergs)   msg = "iceberg pool leak";
        else if (gtds != gtd_.size())                 msg = "GTD table has orphaned entries";
        else if (gtd_pool_.inUse() != gtds)           msg = "GTD pool leak";
        else if (isCrossed())                         msg = "book is crossed";
    }
    if (msg.empty()) return true;
    if (error != nullptr) *error = msg;
    return false;
}

}  // namespace lob
