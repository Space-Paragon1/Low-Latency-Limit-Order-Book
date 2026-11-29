// Market rules: good-till-date expiry, instrument rules.

#include "helpers.h"

#include "lob/MatchingEngine.h"
#include "lob/MessageParser.h"

#include <cstdio>
#include <filesystem>
#include <fstream>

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

// ─── Instrument rules ────────────────────────────────────────────────────────

namespace {

InstrumentRules coarse() {
    InstrumentRules r;
    r.tick_size = 5;     // 0.05
    r.lot_size  = 10;
    r.min_qty   = 20;
    r.max_qty   = 1000;
    return r;
}

}  // namespace

TEST(rules_reject_off_tick_prices_everywhere) {
    OrderBook book(kSym, 64, coarse());
    ASSERT_EQ(book.addLimit(buy(1, 10002, 20)).reject_reason, RejectReason::INVALID_TICK_SIZE);
    ASSERT_EQ(book.addLimit(buy(1, 0, 20)).reject_reason, RejectReason::INVALID_PRICE);
    ASSERT_EQ(book.addStop(stopMkt(2, Side::BUY, 10101, 20)).reject_reason, RejectReason::INVALID_TICK_SIZE);
    ASSERT_EQ(book.addStop(stopLmt(3, Side::BUY, 10100, 10107, 20)).reject_reason,
              RejectReason::INVALID_TICK_SIZE);
    ASSERT_TRUE(book.addLimit(buy(4, 10000, 20)).accepted());
    ASSERT_EQ(book.replace(replace(4, 5, 10001, 20)).reject_reason, RejectReason::INVALID_TICK_SIZE);
    ASSERT_TRUE(book.replace(replace(4, 5, 10005, 20)).accepted());
    ASSERT_VALID(book);
}

TEST(rules_reject_off_lot_and_out_of_range_quantities) {
    OrderBook book(kSym, 64, coarse());
    ASSERT_EQ(book.addLimit(buy(1, 10000, 25)).reject_reason, RejectReason::INVALID_LOT_SIZE);
    ASSERT_EQ(book.addLimit(buy(1, 10000, 10)).reject_reason, RejectReason::INVALID_QUANTITY);    // < min
    ASSERT_EQ(book.addLimit(buy(1, 10000, 1010)).reject_reason, RejectReason::INVALID_QUANTITY);  // > max
    ASSERT_EQ(book.addMarket(mktBuy(2, 33)).reject_reason, RejectReason::INVALID_LOT_SIZE);
    ASSERT_EQ(book.addStop(stopMkt(3, Side::SELL, 9900, 25)).reject_reason, RejectReason::INVALID_LOT_SIZE);
    // Iceberg display sizes must be whole lots too.
    ASSERT_EQ(book.addLimit(buy(4, 10000, 100).withDisplay(15)).reject_reason,
              RejectReason::INVALID_DISPLAY_QUANTITY);
    ASSERT_TRUE(book.addLimit(buy(4, 10000, 100).withDisplay(20)).accepted());
    ASSERT_EQ(book.replace(replace(4, 4, 10000, 55)).reject_reason, RejectReason::INVALID_LOT_SIZE);
    ASSERT_TRUE(book.replace(replace(4, 4, 10000, 50)).accepted());
    ASSERT_VALID(book);
}

TEST(rules_must_be_self_consistent) {
    InstrumentRules r;
    r.tick_size = 0;
    ASSERT_FALSE(r.valid());
    r = InstrumentRules{};
    r.lot_size = 10;
    r.min_qty  = 15;   // not a lot multiple
    ASSERT_FALSE(r.valid());
    r.min_qty = 100;
    r.max_qty = 50;    // min > max
    ASSERT_FALSE(r.valid());
    bool threw = false;
    try {
        OrderBook book(kSym, 64, r);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    ASSERT_TRUE(threw);
}

TEST(engine_applies_per_symbol_rules_and_can_refuse_unknown_symbols) {
    MatchingEngine engine;
    engine.setInstrument("ES", coarse());
    // Unknown symbols trade under the defaults while allowed.
    ASSERT_TRUE(engine.processEvent(OrderEvent::limit(1, "ZZZ", 1, Side::BUY, 10001, 1)).accepted());
    ASSERT_EQ(engine.processEvent(OrderEvent::limit(2, "ES", 2, Side::BUY, 10001, 20)).reject_reason,
              RejectReason::INVALID_TICK_SIZE);
    engine.setAllowUnknownSymbols(false);
    ASSERT_EQ(engine.processEvent(OrderEvent::limit(3, "NEW", 3, Side::BUY, 10000, 1)).reject_reason,
              RejectReason::UNKNOWN_SYMBOL);
    ASSERT_EQ(engine.processEvent(OrderEvent::cancel(4, "NEW", 3)).reject_reason, RejectReason::UNKNOWN_SYMBOL);
    ASSERT_TRUE(engine.getBook("NEW") == nullptr);
    // A book that already exists keeps working.
    ASSERT_TRUE(engine.processEvent(OrderEvent::limit(5, "ZZZ", 5, Side::BUY, 10000, 1)).accepted());
    // Rules can be changed for an existing book; they apply to new orders only.
    InstrumentRules lots;
    lots.lot_size = 5;
    engine.setInstrument("ZZZ", lots);
    ASSERT_EQ(engine.processEvent(OrderEvent::limit(6, "ZZZ", 6, Side::BUY, 10000, 1)).reject_reason,
              RejectReason::INVALID_LOT_SIZE);
    ASSERT_EQ(engine.getBook("ZZZ")->orderCount(), 2u);
}

TEST(instrument_lines_parse_and_report_errors) {
    using Kind = MessageParser::LineResult::Kind;
    auto r = MessageParser::parseInstrumentLine("ES, 0.25, 1, max_qty=500, min_qty=1");
    ASSERT_TRUE(r.kind == Kind::EVENT);
    ASSERT_EQ(r.instrument.symbol, Symbol("ES"));
    ASSERT_EQ(r.instrument.rules.tick_size, 25);
    ASSERT_EQ(r.instrument.rules.lot_size, 1u);
    ASSERT_EQ(r.instrument.rules.max_qty, 500u);
    ASSERT_EQ(r.instrument.rules.min_qty, 1u);
    ASSERT_TRUE(MessageParser::parseInstrumentLine("# comment").kind == Kind::SKIP);
    struct Case { const char* line; const char* reason; };
    const Case cases[] = {
        {"ES,0.25", "expected symbol,tick_size,lot_size"},
        {"ES,0,1", "invalid tick size"},
        {"ES,0.001,1", "invalid tick size"},
        {"ES,0.25,0", "invalid lot size"},
        {"ES,0.25,10,min_qty=5", "inconsistent rules (min/max must be lot multiples, min <= max)"},
        {"ES,0.25,1,colour=red", "unknown instrument attribute"},
        {"ES,0.25,1,max_qty", "expected attr=value"},
    };
    for (const auto& c : cases) {
        const auto x = MessageParser::parseInstrumentLine(c.line);
        if (x.kind != Kind::INVALID) FAIL("accepted: " << c.line);
        if (x.error != c.reason) FAIL(c.line << "\n  reason: " << x.error << "\n  wanted: " << c.reason);
    }
}

TEST(instruments_file_flags_duplicates) {
    const auto path = (std::filesystem::temp_directory_path() / "lob_instruments_test.csv").string();
    {
        std::ofstream out(path);
        out << "# symbol,tick,lot\nAAPL,0.01,1\nES,0.25,1\n\nAAPL,0.05,1\nBAD,x,1\n";
    }
    const auto parsed = MessageParser::parseInstrumentsFile(path);
    std::remove(path.c_str());
    ASSERT_EQ(parsed.instruments.size(), 2u);
    ASSERT_EQ(parsed.errors.size(), 2u);
    ASSERT_EQ(parsed.errors[0].line, 5u);
    ASSERT_EQ(parsed.errors[0].message, std::string("duplicate symbol"));
    ASSERT_EQ(parsed.errors[1].line, 6u);
}
