#pragma once
// Deterministic random multi-symbol order flow for integration tests: limits
// (some icebergs, some GTD, some with self-trade prevention), markets, cancels
// and replaces of live orders, stops, EXPIRE events and short HALT/RESUME
// periods.  `symbols` symbols: AAA, BBB, CCC, then S3, S4, ...

#include "lob/OrderEvent.h"

#include <random>
#include <string>
#include <vector>

namespace th {

using namespace lob;

inline std::vector<OrderEvent> randomFlow(std::size_t n, std::uint64_t seed, std::size_t symbols = 3) {
    std::mt19937_64         rng(seed);
    std::vector<OrderEvent> out;
    std::vector<OrderId>    live;
    std::vector<Symbol>     syms;
    for (std::size_t i = 0; i < symbols; ++i)
        syms.push_back(i < 3 ? Symbol(std::string(3, static_cast<char>('A' + i))) : Symbol("S" + std::to_string(i)));
    std::vector<bool> halted(symbols, false);
    OrderId           next = 1;
    for (std::size_t i = 0; i < n; ++i) {
        const auto   ts   = static_cast<Timestamp>(i + 1);
        const auto   s    = static_cast<std::size_t>(rng() % symbols);
        const Symbol sym  = syms[s];
        const Side   side = (rng() & 1) ? Side::BUY : Side::SELL;
        const auto   px   = static_cast<Price>(9990 + rng() % 21);
        const Qty    qty  = 1 + rng() % 50;
        const auto   roll = rng() % 100;
        if (halted[s] && roll % 8 == 0) {   // halts are short: ~8 events on the symbol
            out.push_back(OrderEvent::resume(ts, sym));
            halted[s] = false;
        } else if (roll < 55 || live.empty()) {
            OrderEvent e = OrderEvent::limit(ts, sym, next, side, px, qty);
            if (roll % 7 == 0) e = e.withDisplay(1 + qty / 4);
            if (roll % 5 == 0) e = e.withOwner(static_cast<OwnerId>(1 + rng() % 2), StpMode::CANCEL_RESTING);
            if (roll % 11 == 0) e = e.withExpiry(ts + 1 + rng() % 400);
            out.push_back(e);
            live.push_back(next++);
        } else if (roll < 65) {
            out.push_back(OrderEvent::market(ts, sym, next++, side, qty));
        } else if (roll < 85) {
            out.push_back(OrderEvent::cancel(ts, sym, live[rng() % live.size()]));
        } else if (roll < 95) {
            out.push_back(OrderEvent::replace(ts, sym, live[rng() % live.size()], next, px, qty));
            live.push_back(next++);
        } else if (roll < 98) {
            out.push_back(OrderEvent::stopMarket(ts, sym, next++, side, px, qty));
        } else if (roll == 98 || (rng() & 3) != 0) {
            out.push_back(OrderEvent::expire(ts, sym));
        } else {
            out.push_back(OrderEvent::halt(ts, sym));   // 0.25%
            halted[s] = true;
        }
    }
    return out;
}

}  // namespace th
