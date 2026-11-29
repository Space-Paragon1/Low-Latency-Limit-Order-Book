// Market rules: good-till-date expiry.

#include "helpers.h"

#include "lob/MatchingEngine.h"

using namespace lob;
using namespace th;

namespace {

// A GTD limit entered at time `ts` (= its id, as in helpers.h).
OrderEvent gtdBuy(OrderId id, Price px, Qty qty, Timestamp expire) {
    return buy(id, px, qty).withExpiry(expire);
}
OrderEvent gtdSell(OrderId id, Price px, Qty qty, Timestamp expire) {
    return sell(id, px, qty).withExpiry(expire);
}
OrderEvent at(OrderEvent e, Timestamp ts) {
    e.timestamp = ts;
    return e;
}

}  // namespace

// ─── Good-till-date ──────────────────────────────────────────────────────────

TEST(gtd_rests_like_gtc_until_its_expiry) {
    OrderBook book(kSym);
    auto r = book.addLimit(gtdSell(1, 10000, 10, 50));
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    ASSERT_EQ(book.gtdCount(), 1u);
    ASSERT_EQ(book.nextExpiry(), 50u);
    const auto info = book.findOrder(1);
    ASSERT_TRUE(info.has_value());
    ASSERT_EQ(info->tif, TimeInForce::GTD);
    ASSERT_EQ(info->expire_time, 50u);
    // Still live one tick before expiry: it trades.
    r = book.addLimit(at(buy(2, 10000, 4), 49));
    ASSERT_EQ(r.trades.size(), 1u);
    ASSERT_TRUE(r.expired.empty());
    ASSERT_VALID(book);
}

TEST(gtd_expired_order_never_trades) {
    OrderBook book(kSym);
    book.addLimit(gtdSell(1, 10000, 10, 50));
    // The crossing order arrives exactly at the expiry time: the resting
    // order is removed first and reported, then the buy rests.
    auto r = book.addLimit(at(buy(2, 10000, 10), 50));
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(r.expired[0], (EngineCancel{1, 10}));
    ASSERT_TRUE(r.trades.empty());
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    ASSERT_FALSE(book.contains(1));
    ASSERT_EQ(book.gtdCount(), 0u);
    ASSERT_EQ(book.bestBidPrice(), 10000);
    ASSERT_EQ(book.bestAskPrice(), 0);
    ASSERT_TRUE(r.tob_changed);
    ASSERT_VALID(book);
}

TEST(gtd_expiry_is_reported_even_when_the_event_is_rejected) {
    OrderBook book(kSym);
    book.addLimit(gtdBuy(1, 9900, 5, 20));
    auto r = book.addLimit(at(buy(2, 9900, 0), 30));   // qty 0: rejected
    ASSERT_EQ(r.status, OrderStatus::REJECTED);
    ASSERT_EQ(r.reject_reason, RejectReason::INVALID_QUANTITY);
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_TRUE(r.tob_changed);
    ASSERT_VALID(book);
}

TEST(gtd_cancel_of_an_expired_order_is_unknown) {
    OrderBook book(kSym);
    book.addLimit(gtdBuy(1, 9900, 5, 20));
    auto r = book.cancel(1, 25);
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(r.status, OrderStatus::REJECTED);
    ASSERT_EQ(r.reject_reason, RejectReason::UNKNOWN_ORDER);
    // The same cancel before expiry works and leaves nothing scheduled.
    book.addLimit(gtdBuy(2, 9900, 5, 100));
    r = book.cancel(2, 30);
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_EQ(book.gtdCount(), 0u);
    ASSERT_VALID(book);
}

TEST(gtd_expire_event_removes_due_orders_in_expiry_then_id_order) {
    OrderBook book(kSym);
    book.addLimit(gtdBuy(3, 9900, 1, 60));
    book.addLimit(gtdBuy(1, 9800, 2, 40));
    book.addLimit(gtdSell(2, 10100, 3, 60));
    book.addLimit(gtdSell(4, 10200, 4, 90));
    auto r = book.expire(60);
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    ASSERT_EQ(r.expired.size(), 3u);
    ASSERT_EQ(r.expired[0], (EngineCancel{1, 2}));   // earliest expiry
    ASSERT_EQ(r.expired[1], (EngineCancel{2, 3}));   // same expiry: lower id first
    ASSERT_EQ(r.expired[2], (EngineCancel{3, 1}));
    ASSERT_EQ(book.orderCount(), 1u);
    ASSERT_EQ(book.nextExpiry(), 90u);
    // EXPIRE through apply() / the engine does the same.
    r = book.apply(OrderEvent::expire(95, kSym));
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(book.orderCount(), 0u);
    ASSERT_VALID(book);
}

TEST(gtd_filled_and_partially_filled_orders) {
    OrderBook book(kSym);
    book.addLimit(gtdSell(1, 10000, 10, 100));
    book.addLimit(at(buy(2, 10000, 10), 10));   // fills it completely
    ASSERT_EQ(book.gtdCount(), 0u);
    book.addLimit(gtdSell(3, 10000, 10, 100));
    book.addLimit(at(buy(4, 10000, 4), 11));    // partial: 6 left, still GTD
    ASSERT_EQ(book.gtdCount(), 1u);
    auto r = book.expire(100);
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(r.expired[0], (EngineCancel{3, 6}));
    ASSERT_VALID(book);
}

TEST(gtd_iceberg_expiry_reports_hidden_quantity) {
    OrderBook book(kSym);
    book.addLimit(sell(1, 10000, 100).withDisplay(10).withExpiry(50));
    book.addLimit(at(buy(2, 10000, 15), 10));   // 15 traded: shows 5 of a new slice, 80 hidden
    auto r = book.expire(50);
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(r.expired[0], (EngineCancel{1, 85}));
    ASSERT_EQ(book.hiddenQty(Side::SELL), 0u);
    ASSERT_VALID(book);
}

TEST(gtd_replace_in_place_keeps_expiry_and_reprice_inherits_it) {
    OrderBook book(kSym);
    book.addLimit(gtdBuy(1, 9900, 10, 80));
    // Quantity down at the same price: in place, new id, same expiry.
    auto r = book.replace(replace(1, 2, 9900, 6));
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    ASSERT_EQ(book.findOrder(2)->expire_time, 80u);
    // New price: a new order that inherits GTD and the expiry.
    r = book.replace(replace(2, 3, 9950, 6));
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    const auto info = book.findOrder(3);
    ASSERT_EQ(info->tif, TimeInForce::GTD);
    ASSERT_EQ(info->expire_time, 80u);
    ASSERT_EQ(book.gtdCount(), 1u);
    r = book.expire(80);
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(r.expired[0].order_id, 3u);
    ASSERT_VALID(book);
}

TEST(gtd_id_reuse_does_not_inherit_a_stale_schedule) {
    OrderBook book(kSym);
    book.addLimit(gtdBuy(1, 9900, 10, 40));
    book.cancel(1, 2);
    book.addLimit(at(buy(1, 9900, 10), 3));   // same id, now GTC
    auto r = book.expire(40);
    ASSERT_TRUE(r.expired.empty());
    ASSERT_TRUE(book.contains(1));
    book.cancel(1, 41);
    book.addLimit(at(buy(1, 9900, 10).withExpiry(200), 42));   // same id, later expiry
    r = book.expire(100);
    ASSERT_TRUE(r.expired.empty());
    ASSERT_EQ(book.expire(200).expired.size(), 1u);
    ASSERT_VALID(book);
}

TEST(gtd_validation) {
    OrderBook book(kSym);
    // GTD needs an expiry after the order's own timestamp.
    ASSERT_EQ(book.addLimit(buy(10, 9900, 1).withExpiry(0)).reject_reason, RejectReason::INVALID_EXPIRE_TIME);
    ASSERT_EQ(book.addLimit(buy(10, 9900, 1).withExpiry(10)).reject_reason, RejectReason::INVALID_EXPIRE_TIME);
    // An expiry on anything but GTD is a mistake, not ignored.
    OrderEvent stray = buy(11, 9900, 1);
    stray.expire_time = 100;
    ASSERT_EQ(book.addLimit(stray).reject_reason, RejectReason::INVALID_EXPIRE_TIME);
    // Orders that cannot rest cannot be GTD.
    OrderEvent mkt = mktBuy(12, 1);
    mkt.tif = TimeInForce::GTD;
    ASSERT_EQ(book.addMarket(mkt).reject_reason, RejectReason::INVALID_TIME_IN_FORCE);
    ASSERT_EQ(book.addStop(stopMkt(13, Side::BUY, 10100, 1).withExpiry(100)).reject_reason,
              RejectReason::INVALID_TIME_IN_FORCE);
    OrderEvent stop = stopMkt(14, Side::BUY, 10100, 1);
    stop.expire_time = 100;
    ASSERT_EQ(book.addStop(stop).reject_reason, RejectReason::INVALID_EXPIRE_TIME);
    ASSERT_EQ(book.orderCount(), 0u);
}

TEST(gtd_stale_schedule_entries_are_compacted) {
    OrderBook book(kSym);
    // Many GTD orders far in the future, each cancelled: the schedule must not
    // grow without bound.
    for (OrderId id = 1; id <= 5000; ++id) {
        book.addLimit(at(buy(id, 9900, 1).withExpiry(1'000'000), id));
        book.cancel(id, id);
    }
    ASSERT_EQ(book.gtdCount(), 0u);
    ASSERT_EQ(book.expire(1'000'000).expired.size(), 0u);
    ASSERT_EQ(book.nextExpiry(), 0u);
    ASSERT_VALID(book);
}

TEST(gtd_engine_expiry_helpers) {
    MatchingEngine engine;
    engine.processEvent(OrderEvent::limit(1, "AAA", 1, Side::BUY, 9900, 1).withExpiry(70));
    engine.processEvent(OrderEvent::limit(2, "BBB", 2, Side::BUY, 9900, 1).withExpiry(50));
    engine.processEvent(OrderEvent::limit(3, "CCC", 3, Side::BUY, 9900, 1));
    ASSERT_EQ(engine.nextExpiry(), 50u);
    auto due = engine.booksWithExpiryDue(70);
    ASSERT_EQ(due.size(), 2u);
    ASSERT_EQ(due[0], Symbol("AAA"));
    ASSERT_EQ(due[1], Symbol("BBB"));
    auto r = engine.processEvent(OrderEvent::expire(70, "AAA"));
    ASSERT_EQ(r.expired.size(), 1u);
    // EXPIRE for a symbol with no book is a harmless no-op.
    r = engine.processEvent(OrderEvent::expire(70, "ZZZ"));
    ASSERT_EQ(r.status, OrderStatus::ACTIVE);
    ASSERT_EQ(engine.bookCount(), 3u);
}
