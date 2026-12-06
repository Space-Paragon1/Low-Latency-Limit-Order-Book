#pragma once
// Synthetic order-flow workloads shared by the benchmarks.
//
//   realistic  Random-walk mid price; passive orders cluster near the touch
//              (geometric distance), ~8% marketable limits, ~35% cancels of
//              live orders, qty-down and price-move replaces, market orders and
//              stops.  The book stays at a steady size, like a real session.
//   deep       The original v1 workload: non-crossing limits on 20 levels per
//              side, 20% cancels, 10% markets, 10% replaces.  The book grows to
//              hundreds of thousands of orders, which stresses cancel at depth.
//
// Streams are generated up front against a shadow book so cancels and
// replaces target orders that are actually live; replaying one is then fully
// deterministic.

#include "lob/OrderBook.h"
#include "lob/OrderEvent.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace lobbench {

using namespace lob;

inline const Symbol kSym("SYM");

struct Workload {
    std::vector<OrderEvent> events;
    std::size_t             peak_orders = 0;
    std::uint64_t           trades      = 0;
    std::size_t             final_orders = 0;
    std::size_t             final_levels = 0;
};

class Generator {
public:
    explicit Generator(unsigned seed, const Symbol& symbol = kSym)
        : rng_(seed), shadow_(symbol, 1 << 16), sym_(symbol) {}

    Workload realistic(std::size_t n) {
        Workload w;
        w.events.reserve(n);
        Price mid = 100'000;   // $1000.00
        for (std::size_t i = 0; i < n; ++i) {
            const auto ts = static_cast<Timestamp>(i) * 50;
            if (rng_() % 64 == 0) mid += coin() ? 1 : -1;
            const int roll = pct();
            OrderEvent ev;
            if (roll < 40) {
                const Side  side = coin() ? Side::BUY : Side::SELL;
                const Price d    = geometric(0.25, 200);
                const Price px   = side == Side::BUY ? mid - 1 - d : mid + 1 + d;
                ev = OrderEvent::limit(ts, sym_, next_id_++, side, px, lot());
            } else if (roll < 48) {
                const Side  side = coin() ? Side::BUY : Side::SELL;
                const Price px   = side == Side::BUY ? mid + 3 : mid - 3;
                ev = OrderEvent::limit(ts, sym_, next_id_++, side, px, lot(),
                                       coin() ? TimeInForce::IOC : TimeInForce::GTC);
            } else if (roll < 83) {
                if (!pickLive(ev, ts, /*replace=*/false, mid)) continue;
            } else if (roll < 88) {
                ev = OrderEvent::market(ts, sym_, next_id_++, coin() ? Side::BUY : Side::SELL,
                                        lot() / 2 + 1);
            } else if (roll < 99) {
                if (!pickLive(ev, ts, /*replace=*/true, mid)) continue;
            } else {
                const Side  side = coin() ? Side::BUY : Side::SELL;
                const Price off  = 5 + geometric(0.2, 50);
                ev = side == Side::BUY
                         ? OrderEvent::stopMarket(ts, sym_, next_id_++, side, mid + off, lot())
                         : OrderEvent::stopMarket(ts, sym_, next_id_++, side, mid - off, lot());
            }
            push(w, ev);
        }
        return finish(w);
    }

    Workload deep(std::size_t n) {
        Workload w;
        w.events.reserve(n);
        constexpr Price mid = 10'000, half_spread = 50;
        for (std::size_t i = 0; i < n; ++i) {
            const auto ts   = static_cast<Timestamp>(i) * 100;
            const int  roll = static_cast<int>(rng_() % 10);
            OrderEvent ev;
            if (roll < 6 || live_.empty()) {
                const Side  side = coin() ? Side::BUY : Side::SELL;
                const Price off  = static_cast<Price>(rng_() % 20) * 10;
                const Price px   = side == Side::BUY ? mid - half_spread - off : mid + half_spread + off;
                ev = OrderEvent::limit(ts, sym_, next_id_++, side, px, 10 + rng_() % 491);
            } else if (roll < 8) {
                if (!pickLive(ev, ts, false, mid)) continue;
            } else if (roll < 9) {
                ev = OrderEvent::market(ts, sym_, next_id_++, coin() ? Side::BUY : Side::SELL,
                                        10 + rng_() % 491);
            } else {
                if (!pickLive(ev, ts, true, mid, /*deep=*/true)) continue;
            }
            push(w, ev);
        }
        return finish(w);
    }

private:
    int  pct()  { return static_cast<int>(rng_() % 100); }
    bool coin() { return (rng_() & 1) != 0; }
    Qty  lot()  { return 1 + rng_() % 10 * 10; }

    Price geometric(double p, Price cap) {
        std::geometric_distribution<int> g(p);
        return std::min<Price>(g(rng_), cap);
    }

    // Picks a live resting order (lazily discarding dead ids) and builds a
    // cancel or replace for it.
    bool pickLive(OrderEvent& ev, Timestamp ts, bool replace, Price mid, bool deep = false) {
        while (!live_.empty()) {
            const std::size_t i  = rng_() % live_.size();
            const OrderId     id = live_[i];
            const auto        o  = shadow_.findOrder(id);
            if (!o || o->type != OrderType::LIMIT) {
                live_[i] = live_.back();
                live_.pop_back();
                continue;
            }
            if (!replace) {
                ev = OrderEvent::cancel(ts, sym_, id);
                return true;
            }
            if (!deep && coin() && o->qty > 1) {   // qty-down in place: keeps priority
                ev = OrderEvent::replace(ts, sym_, id, id, o->price, o->qty - 1 - rng_() % (o->qty - 1));
                return true;
            }
            Price px;
            if (deep) {
                const Price off = static_cast<Price>(rng_() % 20) * 10;
                px = o->side == Side::BUY ? 10'000 - 50 - off : 10'000 + 50 + off;
            } else {
                const Price d = geometric(0.25, 200);
                px = o->side == Side::BUY ? mid - 1 - d : mid + 1 + d;
            }
            ev = OrderEvent::replace(ts, sym_, id, next_id_++, px, lot());
            return true;
        }
        return false;
    }

    void push(Workload& w, const OrderEvent& ev) {
        const MatchResult r = shadow_.apply(ev);
        w.trades += r.trades.size();
        if (r.leaves_qty > 0) {
            const OrderId id = ev.type == OrderType::REPLACE ? ev.new_order_id : ev.order_id;
            if (ev.type != OrderType::REPLACE || id != ev.order_id) live_.push_back(id);
        }
        w.peak_orders = std::max(w.peak_orders, shadow_.orderCount());
        w.events.push_back(ev);
    }

    Workload& finish(Workload& w) {
        w.final_orders = shadow_.orderCount();
        w.final_levels = shadow_.bidLevels() + shadow_.askLevels();
        return w;
    }

    std::mt19937_64      rng_;
    OrderBook            shadow_;
    std::vector<OrderId> live_;
    OrderId              next_id_{1};
    Symbol               sym_;
};

// The name multiSymbol() gives symbol `i`.
inline Symbol multiSymbolName(std::size_t i) {
    char name[8];
    std::snprintf(name, sizeof name, "S%03zu", i);
    return Symbol(name);
}

// `symbols` independent realistic streams (symbols S000, S001, ...) of
// events / symbols events each, interleaved at random.  Each symbol's events
// keep their own order and timestamps.  peak_orders is the largest book's.
inline Workload multiSymbol(std::size_t symbols, std::size_t events, unsigned seed) {
    std::vector<Workload> parts;
    for (std::size_t i = 0; i < symbols; ++i)
        parts.push_back(Generator(seed + static_cast<unsigned>(i), multiSymbolName(i)).realistic(events / symbols));
    std::vector<std::uint32_t> owner;
    for (std::size_t i = 0; i < symbols; ++i) owner.insert(owner.end(), parts[i].events.size(), static_cast<std::uint32_t>(i));
    std::shuffle(owner.begin(), owner.end(), std::mt19937_64(seed * 0x9E3779B97F4A7C15ULL + 1));

    Workload                 w;
    std::vector<std::size_t> next(symbols, 0);
    w.events.reserve(owner.size());
    for (const std::uint32_t i : owner) w.events.push_back(parts[i].events[next[i]++]);
    for (const Workload& part : parts) {
        w.peak_orders = std::max(w.peak_orders, part.peak_orders);
        w.trades += part.trades;
        w.final_orders += part.final_orders;
        w.final_levels += part.final_levels;
    }
    return w;
}

}  // namespace lobbench
