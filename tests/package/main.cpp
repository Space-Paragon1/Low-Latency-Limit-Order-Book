// Uses the installed lob package: matches two orders and, where lob::net is
// available, starts and stops a gateway on an ephemeral port.

#include <lob/MatchingEngine.h>
#ifdef CONSUMER_HAS_NET
#include <lob/net/Gateway.h>
#endif

#include <cstdio>

int main() {
    lob::MatchingEngine engine;
    const lob::Symbol   sym("ACME");
    engine.processEvent(lob::OrderEvent::limit(1, sym, 1, lob::Side::SELL, 10'000, 5));
    const lob::MatchResult r = engine.processEvent(lob::OrderEvent::limit(2, sym, 2, lob::Side::BUY, 10'000, 3));
    if (r.trades.size() != 1 || r.trades[0].qty != 3) {
        std::fprintf(stderr, "consumer: expected one trade of 3\n");
        return 1;
    }
    std::printf("consumer: traded %llu @ %lld\n", static_cast<unsigned long long>(r.trades[0].qty),
                static_cast<long long>(r.trades[0].price));
#ifdef CONSUMER_HAS_NET
    lob::net::GatewayConfig cfg;   // port 0: ephemeral; market data off
    lob::net::Gateway       gw(cfg);
    if (gw.port() == 0) {
        std::fprintf(stderr, "consumer: gateway did not bind\n");
        return 1;
    }
    std::printf("consumer: gateway bound to port %u\n", static_cast<unsigned>(gw.port()));
#endif
    return 0;
}
