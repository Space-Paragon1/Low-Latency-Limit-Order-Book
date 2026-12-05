// Differential fuzz test.
//
// A deliberately naive reference book (flat vectors, linear scans, no
// intrusive lists, pools or hash maps) implements the same documented
// semantics as OrderBook.  Random order flow is driven through both, and after
// every operation the test compares status, reject reason, filled/leaves qty,
// every trade, self-trade-prevention cancel and GTD expiry, the top of book,
// hidden (iceberg) quantity, the tob_changed and status_changed flags and the
// trading status (halts, circuit breaker), then runs OrderBook::validate().  Any divergence prints the seed and step to replay.
//
// Scale with LOB_FUZZ_SEEDS (default 200 seeds x 2500 ops).

#include "helpers.h"

#include <algorithm>
#include <cstdlib>
#include <random>
#include <sstream>
#include <vector>

using namespace lob;

namespace {

class ReferenceBook {
public:
    struct Result {
        OrderStatus               status{OrderStatus::ACTIVE};
        RejectReason              reason{RejectReason::NONE};
        Qty                       filled{0};
        Qty                       leaves{0};
        std::vector<Trade>        trades;
        std::vector<EngineCancel> cancels;
        std::vector<EngineCancel> expired;
        bool                      status_changed{false};
    };

    ReferenceBook(Symbol sym, InstrumentRules rules)
        : sym_(sym), rules_(rules), sref_(rules.reference_price) {}

    bool halted() const { return halted_; }

    Result apply(const OrderEvent& ev) {
        trades_.clear();
        cancels_.clear();
        traded_ = false;
        op_traded_ = false;
        const std::vector<EngineCancel> expired = expireDue(ev.timestamp);
        Result r  = dispatch(ev);
        r.trades  = trades_;
        r.cancels = cancels_;
        r.expired = expired;
        if (r.status_changed) return r;   // HALT / RESUME
        // Circuit breaker: judged once the whole event (and its cascade) is done.
        if (op_traded_ && !halted_ && rules_.halt_bps != 0 && sref_ != 0) {
            const Price w = static_cast<Price>(static_cast<long double>(sref_) * rules_.halt_bps / 10000.0L);
            if (op_hi_ > sref_ + w || op_lo_ < sref_ - w) {
                halted_          = true;
                r.status_changed = true;
            }
        }
        return r;
    }

    TOBUpdate top(Timestamp ts) const {
        TOBUpdate t{ts, sym_, 0, 0, 0, 0};
        for (const auto& o : orders_) {
            if (o.side == Side::BUY && (t.best_bid_price == 0 || o.price > t.best_bid_price))
                t.best_bid_price = o.price;
            if (o.side == Side::SELL && (t.best_ask_price == 0 || o.price < t.best_ask_price))
                t.best_ask_price = o.price;
        }
        for (const auto& o : orders_) {
            if (o.side == Side::BUY && o.price == t.best_bid_price) t.best_bid_qty += o.qty;
            if (o.side == Side::SELL && o.price == t.best_ask_price) t.best_ask_qty += o.qty;
        }
        return t;
    }

    Qty hidden(Side side) const {
        Qty sum = 0;
        for (const auto& o : orders_) if (o.side == side) sum += o.reserve;
        return sum;
    }

    std::size_t   liveCount() const { return orders_.size() + stops_.size(); }
    std::uint64_t refills()   const { return refills_; }

private:
    // A resting order.  `qty` is the displayed slice, `reserve` the iceberg
    // quantity not yet shown, `peak` the slice size.
    struct Order {
        OrderId       id;
        Side          side;
        Price         price;
        Qty           qty;
        Qty           reserve;
        Qty           peak;
        std::uint64_t seq;
        TimeInForce   tif;
        OwnerId       owner;
        StpMode       stp;
        Timestamp     expire;   // GTD only
    };
    struct Stop {
        OrderId       id;
        OrderType     type;
        Side          side;
        Price         stop;
        Price         limit;
        Qty           qty;
        std::uint64_t seq;
        OwnerId       owner;
        StpMode       stp;
    };
    struct Incoming {
        OrderId     id;
        Side        side;
        bool        limited;
        Price       limit;
        Qty         qty;
        Qty         display;
        TimeInForce tif;
        OwnerId     owner;
        StpMode     stp;
        Timestamp   ts;
        Timestamp   expire;
        bool        market;   // never rests
    };

    static Result rej(RejectReason why) {
        Result r;
        r.status = OrderStatus::REJECTED;
        r.reason = why;
        return r;
    }

    // Every GTD order due at `now` leaves the book first: earliest expiry,
    // then lowest id.
    std::vector<EngineCancel> expireDue(Timestamp now) {
        std::vector<Order> due;
        for (const auto& o : orders_)
            if (o.tif == TimeInForce::GTD && o.expire <= now) due.push_back(o);
        std::sort(due.begin(), due.end(), [](const Order& a, const Order& b) {
            return a.expire != b.expire ? a.expire < b.expire : a.id < b.id;
        });
        std::vector<EngineCancel> out;
        for (const auto& o : due) {
            out.push_back(EngineCancel{o.id, o.qty + o.reserve});
            orders_.erase(std::find_if(orders_.begin(), orders_.end(),
                                       [&](const Order& x) { return x.id == o.id; }));
        }
        return out;
    }

    // Instrument rules, written out independently of InstrumentRules' helpers.
    RejectReason qtyRule(Qty q) const {
        if (q == 0) return RejectReason::INVALID_QUANTITY;
        if (rules_.min_qty != 0 && q < rules_.min_qty) return RejectReason::INVALID_QUANTITY;
        if (rules_.max_qty != 0 && q > rules_.max_qty) return RejectReason::INVALID_QUANTITY;
        if (q % rules_.lot_size != 0) return RejectReason::INVALID_LOT_SIZE;
        return RejectReason::NONE;
    }
    RejectReason priceRule(Price p) const {
        if (p <= 0) return RejectReason::INVALID_PRICE;
        if (p % rules_.tick_size != 0) return RejectReason::INVALID_TICK_SIZE;
        return RejectReason::NONE;
    }

    // Band around the last trade (or the configured reference before one).
    bool bandEdges(Price& lo, Price& hi) const {
        if (rules_.band_bps == 0) return false;
        const Price ref = last_ != 0 ? last_ : rules_.reference_price;
        if (ref == 0) return false;
        const Price w = static_cast<Price>(static_cast<long double>(ref) * rules_.band_bps / 10000.0L);
        lo = ref - w;
        hi = ref + w;
        return true;
    }
    bool outOfBand(Side side, Price px) const {
        Price lo = 0, hi = 0;
        if (!bandEdges(lo, hi)) return false;
        return side == Side::BUY ? px > hi : px < lo;
    }
    // A market order becomes a limit at its band edge, but never rests.
    Incoming protect(Incoming a) const {
        Price lo = 0, hi = 0;
        if (bandEdges(lo, hi)) {
            a.limited = true;
            a.limit   = a.side == Side::BUY ? hi : lo;
        }
        return a;
    }

    bool live(OrderId id) const {
        for (const auto& o : orders_) if (o.id == id) return true;
        for (const auto& s : stops_)  if (s.id == id) return true;
        return false;
    }

    // Best resting order opposite an aggressor: best price, then earliest seq.
    static int bestOpposite(const std::vector<Order>& book, Side aggressor) {
        int best = -1;
        for (std::size_t i = 0; i < book.size(); ++i) {
            const Order& o = book[i];
            if (o.side == aggressor) continue;
            if (best < 0) { best = static_cast<int>(i); continue; }
            const Order& b = book[static_cast<std::size_t>(best)];
            const bool better = aggressor == Side::BUY ? o.price < b.price : o.price > b.price;
            if (better || (o.price == b.price && o.seq < b.seq)) best = static_cast<int>(i);
        }
        return best;
    }

    static bool reaches(Side aggressor, Price limit, Price px) {
        return aggressor == Side::BUY ? limit >= px : limit <= px;
    }

    bool wouldCross(Side side, Price price) const {
        const int i = bestOpposite(orders_, side);
        return i >= 0 && reaches(side, price, orders_[static_cast<std::size_t>(i)].price);
    }

    void note(Price px) {
        last_ = px;
        if (sref_ == 0) sref_ = px;
        if (!op_traded_) { op_hi_ = op_lo_ = px; op_traded_ = true; }
        else { op_hi_ = std::max(op_hi_, px); op_lo_ = std::min(op_lo_, px); }
        if (!traded_) { hi_ = lo_ = px; traded_ = true; }
        else { hi_ = std::max(hi_, px); lo_ = std::min(lo_, px); }
    }

    // One aggressive sweep over `book`.  With record == false it is a dry run
    // on a copy (used for fill-or-kill), so nothing observable happens.
    Qty sweep(std::vector<Order>& book, const Incoming& a, bool& killed, bool record) {
        const bool stp = a.owner != 0 && a.stp != StpMode::NONE;
        Qty        qty = a.qty;
        while (qty > 0) {
            const int i = bestOpposite(book, a.side);
            if (i < 0) break;
            Order& o = book[static_cast<std::size_t>(i)];
            if (a.limited && !reaches(a.side, a.limit, o.price)) break;
            if (stp && o.owner == a.owner) {
                if (a.stp != StpMode::CANCEL_AGGRESSOR) {
                    if (record) cancels_.push_back(EngineCancel{o.id, o.qty + o.reserve});
                    book.erase(book.begin() + i);
                }
                if (a.stp != StpMode::CANCEL_RESTING) { killed = true; break; }
                continue;
            }
            const Qty f = std::min(qty, o.qty);
            if (record) {
                trades_.push_back(Trade{a.ts, sym_, o.price, f, a.side, o.id, a.id});
                note(o.price);
            }
            qty -= f;
            o.qty -= f;
            if (o.qty == 0) {
                if (o.reserve > 0) {   // iceberg: next slice goes to the back of the queue
                    o.qty = std::min(o.peak, o.reserve);
                    o.reserve -= o.qty;
                    o.seq = seq_++;
                    if (record) ++refills_;
                } else {
                    book.erase(book.begin() + i);
                }
            }
        }
        return qty;
    }

    Result exec(const Incoming& a) {
        if (a.limited && a.tif == TimeInForce::POST_ONLY && wouldCross(a.side, a.limit))
            return rej(RejectReason::POST_ONLY_WOULD_CROSS);
        Result r;
        if (a.tif == TimeInForce::FOK) {
            std::vector<Order> copy = orders_;
            bool dry_killed = false;
            if (sweep(copy, a, dry_killed, false) != 0) {
                r.status = OrderStatus::CANCELLED;
                return r;
            }
        }
        bool killed = false;
        const Qty rem = sweep(orders_, a, killed, true);
        r.filled = a.qty - rem;
        if (rem == 0) {
            r.status = OrderStatus::FILLED;
        } else if (a.market || killed || a.tif == TimeInForce::IOC || a.tif == TimeInForce::FOK) {
            r.status = OrderStatus::CANCELLED;
        } else {
            const Qty shown = (a.display != 0 && a.display < rem) ? a.display : rem;
            orders_.push_back(Order{a.id, a.side, a.limit, shown, rem - shown, a.display, seq_++,
                                    a.tif, a.owner, a.stp, a.expire});
            r.status = r.filled > 0 ? OrderStatus::PARTIALLY_FILLED : OrderStatus::ACTIVE;
            r.leaves = rem;
        }
        return r;
    }

    Result release(const Stop& s, Timestamp ts) {
        const bool market = s.type == OrderType::STOP_MARKET;
        Incoming   a{s.id, s.side, !market, s.limit, s.qty, 0, TimeInForce::GTC, s.owner, s.stp, ts, 0, market};
        return exec(market ? protect(a) : a);
    }

    void runStops(Timestamp ts) {
        while (traded_ && !stops_.empty()) {
            const Price hi = hi_, lo = lo_;
            traded_ = false;
            std::vector<Stop> buys, sells, keep;
            for (const auto& s : stops_) {
                if (s.side == Side::BUY && s.stop <= hi)       buys.push_back(s);
                else if (s.side == Side::SELL && s.stop >= lo) sells.push_back(s);
                else                                           keep.push_back(s);
            }
            if (buys.empty() && sells.empty()) break;
            stops_ = keep;
            std::sort(buys.begin(), buys.end(), [](const Stop& a, const Stop& b) {
                return a.stop != b.stop ? a.stop < b.stop : a.seq < b.seq;
            });
            std::sort(sells.begin(), sells.end(), [](const Stop& a, const Stop& b) {
                return a.stop != b.stop ? a.stop > b.stop : a.seq < b.seq;
            });
            for (const auto& s : buys)  release(s, ts);
            for (const auto& s : sells) release(s, ts);
        }
    }

    Result dispatch(const OrderEvent& ev) {
        const bool entry = ev.type != OrderType::CANCEL && !isAdmin(ev.type);
        if (entry && halted_) return rej(RejectReason::MARKET_HALTED);
        switch (ev.type) {
            case OrderType::LIMIT: {
                if (const auto why = qtyRule(ev.qty); why != RejectReason::NONE) return rej(why);
                if (live(ev.order_id)) return rej(RejectReason::DUPLICATE_ORDER_ID);
                if (const auto why = priceRule(ev.price); why != RejectReason::NONE) return rej(why);
                if (outOfBand(ev.side, ev.price)) return rej(RejectReason::PRICE_OUT_OF_BAND);
                if (ev.tif == TimeInForce::GTD ? ev.expire_time <= ev.timestamp : ev.expire_time != 0)
                    return rej(RejectReason::INVALID_EXPIRE_TIME);
                if (ev.display_qty != 0 &&
                    (ev.display_qty > ev.qty || ev.display_qty % rules_.lot_size != 0 ||
                     ev.tif == TimeInForce::IOC || ev.tif == TimeInForce::FOK))
                    return rej(RejectReason::INVALID_DISPLAY_QUANTITY);
                Result r = exec(Incoming{ev.order_id, ev.side, true, ev.price, ev.qty, ev.display_qty,
                                         ev.tif, ev.owner, ev.stp, ev.timestamp, ev.expire_time, false});
                runStops(ev.timestamp);
                return r;
            }
            case OrderType::MARKET: {
                if (const auto why = qtyRule(ev.qty); why != RejectReason::NONE) return rej(why);
                if (live(ev.order_id)) return rej(RejectReason::DUPLICATE_ORDER_ID);
                if (ev.tif == TimeInForce::POST_ONLY || ev.tif == TimeInForce::GTD)
                    return rej(RejectReason::INVALID_TIME_IN_FORCE);
                if (ev.expire_time != 0) return rej(RejectReason::INVALID_EXPIRE_TIME);
                if (ev.display_qty != 0) return rej(RejectReason::INVALID_DISPLAY_QUANTITY);
                Result r = exec(protect(Incoming{ev.order_id, ev.side, false, 0, ev.qty, 0, ev.tif,
                                                 ev.owner, ev.stp, ev.timestamp, 0, true}));
                runStops(ev.timestamp);
                return r;
            }
            case OrderType::CANCEL: {
                for (std::size_t i = 0; i < orders_.size(); ++i)
                    if (orders_[i].id == ev.order_id) {
                        orders_.erase(orders_.begin() + static_cast<std::ptrdiff_t>(i));
                        Result r; r.status = OrderStatus::CANCELLED; return r;
                    }
                for (std::size_t i = 0; i < stops_.size(); ++i)
                    if (stops_[i].id == ev.order_id) {
                        stops_.erase(stops_.begin() + static_cast<std::ptrdiff_t>(i));
                        Result r; r.status = OrderStatus::CANCELLED; return r;
                    }
                return rej(RejectReason::UNKNOWN_ORDER);
            }
            case OrderType::REPLACE: {
                std::size_t i = 0;
                while (i < orders_.size() && orders_[i].id != ev.order_id) ++i;
                if (i == orders_.size()) return rej(RejectReason::UNKNOWN_ORDER);
                if (const auto why = qtyRule(ev.new_qty); why != RejectReason::NONE) return rej(why);
                if (const auto why = priceRule(ev.new_price); why != RejectReason::NONE) return rej(why);
                if (outOfBand(orders_[i].side, ev.new_price)) return rej(RejectReason::PRICE_OUT_OF_BAND);
                if (ev.new_order_id != ev.order_id && live(ev.new_order_id))
                    return rej(RejectReason::DUPLICATE_ORDER_ID);
                Order& o = orders_[i];
                if (ev.new_price == o.price && ev.new_qty <= o.qty + o.reserve) {
                    const Qty shown = std::min(o.qty, ev.new_qty);
                    o.reserve = ev.new_qty - shown;
                    o.qty     = shown;
                    o.id      = ev.new_order_id;
                    Result r; r.status = OrderStatus::ACTIVE; r.leaves = ev.new_qty; return r;
                }
                const Incoming a{ev.new_order_id, o.side, true, ev.new_price, ev.new_qty,
                                 o.reserve > 0 ? o.peak : 0, o.tif, o.owner, o.stp, ev.timestamp,
                                 o.expire, false};
                if (a.tif == TimeInForce::POST_ONLY && wouldCross(a.side, a.limit))
                    return rej(RejectReason::POST_ONLY_WOULD_CROSS);
                orders_.erase(orders_.begin() + static_cast<std::ptrdiff_t>(i));
                Result r = exec(a);
                runStops(ev.timestamp);
                return r;
            }
            case OrderType::STOP_MARKET:
            case OrderType::STOP_LIMIT: {
                if (const auto why = qtyRule(ev.qty); why != RejectReason::NONE) return rej(why);
                if (live(ev.order_id)) return rej(RejectReason::DUPLICATE_ORDER_ID);
                if (const auto why = priceRule(ev.price); why != RejectReason::NONE) return rej(why);
                if (ev.type == OrderType::STOP_LIMIT)
                    if (const auto why = priceRule(ev.limit_price); why != RejectReason::NONE) return rej(why);
                if (ev.tif == TimeInForce::GTD) return rej(RejectReason::INVALID_TIME_IN_FORCE);
                if (ev.expire_time != 0) return rej(RejectReason::INVALID_EXPIRE_TIME);
                if (ev.display_qty != 0) return rej(RejectReason::INVALID_DISPLAY_QUANTITY);
                const Stop s{ev.order_id, ev.type, ev.side, ev.price,
                             ev.type == OrderType::STOP_LIMIT ? ev.limit_price : 0, ev.qty, seq_++,
                             ev.owner, ev.stp};
                if (last_ != 0 && (ev.side == Side::BUY ? last_ >= ev.price : last_ <= ev.price)) {
                    Result r = release(s, ev.timestamp);
                    runStops(ev.timestamp);
                    return r;
                }
                stops_.push_back(s);
                Result r; r.status = OrderStatus::ACTIVE; r.leaves = ev.qty; return r;
            }
            case OrderType::EXPIRE:
                return Result{};   // expiry already ran in apply()
            case OrderType::HALT: {
                Result r;
                r.status_changed = !halted_;
                halted_          = true;
                return r;
            }
            case OrderType::RESUME: {
                Result r;
                r.status_changed = halted_;
                if (halted_ && last_ != 0) sref_ = last_;
                halted_ = false;
                return r;
            }
        }
        return rej(RejectReason::NONE);
    }

    Symbol                    sym_;
    InstrumentRules           rules_;
    std::vector<Order>        orders_;
    std::vector<Stop>         stops_;
    std::vector<Trade>        trades_;
    std::vector<EngineCancel> cancels_;
    std::uint64_t             seq_{0};
    std::uint64_t             refills_{0};
    Price                     last_{0}, hi_{0}, lo_{0};
    bool                      traded_{false};
    Price                     sref_{0};               // circuit-breaker session reference
    Price                     op_hi_{0}, op_lo_{0};   // trade range of the current event
    bool                      op_traded_{false};
    bool                      halted_{false};
};

// Random order flow concentrated in a narrow price band so that crossing,
// partial fills, multi-level sweeps and stop cascades are all frequent.
class FlowGenerator {
public:
    FlowGenerator(std::uint64_t seed, InstrumentRules rules) : rng_(seed), rules_(rules) {}

    // `halted`: whether the book is halted now.  Like an operator, the
    // generator resumes a halted book after a few events.
    OrderEvent next(Timestamp ts, bool halted) {
        if (halted && pct() < 15) return admin(ts, OrderType::RESUME);
        const int   roll = pct();
        const Side  side = coin() ? Side::BUY : Side::SELL;
        const Price px   = price(95, 105);
        const Qty   qty  = pct() < 2 ? 0 : lots(between(1, 20));
        const Symbol& s  = th::kSym;

        if (roll < 40) {
            OrderEvent e = OrderEvent::limit(ts, s, newId(), side, px, qty, tif());
            if (pct() < 25) e = e.withDisplay(lots(between(1, qty + 2)));   // iceberg (sometimes invalid)
            return owned(expiry(e, ts));
        }
        if (roll < 50) {
            const int t = pct();
            const TimeInForce mtif = t < 78 ? TimeInForce::GTC : t < 88 ? TimeInForce::IOC
                                   : t < 94 ? TimeInForce::FOK : t < 97 ? TimeInForce::POST_ONLY
                                   : TimeInForce::GTD;
            OrderEvent e = OrderEvent::market(ts, s, newId(), side, qty, mtif);
            if (pct() < 2) e = e.withDisplay(1);
            return owned(expiry(e, ts));
        }
        if (roll < 70) return OrderEvent::cancel(ts, s, existingId());
        if (roll < 85) {
            const OrderId old_id = existingId();
            const int     pick   = pct();
            const OrderId new_id = pick < 50 ? old_id : pick < 90 ? newId() : existingId();
            return OrderEvent::replace(ts, s, old_id, new_id, px, qty);
        }
        if (roll == 96 && coin()) return admin(ts, OrderType::HALT);   // 0.5%
        if (roll == 97) return admin(ts, OrderType::RESUME);           // usually a no-op
        if (roll >= 98) return OrderEvent::expire(ts, s);
        const Price stop = price(93, 107);
        OrderEvent  e    = coin() ? OrderEvent::stopMarket(ts, s, newId(), side, stop, qty)
                                  : OrderEvent::stopLimit(ts, s, newId(), side, stop, price(93, 107), qty);
        if (pct() < 2) e = e.withDisplay(1);
        if (pct() < 2) e.tif = TimeInForce::GTD;
        return owned(expiry(e, ts));
    }

private:
    // Most flow comes from three participants, so self-matches are common.
    OrderEvent owned(const OrderEvent& e) {
        if (pct() < 30) return e;
        const auto who  = static_cast<OwnerId>(between(1, 3));
        const auto mode = static_cast<StpMode>(rng_() % 4);
        return e.withOwner(who, mode);
    }

    // GTD orders get an expiry up to 80 events out (sometimes invalid);
    // other orders occasionally carry a stray expiry, which must be rejected.
    OrderEvent expiry(OrderEvent e, Timestamp ts) {
        if (e.tif == TimeInForce::GTD) {
            const int p = pct();
            e.expire_time = p < 3 ? 0 : p < 6 ? ts : ts + between(1, 80);
        } else if (pct() == 0) {
            e.expire_time = ts + 10;
        }
        return e;
    }

    static OrderEvent admin(Timestamp ts, OrderType type) {
        OrderEvent e = OrderEvent::expire(ts, th::kSym);
        e.type       = type;
        return e;
    }

    int  pct()  { return static_cast<int>(rng_() % 100); }
    bool coin() { return (rng_() & 1) != 0; }
    std::uint64_t between(std::uint64_t lo, std::uint64_t hi) { return lo + rng_() % (hi - lo + 1); }
    // Prices and quantities mostly respect the seed's tick and lot size, so
    // trading continues under coarse rules; the rest exercise the rejects.
    Price price(Price lo, Price hi) {
        if (pct() == 0) return 0;   // exercise INVALID_PRICE
        Price p = lo + static_cast<Price>(rng_() % static_cast<std::uint64_t>(hi - lo + 1));
        if (pct() < 90) p -= p % rules_.tick_size;
        return p;
    }
    Qty lots(std::uint64_t q) {
        if (pct() < 90) q = std::max<Qty>(rules_.lot_size, q - q % rules_.lot_size);
        return q;
    }
    TimeInForce tif() {
        const int t = pct();
        return t < 58 ? TimeInForce::GTC : t < 68 ? TimeInForce::IOC
             : t < 78 ? TimeInForce::FOK : t < 86 ? TimeInForce::POST_ONLY : TimeInForce::GTD;
    }
    OrderId newId() {
        if (!used_.empty() && pct() < 5) return used_[rng_() % used_.size()];   // collide / reuse
        used_.push_back(next_id_);
        return next_id_++;
    }
    OrderId existingId() {
        if (!used_.empty() && pct() < 85) return used_[rng_() % used_.size()];
        return between(1, next_id_ + 10);
    }

    std::mt19937_64      rng_;
    InstrumentRules      rules_;
    OrderId              next_id_{1};
    std::vector<OrderId> used_;
};

std::string describe(const OrderEvent& ev) {
    std::ostringstream os;
    os << ev.type << " id=" << ev.order_id << ' ' << ev.side << " px=" << ev.price
       << " qty=" << ev.qty << " tif=" << ev.tif << " limit=" << ev.limit_price
       << " new_id=" << ev.new_order_id << " new_px=" << ev.new_price << " new_qty=" << ev.new_qty
       << " display=" << ev.display_qty << " owner=" << ev.owner << " stp=" << ev.stp
       << " expire=" << ev.expire_time;
    return os.str();
}

// Each seed trades under one of four rule sets, from unrestricted to coarse.
InstrumentRules rulesForSeed(std::uint64_t seed) {
    InstrumentRules r;
    switch (seed % 4) {
        case 0: r.halt_bps = 500; break;   // breaker referenced to the first trade
        case 1: r.tick_size = 2; r.band_bps = 400; r.reference_price = 100; r.halt_bps = 400; break;
        case 2: r.lot_size = 2; r.max_qty = 16; break;
        case 3: r.tick_size = 5; r.lot_size = 3; r.min_qty = 3; r.band_bps = 700; break;   // band after 1st trade
        default: break;
    }
    return r;
}

bool sameTop(const TOBUpdate& a, const TOBUpdate& b) {
    return a.best_bid_price == b.best_bid_price && a.best_bid_qty == b.best_bid_qty &&
           a.best_ask_price == b.best_ask_price && a.best_ask_qty == b.best_ask_qty;
}

}  // namespace

TEST(fuzz_order_book_matches_reference_model) {
    std::uint64_t seeds = 200;
    if (const char* env = std::getenv("LOB_FUZZ_SEEDS")) seeds = std::strtoull(env, nullptr, 10);
    constexpr int kOps = 2500;

    std::uint64_t total_trades = 0, total_rejects = 0, total_ops = 0, total_stp = 0,
                  total_refills = 0, total_expired = 0, total_halts = 0, total_breaker = 0;
    for (std::uint64_t seed = 1; seed <= seeds; ++seed) {
        const InstrumentRules rules = rulesForSeed(seed);
        OrderBook     book(th::kSym, 64, rules);
        ReferenceBook ref(th::kSym, rules);
        FlowGenerator gen(seed, rules);

        for (int step = 0; step < kOps; ++step) {
            const auto       ts       = static_cast<Timestamp>(step + 1);
            const OrderEvent ev       = gen.next(ts, ref.halted());
            const TOBUpdate  ref_prev = ref.top(ts);
            const MatchResult got     = book.apply(ev);
            const auto        want    = ref.apply(ev);
            const TOBUpdate   ref_now = ref.top(ts);

            auto fail = [&](const std::string& what) {
                FAIL("seed " << seed << " step " << step << ": " << what << "\n         event: "
                             << describe(ev));
            };
            if (got.status != want.status)
                fail("status " + std::string(toString(got.status)) + " vs reference " +
                     std::string(toString(want.status)));
            if (got.reject_reason != want.reason)
                fail("reject " + std::string(toString(got.reject_reason)) + " vs reference " +
                     std::string(toString(want.reason)));
            if (got.filled_qty != want.filled || got.leaves_qty != want.leaves)
                fail("filled/leaves " + std::to_string(got.filled_qty) + "/" +
                     std::to_string(got.leaves_qty) + " vs reference " +
                     std::to_string(want.filled) + "/" + std::to_string(want.leaves));
            if (got.trades.size() != want.trades.size())
                fail("trade count " + std::to_string(got.trades.size()) + " vs reference " +
                     std::to_string(want.trades.size()));
            for (std::size_t i = 0; i < want.trades.size(); ++i)
                if (got.trades[i] != want.trades[i]) fail("trade #" + std::to_string(i) + " differs");
            if (got.stp_cancels.size() != want.cancels.size())
                fail("stp cancel count " + std::to_string(got.stp_cancels.size()) +
                     " vs reference " + std::to_string(want.cancels.size()));
            for (std::size_t i = 0; i < want.cancels.size(); ++i)
                if (got.stp_cancels[i] != want.cancels[i]) fail("stp cancel #" + std::to_string(i) + " differs");
            if (got.expired.size() != want.expired.size())
                fail("expired count " + std::to_string(got.expired.size()) + " vs reference " +
                     std::to_string(want.expired.size()));
            for (std::size_t i = 0; i < want.expired.size(); ++i)
                if (got.expired[i] != want.expired[i]) fail("expiry #" + std::to_string(i) + " differs");
            if (!sameTop(book.makeTOB(ts), ref_now)) fail("top of book differs");
            if (book.hiddenQty(Side::BUY) != ref.hidden(Side::BUY) ||
                book.hiddenQty(Side::SELL) != ref.hidden(Side::SELL))
                fail("hidden (iceberg reserve) quantity differs");
            if (got.tob_changed != !sameTop(ref_prev, ref_now)) fail("tob_changed flag differs");
            if (got.status_changed != want.status_changed) fail("status_changed flag differs");
            if (book.halted() != ref.halted()) fail("trading status differs");
            if (book.orderCount() != ref.liveCount()) fail("live order count differs");
            std::string err;
            if (!book.validate(&err)) fail("invariant violated: " + err);

            total_trades += want.trades.size();
            total_rejects += got.accepted() ? 0 : 1;
            total_stp += want.cancels.size();
            total_expired += want.expired.size();
            total_halts += (want.status_changed && ref.halted()) ? 1 : 0;
            total_breaker += (want.status_changed && ref.halted() && ev.type != OrderType::HALT) ? 1 : 0;
            ++total_ops;
        }
        total_refills += ref.refills();
    }
    // Guard against a generator that silently stops exercising the engine.
    ASSERT_GT(total_trades, total_ops / 4);
    ASSERT_GT(total_rejects, total_ops / 50);
    ASSERT_GT(total_stp, total_ops / 100);
    ASSERT_GT(total_refills, total_ops / 100);
    ASSERT_GT(total_expired, total_ops / 200);
    ASSERT_GT(total_halts, total_ops / 500);
    ASSERT_GT(total_breaker, total_ops / 2000);
}
