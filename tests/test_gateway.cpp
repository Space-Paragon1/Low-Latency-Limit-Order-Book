// Network gateway integration tests over loopback TCP + UDP (POSIX only).

#include "helpers.h"
#include "lob/Sha256.h"

#include "../fuzz/protocol_target.h"
#include "lob/net/Client.h"
#include "lob/net/Gateway.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <thread>

using namespace lob;
using namespace lob::net;
namespace fs = std::filesystem;

namespace {

constexpr int kTimeoutMs = 3000;

// A gateway running on its own thread, publishing market data to a local
// receiver.  Stats/engine may be inspected after stop().
class Harness {
public:
    explicit Harness(GatewayConfig cfg = {}) {
        cfg.md_address = "127.0.0.1";
        cfg.md_port    = md.port();
        cfg.expected_orders_per_book = 1024;
        gw     = std::make_unique<Gateway>(cfg);
        thread = std::thread([this] { gw->run(stop_flag); });
    }
    ~Harness() { stop(); }

    void stop() {
        if (thread.joinable()) {
            stop_flag = true;
            thread.join();
        }
    }
    OrderEntryClient connect(OwnerId owner = 0) {
        OrderEntryClient c("127.0.0.1", gw->port());
        if (owner != 0) {
            Logon logon;
            logon.owner = owner;
            c.send(logon);
            Report r;
            if (!c.receive(r, kTimeoutMs) || !std::holds_alternative<LogonAck>(r))
                throw std::runtime_error("no logon ack");
        }
        return c;
    }
    // Next market data message of type M (skipping others).
    template <class M>
    M nextMd() {
        for (;;) {
            while (!pending.empty()) {
                const MdMessage m = pending.front();
                pending.erase(pending.begin());
                if (const auto* x = std::get_if<M>(&m)) return *x;
            }
            if (!md.receive(pending, kTimeoutMs)) throw std::runtime_error("no market data");
        }
    }

    MarketDataReceiver       md;
    std::unique_ptr<Gateway> gw;
    std::atomic<bool>        stop_flag{false};
    std::thread              thread;
    std::vector<MdMessage>   pending;
};

template <class M>
M expect(OrderEntryClient& c) {
    Report r;
    if (!c.receive(r, kTimeoutMs)) throw std::runtime_error("timed out waiting for a report");
    if (const auto* m = std::get_if<M>(&r)) return *m;
    throw std::runtime_error("unexpected report type (variant index " + std::to_string(r.index()) + ")");
}

bool quiet(OrderEntryClient& c, int ms = 100) {
    Report r;
    return !c.receive(r, ms);
}

NewOrder limit(std::uint64_t cl, Side side, Price px, Qty qty, TimeInForce tif = TimeInForce::GTC) {
    NewOrder m;
    m.cl_ord_id = cl;
    m.symbol    = Symbol("AAPL");
    m.side      = side;
    m.ord_type  = OrdType::LIMIT;
    m.tif       = tif;
    m.price     = px;
    m.qty       = qty;
    return m;
}

NewOrder market(std::uint64_t cl, Side side, Qty qty) {
    NewOrder m = limit(cl, side, 0, qty);
    m.ord_type = OrdType::MARKET;
    return m;
}

}  // namespace

TEST(protocol_messages_round_trip) {
    unsigned char buf[kMaxMessageSize];
    NewOrder n = limit(42, Side::SELL, 15025, 300, TimeInForce::POST_ONLY);
    n.stp         = StpMode::CANCEL_BOTH;
    n.display_qty = 50;
    ASSERT_EQ(encode(n, buf), NewOrder::kSize);
    NewOrder back;
    ASSERT_TRUE(decode(buf, NewOrder::kSize, back));
    ASSERT_EQ(back.cl_ord_id, 42u);
    ASSERT_EQ(back.symbol, Symbol("AAPL"));
    ASSERT_EQ(back.tif, TimeInForce::POST_ONLY);
    ASSERT_EQ(back.stp, StpMode::CANCEL_BOTH);
    ASSERT_EQ(back.display_qty, 50u);
    n.tif         = TimeInForce::GTD;
    n.expire_time = 1'700'000'000'000'000'000ULL;
    encode(n, buf);
    ASSERT_TRUE(decode(buf, NewOrder::kSize, back));
    ASSERT_EQ(back.tif, TimeInForce::GTD);
    ASSERT_EQ(back.expire_time, n.expire_time);
    ASSERT_EQ(encode(Executed{}, buf), Executed::kSize);
    ASSERT_EQ(encode(MdTob{}, buf), MdTob::kSize);
    ASSERT_EQ(encode(Logon{}, buf), Logon::kSize);

    encode(n, buf);
    buf[kHeaderSize + 24] = 9;   // side out of range
    ASSERT_FALSE(decode(buf, NewOrder::kSize, back));
    MsgType     t{};
    std::size_t sz = 0;
    unsigned char bad[4] = {4, 0, 'Z', 0};
    ASSERT_TRUE(peekFrame(bad, 4, t, sz) == Frame::BAD);
    encode(Cancel{7}, buf);
    ASSERT_TRUE(peekFrame(buf, 5, t, sz) == Frame::INCOMPLETE);
    ASSERT_TRUE(peekFrame(buf, Cancel::kSize, t, sz) == Frame::OK);
}

TEST(gateway_resolves_host_names) {
    GatewayConfig cfg;   // e.g. a container name in a docker compose network
    cfg.bind_address = "localhost";
    cfg.md_address   = "localhost";
    MarketDataReceiver md;
    cfg.md_port = md.port();
    Gateway gw(cfg);
    ASSERT_NE(gw.port(), 0);
    OrderEntryClient c("localhost", gw.port());

    cfg.md_address = "no-such-host.invalid";   // RFC 6761: never resolves
    bool threw = false;
    try {
        Gateway bad(cfg);
    } catch (const std::runtime_error& e) {
        threw = std::string(e.what()).find("cannot resolve 'no-such-host.invalid'") != std::string::npos;
    }
    ASSERT_TRUE(threw);
}

TEST(gateway_accepts_rests_and_publishes_tob) {
    Harness h;
    auto    c = h.connect();
    c.send(limit(1, Side::BUY, 10000, 100));
    const auto a = expect<Accepted>(c);
    ASSERT_EQ(a.cl_ord_id, 1u);
    ASSERT_EQ(a.qty, 100u);
    ASSERT_GT(a.order_id, 0u);
    ASSERT_TRUE(quiet(c));
    const auto q = h.nextMd<MdTob>();
    ASSERT_EQ(q.symbol, Symbol("AAPL"));
    ASSERT_EQ(q.bid_price, 10000);
    ASSERT_EQ(q.bid_qty, 100u);
}

TEST(gateway_reports_both_sides_of_a_trade) {
    Harness h;
    auto    seller = h.connect();
    auto    buyer  = h.connect();
    seller.send(limit(10, Side::SELL, 10000, 100));
    expect<Accepted>(seller);
    buyer.send(limit(20, Side::BUY, 10000, 30, TimeInForce::IOC));
    expect<Accepted>(buyer);
    const auto take = expect<Executed>(buyer);
    ASSERT_EQ(take.cl_ord_id, 20u);
    ASSERT_EQ(take.qty, 30u);
    ASSERT_EQ(take.leaves_qty, 0u);
    ASSERT_TRUE(take.liquidity == Liquidity::REMOVED);
    const auto make = expect<Executed>(seller);
    ASSERT_EQ(make.cl_ord_id, 10u);
    ASSERT_EQ(make.leaves_qty, 70u);
    ASSERT_TRUE(make.liquidity == Liquidity::ADDED);
    ASSERT_EQ(make.match_id, take.match_id);
    ASSERT_TRUE(quiet(buyer));

    const auto t = h.nextMd<MdTrade>();
    ASSERT_EQ(t.qty, 30u);
    ASSERT_EQ(t.match_id, take.match_id);
    ASSERT_TRUE(t.aggressor == Side::BUY);

    // Market order larger than the book: fill, then the remainder is cancelled.
    buyer.send(market(21, Side::BUY, 200));
    expect<Accepted>(buyer);
    ASSERT_EQ(expect<Executed>(buyer).qty, 70u);
    const auto rest = expect<Cancelled>(buyer);
    ASSERT_EQ(rest.qty, 130u);
    ASSERT_TRUE(rest.reason == CancelReason::NOT_RESTED);
    ASSERT_EQ(expect<Executed>(seller).leaves_qty, 0u);
}

TEST(gateway_rejects_bad_requests) {
    Harness h;
    auto    c = h.connect();
    c.send(limit(1, Side::BUY, 10000, 10));
    expect<Accepted>(c);
    c.send(limit(1, Side::BUY, 9900, 10));   // cl_ord_id still live
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::DUPLICATE_ORDER_ID);
    c.send(limit(2, Side::BUY, 10000, 0));
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::INVALID_QUANTITY);
    c.send(limit(3, Side::BUY, 0, 10));
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::INVALID_PRICE);
    c.send(Cancel{99});
    ASSERT_TRUE(expect<CancelRejected>(c).reason == RejectReason::UNKNOWN_ORDER);
    c.send(Replace{98, 97, 10000, 5});
    ASSERT_TRUE(expect<CancelRejected>(c).reason == RejectReason::UNKNOWN_ORDER);
}

TEST(gateway_cancel_and_replace) {
    Harness h;
    auto    c = h.connect();
    c.send(limit(1, Side::SELL, 10100, 50));
    const auto a = expect<Accepted>(c);
    c.send(Replace{1, 2, 10200, 40});
    const auto r = expect<Replaced>(c);
    ASSERT_EQ(r.orig_cl_ord_id, 1u);
    ASSERT_EQ(r.new_cl_ord_id, 2u);
    ASSERT_NE(r.order_id, a.order_id);
    c.send(Cancel{1});   // the old id is gone
    ASSERT_TRUE(expect<CancelRejected>(c).reason == RejectReason::UNKNOWN_ORDER);
    c.send(Cancel{2});
    const auto x = expect<Cancelled>(c);
    ASSERT_EQ(x.qty, 40u);
    ASSERT_TRUE(x.reason == CancelReason::USER);
    // cl_ord_id 2 may be reused once the order is done.
    c.send(limit(2, Side::SELL, 10100, 5));
    expect<Accepted>(c);
}

TEST(gateway_self_trade_prevention_spans_sessions_of_one_owner) {
    Harness h;
    auto    desk1 = h.connect(7);   // same firm on two connections
    auto    desk2 = h.connect(7);
    auto    other = h.connect(8);
    desk1.send(limit(1, Side::SELL, 10000, 10));
    expect<Accepted>(desk1);
    other.send(limit(1, Side::SELL, 10000, 10));
    expect<Accepted>(other);

    NewOrder b = limit(5, Side::BUY, 10000, 15);
    b.stp      = StpMode::CANCEL_RESTING;
    desk2.send(b);
    expect<Accepted>(desk2);
    const auto stp = expect<Cancelled>(desk1);
    ASSERT_TRUE(stp.reason == CancelReason::SELF_TRADE);
    ASSERT_EQ(stp.qty, 10u);
    ASSERT_EQ(expect<Executed>(desk2).qty, 10u);   // traded with the other firm only
    ASSERT_EQ(expect<Executed>(other).leaves_qty, 0u);
    ASSERT_TRUE(quiet(desk2));                     // remaining 5 rests
}

TEST(gateway_iceberg_shows_only_display_quantity) {
    Harness h;
    auto    c = h.connect();
    NewOrder m    = limit(1, Side::SELL, 10100, 1000);
    m.display_qty = 100;
    c.send(m);
    expect<Accepted>(c);
    const auto q = h.nextMd<MdTob>();
    ASSERT_EQ(q.ask_qty, 100u);
}

TEST(gateway_expires_gtd_orders_on_its_own_timer) {
    Harness h;
    auto    c = h.connect();
    const auto now = static_cast<Timestamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::system_clock::now().time_since_epoch())
                                                .count());
    NewOrder m    = limit(1, Side::BUY, 9900, 40, TimeInForce::GTD);
    m.expire_time = now + 150'000'000;   // 150 ms
    c.send(m);
    expect<Accepted>(c);
    ASSERT_EQ(h.nextMd<MdTob>().bid_qty, 40u);
    // No further traffic from the client: the gateway's timer expires it.
    const auto gone = expect<Cancelled>(c);
    ASSERT_EQ(gone.cl_ord_id, 1u);
    ASSERT_EQ(gone.qty, 40u);
    ASSERT_TRUE(gone.reason == CancelReason::EXPIRED);
    ASSERT_EQ(h.nextMd<MdTob>().bid_qty, 0u);
    // A GTD order whose expiry has already passed is rejected.
    m.cl_ord_id   = 2;
    m.expire_time = now;
    c.send(m);
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::INVALID_EXPIRE_TIME);
    h.stop();
    ASSERT_EQ(h.gw->stats().expired, 1u);
}

TEST(gateway_enforces_instrument_rules) {
    const fs::path file = fs::temp_directory_path() / "lob_gateway_instruments.csv";
    {
        std::ofstream out(file);
        out << "AAPL,0.05,10\n";
    }
    GatewayConfig cfg;
    cfg.instruments_path = file.string();
    Harness h(cfg);
    auto    c = h.connect();
    c.send(limit(1, Side::BUY, 10001, 10));   // 100.01 is not a 0.05 multiple
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::INVALID_TICK_SIZE);
    c.send(limit(2, Side::BUY, 10005, 15));
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::INVALID_LOT_SIZE);
    NewOrder other = limit(3, Side::BUY, 10000, 10);
    other.symbol   = Symbol("MSFT");          // not listed
    c.send(other);
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::UNKNOWN_SYMBOL);
    c.send(limit(4, Side::BUY, 10005, 20));
    expect<Accepted>(c);
    fs::remove(file);
}

TEST(gateway_circuit_breaker_halts_trading_and_publishes_status) {
    const fs::path file = fs::temp_directory_path() / "lob_gateway_breaker.csv";
    {
        std::ofstream out(file);
        out << "AAPL,0.01,1,halt_bps=500,reference=100.00\n";   // trades must stay within 5%
    }
    GatewayConfig cfg;
    cfg.instruments_path = file.string();
    Harness h(cfg);
    auto    maker = h.connect();
    auto    taker = h.connect();
    maker.send(limit(1, Side::BUY, 9900, 10));
    expect<Accepted>(maker);
    maker.send(limit(2, Side::SELL, 10600, 10));   // 6% above the reference: resting is fine
    expect<Accepted>(maker);
    taker.send(limit(1, Side::BUY, 10600, 4));
    expect<Accepted>(taker);
    ASSERT_EQ(expect<Executed>(taker).qty, 4u);       // the trade goes through...
    ASSERT_EQ(expect<Executed>(maker).leaves_qty, 6u);
    const auto st = h.nextMd<MdStatus>();             // ...then the book halts
    ASSERT_TRUE(st.status == TradingStatus::HALTED);
    ASSERT_TRUE(st.reason == HaltReason::CIRCUIT_BREAKER);
    ASSERT_EQ(st.symbol, Symbol("AAPL"));

    taker.send(limit(2, Side::BUY, 10600, 1));
    ASSERT_TRUE(expect<Rejected>(taker).reason == RejectReason::MARKET_HALTED);
    taker.send(market(3, Side::SELL, 1));
    ASSERT_TRUE(expect<Rejected>(taker).reason == RejectReason::MARKET_HALTED);
    maker.send(Replace{1, 3, 9950, 10});
    ASSERT_TRUE(expect<CancelRejected>(maker).reason == RejectReason::MARKET_HALTED);
    maker.send(Cancel{2});                            // cancels are still accepted
    ASSERT_EQ(expect<Cancelled>(maker).qty, 6u);
    h.stop();
    ASSERT_EQ(h.gw->stats().status_changes, 1u);
    fs::remove(file);
}

TEST(gateway_cancels_orders_on_disconnect) {
    Harness h;
    {
        auto gone = h.connect();
        gone.send(limit(1, Side::SELL, 10000, 25));
        expect<Accepted>(gone);
        ASSERT_EQ(h.nextMd<MdTob>().ask_qty, 25u);
    }   // connection closed
    const auto q = h.nextMd<MdTob>();
    ASSERT_EQ(q.ask_price, 0);
    ASSERT_EQ(q.ask_qty, 0u);
    auto c = h.connect();
    c.send(market(1, Side::BUY, 10));
    expect<Accepted>(c);
    ASSERT_EQ(expect<Cancelled>(c).qty, 10u);   // nothing left to trade against
    h.stop();
    ASSERT_EQ(h.gw->stats().sessions_closed, 1u);
}

TEST(gateway_drops_sessions_that_violate_the_protocol) {
    Harness h;
    auto    c = h.connect();
    const unsigned char garbage[] = {0x10, 0x00, 'N', 0x00, 1, 2, 3, 4};   // wrong length for 'N'
    c.sendRaw(garbage, sizeof garbage);
    ASSERT_TRUE(c.waitClosed(kTimeoutMs));
    h.stop();
    ASSERT_EQ(h.gw->stats().protocol_errors, 1u);
}

TEST(gateway_pipelined_orders_and_contiguous_market_data) {
    Harness       h;
    auto          c = h.connect();
    constexpr int kOrders = 2000;
    for (int i = 0; i < kOrders; ++i)
        c.send(limit(static_cast<std::uint64_t>(i + 1), i % 2 ? Side::BUY : Side::SELL,
                     i % 2 ? 9900 - i % 50 : 10100 + i % 50, 10));
    for (int i = 0; i < kOrders; ++i) ASSERT_EQ(expect<Accepted>(c).cl_ord_id, static_cast<std::uint64_t>(i + 1));
    c.send(market(kOrders + 1, Side::BUY, 1));   // a final event, then drain the feed
    expect<Accepted>(c);
    expect<Executed>(c);
    h.stop();
    std::vector<MdMessage> all;
    while (h.md.receive(all, 200)) {}
    ASSERT_EQ(h.md.gaps(), 0u);
    ASSERT_EQ(h.md.nextSeq() - 1, h.gw->stats().md_messages);
}

TEST(gateway_journal_recovery_after_crash_cancels_orphaned_orders) {
    const fs::path dir = fs::temp_directory_path() / "lob_gateway_journal_test";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string journal  = (dir / "gw.journal").string();
    const std::string crashed  = (dir / "crashed.journal").string();

    GatewayConfig cfg;
    cfg.journal_path = journal;
    {
        Harness h(cfg);
        auto    a = h.connect();
        auto    b = h.connect();
        a.send(limit(1, Side::SELL, 10000, 50));
        expect<Accepted>(a);
        a.send(limit(2, Side::SELL, 10100, 50));
        expect<Accepted>(a);
        b.send(limit(1, Side::BUY, 10000, 20));
        expect<Accepted>(b);
        expect<Executed>(b);
        b.send(limit(2, Side::BUY, 9900, 5));
        expect<Accepted>(b);
        // Each record was handed to the OS as it was written: a copy taken
        // now is what a crash would leave behind.
        fs::copy_file(journal, crashed);
    }   // clean shutdown (cancels everything) — irrelevant to the crashed copy

    GatewayConfig restart;
    restart.journal_path = crashed;
    Harness h(restart);
    auto    c = h.connect();
    c.send(market(1, Side::BUY, 10));   // the recovered asks were cancelled
    const auto acc = expect<Accepted>(c);
    ASSERT_EQ(acc.order_id, 5u);        // ids continue past the journal (it used 1-4)
    ASSERT_EQ(expect<Cancelled>(c).qty, 10u);
    h.stop();
    ASSERT_EQ(h.gw->stats().recovered_events, 4u);
    ASSERT_EQ(h.gw->stats().recovered_cancels, 3u);   // 30 left of #1, all of #2, b's bid
    fs::remove_all(dir);
}

// ─── Authentication and admin ─────────────────────────────────────────────────

namespace {

// Two traders of one firm (participant 101) and an admin.
struct UsersFile {
    fs::path path = fs::temp_directory_path() / "lob_gateway_users.csv";
    UsersFile() {
        std::ofstream out(path);
        out << "# username,token_sha256,participant_id,role\n"
            << "alice," << Sha256::toHex(Sha256::hash("alice-token")) << ",101,trader\n"
            << "bob," << Sha256::toHex(Sha256::hash("bob-token")) << ",101,trader\n"
            << "ops," << Sha256::toHex(Sha256::hash("ops-token")) << ",1,admin\n";
    }
    ~UsersFile() {
        std::error_code ec;
        fs::remove(path, ec);
    }
};

GatewayConfig withUsers(const UsersFile& f, int logon_timeout_ms = 5000) {
    GatewayConfig cfg;
    cfg.users_path       = f.path.string();
    cfg.logon_timeout_ms = logon_timeout_ms;
    return cfg;
}

LogonAck logon(OrderEntryClient& c, std::string_view user, std::string_view token) {
    c.send(Logon::credentials(user, token));
    return expect<LogonAck>(c);
}

LogonRejectReason refused(OrderEntryClient& c) {
    const auto r = expect<LogonRejected>(c).reason;
    if (!c.waitClosed(kTimeoutMs)) throw std::runtime_error("session was not dropped");
    return r;
}

}  // namespace

TEST(gateway_auth_requires_logon_before_anything_else) {
    UsersFile users;
    Harness   h(withUsers(users));
    auto      c = h.connect();
    c.send(limit(1, Side::BUY, 10000, 10));
    ASSERT_TRUE(refused(c) == LogonRejectReason::NOT_LOGGED_IN);
    auto d = h.connect();
    d.send(Cancel{1});
    ASSERT_TRUE(refused(d) == LogonRejectReason::NOT_LOGGED_IN);
    h.stop();
    ASSERT_EQ(h.gw->engine().bookCount(), 0u);   // nothing reached the engine
    ASSERT_EQ(h.gw->stats().logon_rejects, 2u);
    ASSERT_EQ(h.gw->stats().sessions_closed, 2u);
}

TEST(gateway_auth_rejects_bad_credentials_and_drops_the_session) {
    UsersFile users;
    Harness   h(withUsers(users));
    const std::pair<const char*, const char*> attempts[] = {
        {"alice", "wrong-token"}, {"alice", "bob-token"}, {"mallory", "alice-token"}, {"alice", ""}, {"", ""}};
    for (const auto& [user, token] : attempts) {
        auto c = h.connect();
        c.send(Logon::credentials(user, token));
        ASSERT_TRUE(refused(c) == LogonRejectReason::BAD_CREDENTIALS);
    }
    h.stop();
    ASSERT_EQ(h.gw->stats().logon_rejects, 5u);
    ASSERT_EQ(h.gw->stats().logons, 0u);
}

TEST(gateway_auth_takes_the_participant_id_from_the_users_file) {
    UsersFile users;
    Harness   h(withUsers(users));
    auto      alice = h.connect();
    Logon     claim = Logon::credentials("alice", "alice-token");
    claim.owner     = 1;   // tries to pass as the admin's participant: ignored
    alice.send(claim);
    ASSERT_EQ(expect<LogonAck>(alice).owner, 101u);
    // bob is in the same firm, so self-trade prevention spans both sessions.
    auto bob = h.connect();
    ASSERT_EQ(logon(bob, "bob", "bob-token").owner, 101u);
    alice.send(limit(1, Side::SELL, 10000, 10));
    expect<Accepted>(alice);
    NewOrder b = limit(1, Side::BUY, 10000, 10);
    b.stp      = StpMode::CANCEL_RESTING;
    bob.send(b);
    expect<Accepted>(bob);
    ASSERT_TRUE(expect<Cancelled>(alice).reason == CancelReason::SELF_TRADE);
    ASSERT_TRUE(quiet(bob));   // no trade: bob's order rests
}

TEST(gateway_auth_refuses_a_second_logon) {
    UsersFile users;
    Harness   h(withUsers(users));
    auto      c = h.connect();
    logon(c, "alice", "alice-token");
    c.send(Logon::credentials("ops", "ops-token"));   // cannot switch user (or role)
    ASSERT_TRUE(refused(c) == LogonRejectReason::ALREADY_LOGGED_IN);
}

TEST(gateway_auth_drops_sessions_that_never_log_on) {
    UsersFile users;
    Harness   h(withUsers(users, 200));
    auto      idle = h.connect();
    auto      busy = h.connect();
    logon(busy, "alice", "alice-token");
    ASSERT_TRUE(refused(idle) == LogonRejectReason::TIMEOUT);
    busy.send(limit(1, Side::BUY, 9900, 1));   // the logged-on session is unaffected
    expect<Accepted>(busy);
}

TEST(gateway_admin_halts_and_resumes_a_symbol) {
    UsersFile users;
    Harness   h(withUsers(users));
    auto      trader = h.connect();
    auto      admin  = h.connect();
    logon(trader, "alice", "alice-token");
    logon(admin, "ops", "ops-token");
    trader.send(limit(1, Side::BUY, 9900, 10));
    expect<Accepted>(trader);

    trader.send(Admin{Symbol("AAPL"), AdminAction::HALT});
    const auto no = expect<AdminAck>(trader);
    ASSERT_TRUE(no.reason == RejectReason::NOT_AUTHORIZED);
    ASSERT_TRUE(no.status == TradingStatus::TRADING);

    admin.send(Admin{Symbol("AAPL"), AdminAction::HALT});
    const auto yes = expect<AdminAck>(admin);
    ASSERT_TRUE(yes.reason == RejectReason::NONE);
    ASSERT_TRUE(yes.status == TradingStatus::HALTED);
    const auto st = h.nextMd<MdStatus>();
    ASSERT_TRUE(st.status == TradingStatus::HALTED);
    ASSERT_TRUE(st.reason == HaltReason::ADMIN);
    ASSERT_EQ(st.symbol, Symbol("AAPL"));

    trader.send(limit(2, Side::SELL, 9900, 5));
    ASSERT_TRUE(expect<Rejected>(trader).reason == RejectReason::MARKET_HALTED);
    trader.send(Cancel{1});
    ASSERT_EQ(expect<Cancelled>(trader).qty, 10u);

    admin.send(Admin{Symbol("AAPL"), AdminAction::RESUME});
    ASSERT_TRUE(expect<AdminAck>(admin).status == TradingStatus::TRADING);
    ASSERT_TRUE(h.nextMd<MdStatus>().status == TradingStatus::TRADING);
    trader.send(limit(3, Side::SELL, 9900, 5));
    expect<Accepted>(trader);
    h.stop();
    ASSERT_EQ(h.gw->stats().admin_requests, 3u);
    ASSERT_EQ(h.gw->stats().status_changes, 2u);
}

TEST(gateway_admin_needs_an_authenticated_admin) {
    Harness h;   // no users file: development mode, nobody is an admin
    auto    c = h.connect(7);
    c.send(Admin{Symbol("AAPL"), AdminAction::HALT});
    ASSERT_TRUE(expect<AdminAck>(c).reason == RejectReason::NOT_AUTHORIZED);
    c.send(limit(1, Side::BUY, 9900, 1));
    expect<Accepted>(c);
}

TEST(gateway_admin_halt_is_journaled_and_survives_a_restart) {
    UsersFile      users;
    const fs::path dir = fs::temp_directory_path() / "lob_gateway_admin_journal";
    fs::remove_all(dir);
    fs::create_directories(dir);
    GatewayConfig cfg = withUsers(users);
    cfg.journal_path  = (dir / "gw.journal").string();
    {
        Harness h(cfg);
        auto    admin = h.connect();
        logon(admin, "ops", "ops-token");
        admin.send(Admin{Symbol("AAPL"), AdminAction::HALT});
        ASSERT_TRUE(expect<AdminAck>(admin).status == TradingStatus::HALTED);
    }
    Harness h(cfg);
    ASSERT_TRUE(h.gw->engine().getBook(Symbol("AAPL"))->halted());
    auto trader = h.connect();
    logon(trader, "alice", "alice-token");
    trader.send(limit(1, Side::BUY, 9900, 1));
    ASSERT_TRUE(expect<Rejected>(trader).reason == RejectReason::MARKET_HALTED);
    h.stop();
    fs::remove_all(dir);
}

// ─── Rate limiting ────────────────────────────────────────────────────────────

namespace {

GatewayConfig rateLimited(std::uint32_t per_sec, std::uint32_t burst, std::uint32_t drop_after) {
    GatewayConfig cfg;
    cfg.max_msgs_per_sec = per_sec;
    cfg.msg_burst        = burst;
    cfg.rate_drop_after  = drop_after;
    return cfg;
}

// Several messages in one write, so the gateway sees them in one pass.
class Batch {
public:
    template <class M>
    Batch& add(const M& m) {
        unsigned char buf[kMaxMessageSize];
        bytes_.insert(bytes_.end(), buf, buf + encode(m, buf));
        return *this;
    }
    void sendTo(OrderEntryClient& c) const { c.sendRaw(bytes_.data(), bytes_.size()); }

private:
    std::vector<unsigned char> bytes_;
};

}  // namespace

TEST(gateway_rate_limit_rejects_requests_over_the_limit_but_never_cancels) {
    Harness h(rateLimited(2, 4, 1000));   // 2/s, bursts of 4
    auto    c = h.connect();
    Batch   b;
    for (std::uint64_t id = 1; id <= 6; ++id) b.add(limit(id, Side::BUY, 9900, 1));
    b.add(Cancel{1}).add(Replace{2, 20, 9800, 1});
    b.sendTo(c);
    for (int i = 0; i < 4; ++i) expect<Accepted>(c);
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::RATE_LIMITED);
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::RATE_LIMITED);
    ASSERT_EQ(expect<Cancelled>(c).cl_ord_id, 1u);   // the cancel still goes through
    ASSERT_TRUE(expect<CancelRejected>(c).reason == RejectReason::RATE_LIMITED);
    // The bucket refills at 2 per second.
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    c.send(limit(7, Side::BUY, 9900, 1));
    expect<Accepted>(c);
    h.stop();
    ASSERT_EQ(h.gw->stats().rate_limited, 4u);   // two orders, the cancel, the replace
    ASSERT_EQ(h.gw->stats().rate_limit_drops, 0u);
}

TEST(gateway_rate_limit_drops_a_session_that_keeps_sending) {
    Harness h(rateLimited(1, 1, 3));
    auto    c = h.connect();
    c.send(limit(1, Side::SELL, 10100, 5));   // takes the only token, and rests
    expect<Accepted>(c);
    Batch b;
    for (std::uint64_t id = 2; id <= 6; ++id) b.add(limit(id, Side::SELL, 10100, 5));
    b.sendTo(c);
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::RATE_LIMITED);
    ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::RATE_LIMITED);
    ASSERT_TRUE(c.waitClosed(kTimeoutMs));   // the third in a row drops the session
    h.stop();
    ASSERT_EQ(h.gw->stats().rate_limited, 3u);
    ASSERT_EQ(h.gw->stats().rate_limit_drops, 1u);
    for (const BookState& book : h.gw->engine().exportState())
        ASSERT_TRUE(book.orders.empty());   // cancel-on-disconnect pulled the resting order
}

TEST(gateway_rate_limit_is_per_session) {
    Harness h(rateLimited(1, 2, 1000));
    auto    a = h.connect();
    auto    b = h.connect();
    Batch   burst;
    for (std::uint64_t id = 1; id <= 3; ++id) burst.add(limit(id, Side::BUY, 9900, 1));
    burst.sendTo(a);
    expect<Accepted>(a);
    expect<Accepted>(a);
    ASSERT_TRUE(expect<Rejected>(a).reason == RejectReason::RATE_LIMITED);
    b.send(limit(1, Side::BUY, 9900, 1));   // another session has its own bucket
    expect<Accepted>(b);
}

TEST(gateway_rate_limit_drop_counts_only_consecutive_over_limit_requests) {
    Harness h(rateLimited(5, 1, 2));   // dropped after 2 over-limit requests in a row
    auto    c = h.connect();
    for (std::uint64_t id = 1; id <= 6; id += 2) {
        Batch b;
        b.add(limit(id, Side::BUY, 9900, 1)).add(limit(id + 1, Side::BUY, 9900, 1));
        b.sendTo(c);
        expect<Accepted>(c);
        ASSERT_TRUE(expect<Rejected>(c).reason == RejectReason::RATE_LIMITED);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));   // > one token
    }
    c.send(limit(7, Side::BUY, 9900, 1));   // three over-limit requests, never two in a row
    expect<Accepted>(c);
    h.stop();
    ASSERT_EQ(h.gw->stats().rate_limit_drops, 0u);
}

// ─── Pre-trade risk ───────────────────────────────────────────────────────────

TEST(gateway_risk_limits_come_from_the_users_file_and_span_sessions) {
    UsersFile users;
    {
        std::ofstream out(users.path, std::ios::app);
        out << "risky," << Sha256::toHex(Sha256::hash("risky-token"))
            << ",202,trader,max_qty=100,max_notional=10000.00,max_open=2\n";
    }
    GatewayConfig cfg = withUsers(users);
    cfg.risk_limits.max_order_qty = 5;   // the default, overridden for this user
    Harness h(cfg);
    auto    a = h.connect();
    auto    b = h.connect();
    logon(a, "risky", "risky-token");
    logon(b, "risky", "risky-token");

    a.send(limit(1, Side::BUY, 9000, 101));
    ASSERT_TRUE(expect<Rejected>(a).reason == RejectReason::RISK_QTY_LIMIT);
    a.send(limit(2, Side::BUY, 10001, 100));   // 10,000.01 > 10,000.00
    ASSERT_TRUE(expect<Rejected>(a).reason == RejectReason::RISK_NOTIONAL_LIMIT);
    a.send(limit(3, Side::BUY, 10000, 100));   // exactly at the limit
    expect<Accepted>(a);
    b.send(limit(1, Side::BUY, 9000, 10));
    expect<Accepted>(b);
    b.send(limit(2, Side::BUY, 9000, 10));     // a third resting order across the two sessions
    ASSERT_TRUE(expect<Rejected>(b).reason == RejectReason::RISK_OPEN_ORDERS_LIMIT);
    b.send(limit(3, Side::BUY, 9000, 10, TimeInForce::IOC));   // cannot rest: allowed
    expect<Accepted>(b);
    ASSERT_EQ(expect<Cancelled>(b).qty, 10u);
    a.send(Replace{3, 4, 10000, 101});         // limits apply to the new terms
    ASSERT_TRUE(expect<CancelRejected>(a).reason == RejectReason::RISK_QTY_LIMIT);
    a.send(Cancel{3});
    expect<Cancelled>(a);
    b.send(limit(4, Side::BUY, 9000, 10));     // a slot is free again
    expect<Accepted>(b);

    auto alice = h.connect();                  // no limits of her own: the defaults
    logon(alice, "alice", "alice-token");
    alice.send(limit(1, Side::BUY, 9000, 6));
    ASSERT_TRUE(expect<Rejected>(alice).reason == RejectReason::RISK_QTY_LIMIT);
    h.stop();
    ASSERT_EQ(h.gw->stats().risk_rejects, 5u);
}

TEST(gateway_risk_values_market_orders_at_the_worst_price_they_can_reach) {
    GatewayConfig cfg;
    cfg.risk_limits.max_notional = 100000;   // 1,000.00
    Harness h(cfg);
    auto    maker = h.connect();
    auto    taker = h.connect();
    maker.send(limit(1, Side::SELL, 10000, 5));   // 100.00 x 5
    expect<Accepted>(maker);
    maker.send(limit(2, Side::SELL, 12000, 5));   // 120.00 x 5
    expect<Accepted>(maker);
    maker.send(limit(3, Side::BUY, 9000, 5));     //  90.00 x 5
    expect<Accepted>(maker);
    // Buying 9 reaches 120.00: 9 x 120.00 = 1,080.00 is over the limit even
    // though the fills would cost 1,000.00.
    taker.send(market(1, Side::BUY, 9));
    ASSERT_TRUE(expect<Rejected>(taker).reason == RejectReason::RISK_NOTIONAL_LIMIT);
    taker.send(market(2, Side::BUY, 8));          // 8 x 120.00 = 960.00
    expect<Accepted>(taker);
    ASSERT_EQ(expect<Executed>(taker).qty, 5u);
    ASSERT_EQ(expect<Executed>(taker).qty, 3u);
    // Sells fill at or below the best bid: 12 x 90.00 = 1,080.00.
    taker.send(market(3, Side::SELL, 12));
    ASSERT_TRUE(expect<Rejected>(taker).reason == RejectReason::RISK_NOTIONAL_LIMIT);
    taker.send(market(4, Side::SELL, 11));        // 990.00: 5 fill, the rest is cancelled
    expect<Accepted>(taker);
    ASSERT_EQ(expect<Executed>(taker).qty, 5u);
    ASSERT_EQ(expect<Cancelled>(taker).qty, 6u);
}

TEST(gateway_risk_open_order_count_follows_fills_and_replaces) {
    GatewayConfig cfg;
    cfg.risk_limits.max_open_orders = 1;   // per session without a users file
    Harness h(cfg);
    auto    maker = h.connect();
    auto    taker = h.connect();
    maker.send(limit(1, Side::SELL, 10000, 5));
    expect<Accepted>(maker);
    maker.send(limit(2, Side::SELL, 10100, 5));
    ASSERT_TRUE(expect<Rejected>(maker).reason == RejectReason::RISK_OPEN_ORDERS_LIMIT);
    taker.send(limit(1, Side::BUY, 10000, 5));     // fills the resting order
    expect<Accepted>(taker);
    expect<Executed>(taker);
    ASSERT_EQ(expect<Executed>(maker).leaves_qty, 0u);
    maker.send(limit(3, Side::SELL, 10100, 5));    // the filled order freed its slot
    expect<Accepted>(maker);
    maker.send(Replace{3, 4, 10200, 5});           // a replace keeps the count
    expect<Replaced>(maker);
    maker.send(limit(5, Side::SELL, 10300, 5));
    ASSERT_TRUE(expect<Rejected>(maker).reason == RejectReason::RISK_OPEN_ORDERS_LIMIT);
}

TEST(gateway_risk_disconnect_frees_the_users_open_order_slots) {
    UsersFile users;
    {
        std::ofstream out(users.path, std::ios::app);
        out << "desk," << Sha256::toHex(Sha256::hash("desk-token")) << ",303,trader,max_open=2\n";
    }
    Harness h(withUsers(users));
    auto    b = h.connect();
    logon(b, "desk", "desk-token");
    {
        auto a = h.connect();
        logon(a, "desk", "desk-token");
        a.send(limit(1, Side::BUY, 9000, 1));
        expect<Accepted>(a);
        a.send(limit(2, Side::BUY, 9000, 1));
        expect<Accepted>(a);
        b.send(limit(1, Side::BUY, 9000, 1));
        ASSERT_TRUE(expect<Rejected>(b).reason == RejectReason::RISK_OPEN_ORDERS_LIMIT);
    }   // a disconnects: its orders are cancelled
    for (int i = 0; i < 300 && h.gw->sessionCount() > 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    b.send(limit(2, Side::BUY, 9000, 1));
    expect<Accepted>(b);
    b.send(limit(3, Side::BUY, 9000, 1));
    expect<Accepted>(b);
}

// ─── Malformed input ──────────────────────────────────────────────────────────

TEST(gateway_survives_random_malformed_streams) {
    Harness         h;
    std::mt19937_64 rng(77);
    for (int i = 0; i < 60; ++i) {
        auto       c     = h.connect();
        const auto bytes = fuzz::randomStream(rng, true, 50);   // valid messages, half corrupted
        try {
            c.sendRaw(bytes.data(), bytes.size());
        } catch (const std::runtime_error&) {
            // the gateway may already have dropped the session
        }
    }   // each client disconnects here
    for (int i = 0; i < 300 && h.gw->sessionCount() > 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_EQ(h.gw->sessionCount(), 0u);

    auto a = h.connect();   // a well-behaved session is unaffected
    auto b = h.connect();
    a.send(limit(1, Side::SELL, 10000, 5));
    expect<Accepted>(a);
    b.send(limit(1, Side::BUY, 10000, 5));
    expect<Accepted>(b);
    ASSERT_EQ(expect<Executed>(b).qty, 5u);
    h.stop();
    ASSERT_GT(h.gw->stats().protocol_errors, 0u);
    for (const BookState& book : h.gw->engine().exportState()) {
        ASSERT_TRUE(book.orders.empty());   // the fuzz sessions' orders were cancelled on disconnect
        ASSERT_VALID(*h.gw->engine().getBook(book.symbol));
    }
}
