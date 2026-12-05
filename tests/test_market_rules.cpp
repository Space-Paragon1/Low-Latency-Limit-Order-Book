// Market rules: good-till-date expiry, instrument rules, price bands, trading
// halts and the circuit breaker.

#include "helpers.h"

#include "lob/MatchingEngine.h"
#include "lob/MessageParser.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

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

// ─── Price bands and market-order protection ─────────────────────────────────

namespace {

// 5% band around 100.00 before any trade.
InstrumentRules banded(Price reference = 10000) {
    InstrumentRules r;
    r.band_bps        = 500;
    r.reference_price = reference;
    return r;
}

}  // namespace

TEST(band_rejects_aggressive_prices_but_not_passive_ones) {
    OrderBook book(kSym, 64, banded());   // band [95.00, 105.00]
    ASSERT_EQ(book.addLimit(buy(1, 10501, 1)).reject_reason, RejectReason::PRICE_OUT_OF_BAND);
    ASSERT_TRUE(book.addLimit(buy(2, 10500, 1)).accepted());   // on the edge
    ASSERT_TRUE(book.addLimit(buy(3, 5000, 1)).accepted());    // far below: passive, fine
    ASSERT_EQ(book.addLimit(sell(4, 9499, 1)).reject_reason, RejectReason::PRICE_OUT_OF_BAND);
    ASSERT_TRUE(book.addLimit(sell(5, 20000, 1)).accepted());  // far above: passive, fine
    // Replace is checked against the original order's side.
    ASSERT_EQ(book.replace(replace(3, 6, 10600, 1)).reject_reason, RejectReason::PRICE_OUT_OF_BAND);
    ASSERT_TRUE(book.contains(3));
    ASSERT_VALID(book);
}

TEST(band_follows_the_last_trade) {
    OrderBook book(kSym, 64, banded());
    book.addLimit(sell(1, 10400, 1));
    book.addLimit(buy(2, 10400, 1));                  // trade at 104.00: band [98.80, 109.20]
    ASSERT_EQ(book.lastTradePrice(), 10400);
    ASSERT_TRUE(book.addLimit(buy(3, 10900, 1)).accepted());
    ASSERT_EQ(book.addLimit(buy(4, 10921, 1)).reject_reason, RejectReason::PRICE_OUT_OF_BAND);
    ASSERT_EQ(book.addLimit(sell(5, 9879, 1)).reject_reason, RejectReason::PRICE_OUT_OF_BAND);
}

TEST(band_needs_a_reference) {
    OrderBook book(kSym, 64, banded(0));   // no reference and no trade yet: no band
    ASSERT_TRUE(book.addLimit(buy(1, 99999, 1)).accepted());
    ASSERT_TRUE(book.addLimit(sell(2, 99999, 1)).accepted());   // trades at 999.99
    ASSERT_EQ(book.addLimit(buy(3, 200000, 1)).reject_reason, RejectReason::PRICE_OUT_OF_BAND);
}

TEST(market_order_protection_stops_at_the_band_edge) {
    OrderBook book(kSym, 64, banded());
    book.addLimit(sell(1, 10200, 10));
    book.addLimit(sell(2, 10500, 10));
    book.addLimit(sell(3, 10600, 10));   // passive, outside the band
    auto r = book.addMarket(mktBuy(4, 30));
    // 102.00 trades first, which moves the reference, but the cap was fixed
    // at entry (105.00): the 106.00 level is untouched.
    ASSERT_EQ(r.trades.size(), 2u);
    ASSERT_EQ(r.filled_qty, 20u);
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_EQ(book.bestAskPrice(), 10600);
    ASSERT_VALID(book);
}

TEST(market_fok_counts_only_liquidity_inside_the_band) {
    OrderBook book(kSym, 64, banded());
    book.addLimit(buy(1, 9600, 10));
    book.addLimit(buy(2, 9400, 10));   // below the 95.00 floor
    auto r = book.addMarket(mktSell(3, 15, TimeInForce::FOK));
    ASSERT_EQ(r.status, OrderStatus::CANCELLED);
    ASSERT_TRUE(r.trades.empty());
    r = book.addMarket(mktSell(4, 10, TimeInForce::FOK));
    ASSERT_EQ(r.status, OrderStatus::FILLED);
}

TEST(released_stop_market_is_protected_from_the_trigger_price) {
    OrderBook book(kSym, 64, banded());
    book.addStop(stopMkt(1, Side::SELL, 9900, 30));   // sell stop at 99.00
    book.addLimit(buy(2, 9900, 10));
    book.addLimit(buy(3, 9600, 10));
    book.addLimit(buy(4, 9300, 10));                  // passive, far below
    // A trade at 99.00 elects the stop; its band is 99.00 ± 4.95 → floor 94.05.
    auto r = book.addLimit(sell(5, 9900, 5));
    ASSERT_EQ(r.trades.size(), 3u);                   // 5 @ 99.00, then the stop: 5 @ 99.00, 10 @ 96.00
    ASSERT_EQ(r.trades[2].price, 9600);
    ASSERT_FALSE(book.contains(1));                   // remainder cancelled at the band edge
    ASSERT_EQ(book.bestBidPrice(), 9300);
    ASSERT_VALID(book);
}

TEST(stop_limit_orders_are_not_banded) {
    OrderBook book(kSym, 64, banded());
    // The limit 120.00 is far beyond the band, but a stop-limit carries its own limit.
    ASSERT_TRUE(book.addStop(stopLmt(1, Side::BUY, 10100, 12000, 5)).accepted());
}

TEST(band_width_does_not_overflow) {
    InstrumentRules r;
    r.band_bps = InstrumentRules::kMaxBandBps;
    const Price big = 9'000'000'000'000'000'000LL / 100;   // far beyond any real price
    ASSERT_EQ(r.bandWidth(big), big / 10'000 * 100'000 + big % 10'000 * 100'000 / 10'000);
    r.band_bps = 250;
    ASSERT_EQ(r.bandWidth(10000), 250);
    ASSERT_EQ(r.bandWidth(10001), 250);   // rounded down
}

TEST(instrument_band_attributes_parse) {
    using Kind = MessageParser::LineResult::Kind;
    auto r = MessageParser::parseInstrumentLine("ES,0.25,1,band_bps=500,reference=4500.00");
    ASSERT_TRUE(r.kind == Kind::EVENT);
    ASSERT_EQ(r.instrument.rules.band_bps, 500u);
    ASSERT_EQ(r.instrument.rules.reference_price, 450000);
    ASSERT_TRUE(MessageParser::parseInstrumentLine("ES,0.25,1,reference=4500.10").kind == Kind::INVALID);
    ASSERT_TRUE(MessageParser::parseInstrumentLine("ES,0.25,1,band_bps=100001").kind == Kind::INVALID);
}

// ─── Trading halts and circuit breaker ───────────────────────────────────────

namespace {

// Circuit breaker 5% around 100.00: trades must print within [95.00, 105.00].
InstrumentRules breaker(Price reference = 10000) {
    InstrumentRules r;
    r.halt_bps        = 500;
    r.reference_price = reference;
    return r;
}

}  // namespace

TEST(halt_rejects_new_business_but_accepts_cancels) {
    OrderBook book(kSym);
    book.addLimit(buy(1, 9900, 10));
    book.addLimit(sell(2, 10100, 10));
    book.addStop(stopMkt(3, Side::BUY, 10200, 5));
    auto r = book.apply(OrderEvent::halt(3, kSym));
    ASSERT_TRUE(r.status_changed);
    ASSERT_FALSE(r.tob_changed);
    ASSERT_TRUE(book.halted());
    ASSERT_EQ(book.haltReason(), HaltReason::ADMIN);
    const StatusUpdate s = book.makeStatus(3);
    ASSERT_EQ(s.timestamp, 3u);
    ASSERT_EQ(s.symbol, kSym);
    ASSERT_EQ(s.status, TradingStatus::HALTED);
    ASSERT_EQ(s.reason, HaltReason::ADMIN);
    ASSERT_FALSE(book.halt(3).status_changed);   // already halted

    ASSERT_EQ(book.addLimit(buy(4, 10100, 5)).reject_reason, RejectReason::MARKET_HALTED);
    ASSERT_EQ(book.addLimit(buy(5, 9000, 5)).reject_reason, RejectReason::MARKET_HALTED);   // even passive
    ASSERT_EQ(book.addMarket(mktSell(6, 5)).reject_reason, RejectReason::MARKET_HALTED);
    ASSERT_EQ(book.addStop(stopMkt(7, Side::SELL, 9800, 5)).reject_reason, RejectReason::MARKET_HALTED);
    ASSERT_EQ(book.replace(replace(1, 8, 9950, 10)).reject_reason, RejectReason::MARKET_HALTED);
    ASSERT_TRUE(book.contains(1));
    ASSERT_FALSE(book.contains(4));
    // Cancels still work, for resting orders and pending stops.
    ASSERT_EQ(book.cancel(2, 8).status, OrderStatus::CANCELLED);
    ASSERT_EQ(book.cancel(3, 8).status, OrderStatus::CANCELLED);
    ASSERT_EQ(book.pendingStopCount(), 0u);
    ASSERT_VALID(book);

    r = book.apply(OrderEvent::resume(9, kSym));
    ASSERT_TRUE(r.status_changed);
    ASSERT_EQ(book.status(), TradingStatus::TRADING);
    ASSERT_EQ(book.haltReason(), HaltReason::NONE);
    ASSERT_FALSE(book.resume(9).status_changed);   // already trading
    ASSERT_TRUE(book.addLimit(buy(10, 9950, 5)).accepted());
    ASSERT_VALID(book);
}

TEST(halted_book_still_expires_gtd_orders) {
    OrderBook book(kSym);
    book.addLimit(gtdBuy(1, 9900, 10, 50));
    book.addLimit(gtdSell(2, 10100, 10, 80));
    book.halt(3);
    // Rejected because of the halt, but the expiry due at 60 still runs.
    auto r = book.addLimit(at(sell(3, 9900, 10), 60));
    ASSERT_EQ(r.reject_reason, RejectReason::MARKET_HALTED);
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(r.expired[0], (EngineCancel{1, 10}));
    r = book.expire(80);
    ASSERT_EQ(r.expired.size(), 1u);
    ASSERT_EQ(book.gtdCount(), 0u);
    ASSERT_TRUE(book.halted());
    ASSERT_VALID(book);
}

TEST(circuit_breaker_halts_after_the_event_that_breached_it) {
    OrderBook book(kSym, 64, breaker());
    ASSERT_EQ(book.sessionReference(), 10000);
    book.addLimit(sell(1, 10400, 5));
    book.addLimit(sell(2, 10600, 5));
    book.addLimit(sell(3, 10800, 5));
    auto r = book.addLimit(buy(4, 10600, 10));   // 104.00 is inside the range, 106.00 is not
    ASSERT_EQ(r.trades.size(), 2u);              // the order completes first...
    ASSERT_EQ(r.status, OrderStatus::FILLED);
    ASSERT_TRUE(r.status_changed);               // ...then the book halts
    ASSERT_TRUE(book.halted());
    ASSERT_EQ(book.haltReason(), HaltReason::CIRCUIT_BREAKER);
    ASSERT_EQ(book.addLimit(buy(5, 10800, 5)).reject_reason, RejectReason::MARKET_HALTED);
    ASSERT_FALSE(book.halt(5).status_changed);   // an admin halt does not replace the reason
    ASSERT_EQ(book.haltReason(), HaltReason::CIRCUIT_BREAKER);
    ASSERT_EQ(book.sessionReference(), 10000);   // unchanged while halted
    // RESUME re-anchors the range on the last trade: [100.70, 111.30].
    ASSERT_TRUE(book.resume(6).status_changed);
    ASSERT_EQ(book.sessionReference(), 10600);
    r = book.addLimit(buy(7, 10800, 5));
    ASSERT_EQ(r.trades.size(), 1u);
    ASSERT_FALSE(r.status_changed);
    ASSERT_FALSE(book.halted());
    ASSERT_VALID(book);
}

TEST(circuit_breaker_range_edges_are_inclusive) {
    auto halts = [](Price px) {
        OrderBook book(kSym, 64, breaker());
        book.addLimit(sell(1, px, 1));
        return book.addLimit(buy(2, px, 1)).status_changed;
    };
    ASSERT_FALSE(halts(10500));
    ASSERT_TRUE(halts(10501));
    ASSERT_FALSE(halts(9500));
    ASSERT_TRUE(halts(9499));
}

TEST(circuit_breaker_anchors_on_the_first_trade_without_a_reference) {
    OrderBook book(kSym, 64, breaker(0));
    ASSERT_EQ(book.sessionReference(), 0);
    book.addLimit(sell(1, 20000, 1));
    book.addLimit(sell(2, 21100, 1));
    auto r = book.addLimit(buy(3, 20000, 1));   // the first trade sets the reference: [190.00, 210.00]
    ASSERT_FALSE(r.status_changed);
    ASSERT_EQ(book.sessionReference(), 20000);
    r = book.addLimit(buy(4, 21100, 1));
    ASSERT_TRUE(r.status_changed);
    ASSERT_EQ(book.haltReason(), HaltReason::CIRCUIT_BREAKER);
}

TEST(circuit_breaker_lets_the_stop_cascade_finish) {
    OrderBook book(kSym, 64, breaker());
    book.addLimit(sell(1, 10200, 5));
    book.addLimit(sell(2, 11000, 5));
    book.addStop(stopMkt(3, Side::BUY, 10200, 5));
    auto r = book.addLimit(buy(4, 10200, 5));   // trades at 102.00 and elects the stop
    ASSERT_EQ(r.trades.size(), 2u);             // the stop buys at 110.00 within the same event
    ASSERT_EQ(r.trades[1].price, 11000);
    ASSERT_TRUE(r.status_changed);
    ASSERT_EQ(book.haltReason(), HaltReason::CIRCUIT_BREAKER);
    ASSERT_EQ(book.pendingStopCount(), 0u);
    ASSERT_VALID(book);
}

TEST(circuit_breaker_off_never_halts) {
    OrderBook book(kSym, 64, banded(0));   // a band but no breaker
    book.addLimit(sell(1, 10000, 1));
    book.addLimit(buy(2, 10000, 1));
    book.addLimit(sell(3, 10500, 1));
    ASSERT_FALSE(book.addLimit(buy(4, 10500, 1)).status_changed);
    ASSERT_FALSE(book.halted());
}

TEST(halt_status_survives_book_state_round_trip) {
    OrderBook book(kSym, 64, breaker());
    book.addLimit(buy(1, 9900, 4));
    book.addLimit(sell(2, 10600, 5));
    book.addLimit(buy(3, 10600, 2));   // prints at 106.00: halted
    ASSERT_TRUE(book.halted());
    const BookState st = book.exportState();
    ASSERT_EQ(st.status, TradingStatus::HALTED);
    ASSERT_EQ(st.halt_reason, HaltReason::CIRCUIT_BREAKER);
    ASSERT_EQ(st.session_reference, 10000);
    OrderBook copy = OrderBook::fromState(st, 64, breaker());
    ASSERT_VALID(copy);
    ASSERT_TRUE(copy.exportState() == st);
    ASSERT_EQ(copy.haltReason(), HaltReason::CIRCUIT_BREAKER);
    ASSERT_EQ(copy.addLimit(buy(4, 9900, 1)).reject_reason, RejectReason::MARKET_HALTED);
    ASSERT_TRUE(copy.cancel(1, 4).status == OrderStatus::CANCELLED);
    ASSERT_TRUE(book.cancel(1, 4).status == OrderStatus::CANCELLED);
    book.resume(5);
    copy.resume(5);
    ASSERT_EQ(copy.sessionReference(), 10600);
    ASSERT_TRUE(book.exportState() == copy.exportState());
}

TEST(engine_halts_resumes_and_reports_status_after_trades_and_quotes) {
    MatchingEngine    engine;
    std::vector<char> seen;   // handler call order
    std::vector<StatusUpdate> updates;
    engine.setTradeHandler([&](const Trade&) { seen.push_back('T'); });
    engine.setTOBHandler([&](const TOBUpdate&) { seen.push_back('Q'); });
    engine.setStatusHandler([&](const StatusUpdate& u) {
        seen.push_back('S');
        updates.push_back(u);
    });
    const Symbol xyz("XYZ");
    // RESUME of a symbol with no book is a no-op and creates nothing.
    ASSERT_FALSE(engine.processEvent(OrderEvent::resume(1, xyz)).status_changed);
    ASSERT_EQ(engine.bookCount(), 0u);
    // HALT creates the book, so a symbol can be halted before its first order.
    ASSERT_TRUE(engine.processEvent(OrderEvent::halt(2, xyz)).status_changed);
    ASSERT_EQ(engine.bookCount(), 1u);
    ASSERT_EQ(updates.size(), 1u);
    ASSERT_EQ(updates[0].timestamp, 2u);
    ASSERT_EQ(updates[0].symbol, xyz);
    ASSERT_EQ(updates[0].status, TradingStatus::HALTED);
    ASSERT_EQ(updates[0].reason, HaltReason::ADMIN);
    const auto r = engine.processEvent(OrderEvent::limit(3, xyz, 1, Side::BUY, 10000, 5));
    ASSERT_EQ(r.reject_reason, RejectReason::MARKET_HALTED);
    engine.processEvent(OrderEvent::resume(4, xyz));
    ASSERT_EQ(updates.size(), 2u);
    ASSERT_EQ(updates[1].status, TradingStatus::TRADING);
    ASSERT_EQ(updates[1].reason, HaltReason::NONE);

    // A breaker trip is reported after the trade and the quote that caused it.
    const Symbol brk("BRK");
    engine.setInstrument(brk, breaker());
    engine.processEvent(OrderEvent::limit(5, brk, 2, Side::SELL, 11000, 5));
    seen.clear();
    engine.processEvent(OrderEvent::limit(6, brk, 3, Side::BUY, 11000, 5));
    ASSERT_EQ(std::string(seen.begin(), seen.end()), "TQS");
    ASSERT_EQ(updates.back().symbol, brk);
    ASSERT_EQ(updates.back().timestamp, 6u);
    ASSERT_EQ(updates.back().reason, HaltReason::CIRCUIT_BREAKER);
    ASSERT_TRUE(engine.getBook(brk)->halted());
    ASSERT_FALSE(engine.getBook(xyz)->halted());
}

TEST(instrument_halt_bps_parses) {
    using Kind = MessageParser::LineResult::Kind;
    auto r = MessageParser::parseInstrumentLine("ES,0.25,1,halt_bps=700");
    ASSERT_TRUE(r.kind == Kind::EVENT);
    ASSERT_EQ(r.instrument.rules.halt_bps, 700u);
    ASSERT_TRUE(MessageParser::parseInstrumentLine("ES,0.25,1,halt_bps=100001").kind == Kind::INVALID);
    ASSERT_TRUE(MessageParser::parseInstrumentLine("ES,0.25,1,halt_bps=-1").kind == Kind::INVALID);
}
