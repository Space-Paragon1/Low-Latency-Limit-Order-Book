// lob_gateway_bench — wire-to-wire latency and throughput of the gateway over
// loopback TCP.
//
//   lob_gateway_bench [--orders N] [--busy-poll] [--host H --port P]
//
// Without --port an in-process gateway is started on its own thread (so
// client and server share the machine but not a thread).  Two phases:
//
//   round trip   ping-pong: send NewOrder (post-only, away from the market),
//                wait for Accepted; send Cancel, wait for Cancelled.  The
//                client timestamps send → receive, so this is the full path
//                through both kernels' TCP stacks, the gateway's poll loop,
//                decode, journal-less matching, encode and send.
//   pipelined    N orders sent back to back, then all N acks read: sustained
//                order-entry throughput of one session.

#include "lob/Clock.h"
#include "lob/LatencyHistogram.h"
#include "lob/net/Client.h"
#include "lob/net/Gateway.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

using namespace lob;
using namespace lob::net;

namespace {

struct Options {
    int           orders    = 20'000;
    bool          busy_poll = false;
    std::string   host      = "127.0.0.1";
    std::uint16_t port      = 0;
};

template <class M>
M expect(OrderEntryClient& c) {
    Report r;
    if (!c.receive(r, 5000)) throw std::runtime_error("timed out");
    if (const auto* m = std::get_if<M>(&r)) return *m;
    throw std::runtime_error("unexpected report");
}

void row(const char* name, const LatencyHistogram& h) {
    std::printf("  %-10s %8llu %8.0f %7llu %7llu %7llu %8llu %9llu\n", name,
                static_cast<unsigned long long>(h.count()), h.mean(),
                static_cast<unsigned long long>(h.percentile(50)),
                static_cast<unsigned long long>(h.percentile(90)),
                static_cast<unsigned long long>(h.percentile(99)),
                static_cast<unsigned long long>(h.percentile(99.9)),
                static_cast<unsigned long long>(h.max()));
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--busy-poll") o.busy_poll = true;
        else if (a == "--orders" && (v = next())) o.orders = std::atoi(v);
        else if (a == "--host" && (v = next())) o.host = v;
        else if (a == "--port" && (v = next())) o.port = static_cast<std::uint16_t>(std::atoi(v));
        else {
            std::fprintf(stderr, "usage: %s [--orders N] [--busy-poll] [--host H --port P]\n", argv[0]);
            return 1;
        }
    }
    if (o.orders <= 0) return 1;

    std::unique_ptr<Gateway> gw;
    std::atomic<bool>        stop{false};
    std::thread              server;
    if (o.port == 0) {
        GatewayConfig cfg;
        cfg.busy_poll = o.busy_poll;
        gw            = std::make_unique<Gateway>(cfg);
        o.port        = gw->port();
        server        = std::thread([&] { gw->run(stop); });
    }

    const TickClock& tc = TickClock::get();
    try {
        OrderEntryClient c(o.host, o.port);
        std::printf("Gateway benchmark: %s:%u, %d orders, gateway %s\n", o.host.c_str(), o.port, o.orders,
                    gw ? (o.busy_poll ? "in-process, busy-poll" : "in-process, poll()") : "external");

        // ── Round trip ──────────────────────────────────────────────────────
        LatencyHistogram enter, cancel;
        NewOrder         m;
        m.symbol   = Symbol("BENCH");
        m.side     = Side::BUY;
        m.ord_type = OrdType::LIMIT;
        m.tif      = TimeInForce::POST_ONLY;
        m.price    = 100;
        m.qty      = 10;
        const int warmup = std::min(1000, o.orders / 10);
        for (int i = 0; i < o.orders + warmup; ++i) {
            m.cl_ord_id = static_cast<std::uint64_t>(i + 1);
            std::uint64_t t0 = clock::ticks();
            c.send(m);
            expect<Accepted>(c);
            std::uint64_t t1 = clock::ticks();
            c.send(Cancel{m.cl_ord_id});
            expect<Cancelled>(c);
            const std::uint64_t t2 = clock::ticks();
            if (i >= warmup) {
                enter.record(static_cast<std::uint64_t>(tc.toNs(t1 - t0)));
                cancel.record(static_cast<std::uint64_t>(tc.toNs(t2 - t1)));
            }
        }
        std::printf("\nRound trip (client send → report received), ns\n");
        std::printf("  %-10s %8s %8s %7s %7s %7s %8s %9s\n", "request", "count", "mean", "p50", "p90",
                    "p99", "p99.9", "max");
        row("new order", enter);
        row("cancel", cancel);

        // ── Pipelined ───────────────────────────────────────────────────────
        const std::uint64_t base = static_cast<std::uint64_t>(o.orders + warmup) + 1;
        const std::uint64_t t0   = clock::ticks();
        for (int i = 0; i < o.orders; ++i) {
            m.cl_ord_id = base + static_cast<std::uint64_t>(i);
            m.price     = 100 + i % 100;
            c.send(m);
        }
        for (int i = 0; i < o.orders; ++i) expect<Accepted>(c);
        const double ns = tc.toNs(clock::ticks() - t0);
        std::printf("\nPipelined: %d orders in %.1f ms → %.0f k orders/s on one session\n", o.orders,
                    ns / 1e6, o.orders / ns * 1e6);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "lob_gateway_bench: %s\n", e.what());
        stop = true;
        if (server.joinable()) server.join();
        return 1;
    }
    stop = true;
    if (server.joinable()) server.join();
    return 0;
}
