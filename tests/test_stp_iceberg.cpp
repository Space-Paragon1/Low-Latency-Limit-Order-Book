// Self-trade prevention and iceberg (reserve) orders.

#include "helpers.h"

using namespace lob;
using namespace th;

namespace {

constexpr OwnerId kAlice = 1;
constexpr OwnerId kBob   = 2;

OrderEvent own(const OrderEvent& e, OwnerId who, StpMode mode = StpMode::NONE) {
    return e.withOwner(who, mode);
}

}  // namespace

// ─── Self-trade prevention ───────────────────────────────────────────────────

TEST(stp_none_allows_self_trade) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 10), kAlice));
    auto r = book.addLimit(own(buy(2, 10000, 10), kAlice, StpMode::NONE));
    ASSERT_EQ(r.trades.size(), 1u);
    ASSERT_EQ(r.status, OrderStatus::FILLED);
    ASSERT_TRUE(r.stp_cancels.empty());
}

TEST(stp_requires_an_owner) {
    // Owner 0 is anonymous: no prevention even with a mode set.
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 10));
    auto r = book.addLimit(own(buy(2, 10000, 10), 0, StpMode::CANCEL_BOTH));
    ASSERT_EQ(r.trades.size(), 1u);
}

TEST(stp_different_owners_trade_normally) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 10), kBob));
    auto r = book.addLimit(own(buy(2, 10000, 10), kAlice, StpMode::CANCEL_BOTH));
    ASSERT_EQ(r.trades.size(), 1u);
    ASSERT_TRUE(r.stp_cancels.empty());
}

TEST(stp_cancel_resting_removes_own_order_and_keeps_matching) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 10), kAlice));   // first in queue: Alice's own
    book.addLimit(own(sell(2, 10000, 10), kBob));
    auto r = book.addLimit(own(buy(3, 10000, 15), kAlice, StpMode::CANCEL_RESTING));
    ASSERT_EQ(r.stp_cancels.size(), 1u);
    ASSERT_EQ(r.stp_cancels[0], (EngineCancel{1, 10}));
    ASSERT_EQ(r.trades.size(), 1u);
    ASSERT_EQ(r.trades[0].resting_order_id, 2u);
    ASSERT_EQ(r.status, OrderStatus::PARTIALLY_FILLED);
    ASSERT_EQ(r.leaves_qty, 5u);
    ASSERT_FALSE(book.contains(1));
    ASSERT_EQ(book.bestBidQty(), 5u);
    ASSERT_VALID(book);
}

TEST(stp_cancel_aggressor_leaves_resting_order) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 10), kAlice));
    auto r = book.addLimit(own(buy(2, 10000, 10), kAlice, StpMode::CANCEL_AGGRESSOR));
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_EQ(r.filled_qty, 0u);
    ASSERT_TRUE(r.trades.empty());
    ASSERT_TRUE(r.stp_cancels.empty());
    ASSERT_FALSE(r.tob_changed);
    ASSERT_TRUE(book.contains(1));
    ASSERT_FALSE(book.contains(2));   // the remainder does not rest
    ASSERT_VALID(book);
}

TEST(stp_cancel_aggressor_after_partial_fill) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 5), kBob));
    book.addLimit(own(sell(2, 10000, 5), kAlice));
    book.addLimit(own(sell(3, 10000, 5), kBob));
    auto r = book.addLimit(own(buy(4, 10000, 15), kAlice, StpMode::CANCEL_AGGRESSOR));
    ASSERT_EQ(r.trades.size(), 1u);   // only the order ahead of Alice's own
    ASSERT_EQ(r.filled_qty, 5u);
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_EQ(book.bestAskQty(), 10u);
    ASSERT_VALID(book);
}

TEST(stp_cancel_both) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 10), kAlice));
    book.addLimit(own(sell(2, 10000, 10), kBob));
    auto r = book.addMarket(own(mktBuy(3, 10), kAlice, StpMode::CANCEL_BOTH));
    ASSERT_EQ(r.stp_cancels.size(), 1u);
    ASSERT_EQ(r.stp_cancels[0].order_id, 1u);
    ASSERT_TRUE(r.trades.empty());
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_TRUE(r.tob_changed);
    ASSERT_EQ(book.bestAskQty(), 10u);   // Bob's order untouched
    ASSERT_VALID(book);
}

TEST(stp_fok_is_still_all_or_nothing) {
    // Only 5 is reachable before Alice's own order would kill the aggressor,
    // so the FOK must not trade at all.
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 5), kBob));
    book.addLimit(own(sell(2, 10000, 5), kAlice));
    book.addLimit(own(sell(3, 10000, 5), kBob));
    auto r = book.addLimit(own(buy(4, 10000, 10, TimeInForce::FOK), kAlice, StpMode::CANCEL_AGGRESSOR));
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_TRUE(r.trades.empty());
    ASSERT_EQ(book.bestAskQty(), 15u);
    ASSERT_VALID(book);
}

TEST(stp_fok_cancel_resting_counts_only_other_owners) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 10), kAlice));
    book.addLimit(own(sell(2, 10000, 5), kBob));
    // 15 shown, but only 5 is someone else's: FOK 10 cannot fill.
    auto miss = book.addLimit(own(buy(3, 10000, 10, TimeInForce::FOK), kAlice, StpMode::CANCEL_RESTING));
    ASSERT_EQ(miss.status, OrderStatus::CANCELLED);
    ASSERT_TRUE(miss.stp_cancels.empty());   // a killed FOK has no side effects
    ASSERT_TRUE(book.contains(1));
    auto hit = book.addLimit(own(buy(4, 10000, 5, TimeInForce::FOK), kAlice, StpMode::CANCEL_RESTING));
    ASSERT_EQ(hit.status, OrderStatus::FILLED);
    ASSERT_EQ(hit.stp_cancels.size(), 1u);
    ASSERT_VALID(book);
}

TEST(stp_mode_is_inherited_by_replace) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10100, 10), kAlice));
    book.addLimit(own(buy(2, 10000, 10), kAlice, StpMode::CANCEL_AGGRESSOR));
    // Re-pricing the bid through Alice's own offer: cancelled, not traded.
    auto r = book.replace(replace(2, 3, 10100, 10));
    ASSERT_TRUE(r.trades.empty());
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_TRUE(book.contains(1));
    ASSERT_FALSE(book.contains(3));
    ASSERT_VALID(book);
}

TEST(stp_does_not_record_a_trade_price) {
    // A level consumed only by STP cancels prints nothing, so no stop elects.
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 1));
    book.addLimit(buy(2, 10000, 1));   // last trade 10000
    book.addStop(stopMkt(3, Side::BUY, 10050, 1));
    book.addLimit(own(sell(4, 10050, 10), kAlice));
    auto r = book.addLimit(own(buy(5, 10050, 10), kAlice, StpMode::CANCEL_RESTING));
    ASSERT_EQ(r.trades.size(), 0u);
    ASSERT_EQ(book.lastTradePrice(), 10000);
    ASSERT_EQ(book.pendingStopCount(), 1u);
    ASSERT_VALID(book);
}

// ─── Iceberg orders ──────────────────────────────────────────────────────────

TEST(iceberg_shows_only_its_peak) {
    OrderBook book(kSym);
    auto r = book.addLimit(sell(1, 10000, 100).withDisplay(10));
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    ASSERT_EQ(r.leaves_qty, 100u);
    ASSERT_EQ(book.bestAskQty(), 10u);
    ASSERT_EQ(book.hiddenQty(Side::SELL), 90u);
    ASSERT_EQ(book.depth(Side::SELL, 1)[0].qty, 10u);
    const auto o = book.findOrder(1);
    ASSERT_EQ(o->qty, 10u);
    ASSERT_EQ(o->hidden_qty, 90u);
    ASSERT_EQ(o->display_qty, 10u);
    ASSERT_VALID(book);
}

TEST(iceberg_replenish_goes_to_back_of_queue) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 30).withDisplay(10));
    book.addLimit(sell(2, 10000, 10));
    ASSERT_EQ(book.addLimit(buy(3, 10000, 10)).trades[0].resting_order_id, 1u);
    ASSERT_EQ(book.addLimit(buy(4, 10000, 10)).trades[0].resting_order_id, 2u);   // 1 lost priority
    ASSERT_EQ(book.addLimit(buy(5, 10000, 10)).trades[0].resting_order_id, 1u);
    ASSERT_EQ(book.bestAskQty(), 10u);
    ASSERT_EQ(book.hiddenQty(Side::SELL), 0u);
    ASSERT_VALID(book);
}

TEST(iceberg_one_sweep_consumes_successive_slices) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 30).withDisplay(10));
    auto r = book.addLimit(buy(2, 10000, 25));
    ASSERT_EQ(r.trades.size(), 3u);
    ASSERT_EQ(r.trades[0].qty, 10u);
    ASSERT_EQ(r.trades[1].qty, 10u);
    ASSERT_EQ(r.trades[2].qty, 5u);
    ASSERT_EQ(book.bestAskQty(), 5u);
    const auto o = book.findOrder(1);
    ASSERT_EQ(o->hidden_qty, 0u);
    ASSERT_EQ(o->display_qty, 0u);   // reserve used up: an ordinary order now
    ASSERT_VALID(book);
}

TEST(iceberg_aggressor_executes_full_quantity) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 30));
    auto r = book.addLimit(buy(2, 10000, 50).withDisplay(10));
    ASSERT_EQ(r.filled_qty, 30u);
    ASSERT_EQ(r.leaves_qty, 20u);
    ASSERT_EQ(r.status, OrderStatus::PARTIALLY_FILLED);
    ASSERT_EQ(book.bestBidQty(), 10u);
    ASSERT_EQ(book.hiddenQty(Side::BUY), 10u);
    ASSERT_VALID(book);
}

TEST(iceberg_fok_counts_hidden_quantity) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 30).withDisplay(10));
    auto r = book.addLimit(buy(2, 10000, 25, TimeInForce::FOK));
    ASSERT_EQ(r.status, OrderStatus::FILLED);
    auto k = book.addLimit(buy(3, 10000, 6, TimeInForce::FOK));
    ASSERT_EQ(k.status, OrderStatus::CANCELLED);
    ASSERT_VALID(book);
}

TEST(iceberg_cancel_removes_reserve) {
    OrderBook book(kSym);
    book.addLimit(buy(1, 10000, 50).withDisplay(5));
    ASSERT_TRUE(book.cancel(1).accepted());
    ASSERT_EQ(book.hiddenQty(Side::BUY), 0u);
    ASSERT_FALSE(book.hasBid());
    ASSERT_VALID(book);
}

TEST(iceberg_replace_in_place_trims_reserve_first) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 100).withDisplay(10));
    book.addLimit(sell(2, 10000, 10));
    auto r = book.replace(replace(1, 1, 10000, 50));
    ASSERT_EQ(r.leaves_qty, 50u);
    auto o = book.findOrder(1);
    ASSERT_EQ(o->qty, 10u);
    ASSERT_EQ(o->hidden_qty, 40u);
    // Priority kept: order 1 is still first.
    ASSERT_EQ(book.addLimit(buy(3, 10000, 1)).trades[0].resting_order_id, 1u);
    // Below the shown slice: the reserve goes, and the order is plain.
    book.replace(replace(1, 1, 10000, 4));
    o = book.findOrder(1);
    ASSERT_EQ(o->qty, 4u);
    ASSERT_EQ(o->hidden_qty, 0u);
    ASSERT_VALID(book);
}

TEST(iceberg_replace_reprice_keeps_peak_and_renames) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 100).withDisplay(10));
    auto r = book.replace(replace(1, 9, 10100, 60));
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    const auto o = book.findOrder(9);
    ASSERT_TRUE(o.has_value());
    ASSERT_EQ(o->qty, 10u);
    ASSERT_EQ(o->hidden_qty, 50u);
    ASSERT_EQ(o->display_qty, 10u);
    ASSERT_FALSE(book.contains(1));
    ASSERT_VALID(book);
}

TEST(iceberg_rename_in_place_moves_reserve) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 100).withDisplay(10));
    book.replace(replace(1, 7, 10000, 80));
    ASSERT_EQ(book.findOrder(7)->hidden_qty, 70u);
    ASSERT_TRUE(book.cancel(7).accepted());
    ASSERT_EQ(book.hiddenQty(Side::SELL), 0u);
    ASSERT_VALID(book);
}

TEST(iceberg_stp_cancel_reports_full_open_quantity) {
    OrderBook book(kSym);
    book.addLimit(own(sell(1, 10000, 100).withDisplay(10), kAlice));
    auto r = book.addLimit(own(buy(2, 10000, 5), kAlice, StpMode::CANCEL_RESTING));
    ASSERT_EQ(r.stp_cancels.size(), 1u);
    ASSERT_EQ(r.stp_cancels[0].qty, 100u);
    ASSERT_EQ(book.hiddenQty(Side::SELL), 0u);
    ASSERT_VALID(book);
}

TEST(iceberg_validation) {
    OrderBook book(kSym);
    ASSERT_EQ(book.addLimit(sell(1, 10000, 10).withDisplay(11)).reject_reason,
              RejectReason::INVALID_DISPLAY_QUANTITY);
    ASSERT_EQ(book.addLimit(sell(2, 10000, 10, TimeInForce::IOC).withDisplay(5)).reject_reason,
              RejectReason::INVALID_DISPLAY_QUANTITY);
    ASSERT_EQ(book.addLimit(sell(3, 10000, 10, TimeInForce::FOK).withDisplay(5)).reject_reason,
              RejectReason::INVALID_DISPLAY_QUANTITY);
    ASSERT_EQ(book.addMarket(mktBuy(4, 10).withDisplay(5)).reject_reason,
              RejectReason::INVALID_DISPLAY_QUANTITY);
    ASSERT_EQ(book.addStop(stopMkt(5, Side::BUY, 10100, 10).withDisplay(5)).reject_reason,
              RejectReason::INVALID_DISPLAY_QUANTITY);
    // display == qty is simply a fully displayed order; POST_ONLY icebergs are fine.
    ASSERT_TRUE(book.addLimit(sell(6, 10000, 10).withDisplay(10)).accepted());
    ASSERT_EQ(book.hiddenQty(Side::SELL), 0u);
    ASSERT_TRUE(book.addLimit(sell(7, 10100, 10, TimeInForce::POST_ONLY).withDisplay(2)).accepted());
    ASSERT_EQ(book.hiddenQty(Side::SELL), 8u);
    ASSERT_VALID(book);
}
