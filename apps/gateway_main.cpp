// lob_gateway — order-entry gateway + UDP market data publisher.
//
//   lob_gateway [--bind ADDR] [--port N] [--md HOST:PORT] [--md-ttl N]
//               [--journal PATH] [--instruments PATH] [--busy-poll]
//
//   --md 239.1.1.1:30001   publish market data to a multicast group
//   --md 127.0.0.1:30001   ... or to a unicast address
//   --journal PATH         write-ahead journal; replayed (and resting orders
//                          cancelled) at start-up
//   --instruments PATH     reference data (tick/lot size, ...); only listed
//                          symbols trade
//
// Stops cleanly on SIGINT/SIGTERM.

#include "lob/net/Gateway.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

namespace {

std::atomic<bool> g_stop{false};

extern "C" void onSignal(int) { g_stop = true; }

bool parseArgs(int argc, char** argv, lob::net::GatewayConfig& c) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--busy-poll") { c.busy_poll = true; continue; }
        if (a == "--bind" && (v = next())) {
            c.bind_address = v;
        } else if (a == "--port" && (v = next())) {
            c.port = static_cast<std::uint16_t>(std::strtoul(v, nullptr, 10));
        } else if (a == "--md" && (v = next())) {
            const std::string s = v;
            const auto colon = s.rfind(':');
            if (colon == std::string::npos) return false;
            c.md_address = s.substr(0, colon);
            c.md_port    = static_cast<std::uint16_t>(std::strtoul(s.c_str() + colon + 1, nullptr, 10));
        } else if (a == "--md-ttl" && (v = next())) {
            c.md_ttl = std::atoi(v);
        } else if (a == "--journal" && (v = next())) {
            c.journal_path = v;
        } else if (a == "--instruments" && (v = next())) {
            c.instruments_path = v;
        } else {
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    lob::net::GatewayConfig cfg;
    cfg.port = 9000;
    if (!parseArgs(argc, argv, cfg)) {
        std::fprintf(stderr,
                     "usage: %s [--bind ADDR] [--port N] [--md HOST:PORT] [--md-ttl N]"
                     " [--journal PATH] [--instruments PATH] [--busy-poll]\n",
                     argv[0]);
        return 1;
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    try {
        lob::net::Gateway gw(cfg);
        const auto&       st = gw.stats();
        std::printf("lob_gateway listening on %s:%u", cfg.bind_address.c_str(), gw.port());
        if (cfg.md_port != 0) std::printf(", market data to %s:%u", cfg.md_address.c_str(), cfg.md_port);
        if (!cfg.journal_path.empty())
            std::printf(", journal %s (recovered %llu events, cancelled %llu orders)",
                        cfg.journal_path.c_str(), static_cast<unsigned long long>(st.recovered_events),
                        static_cast<unsigned long long>(st.recovered_cancels));
        std::printf("\n");
        std::fflush(stdout);
        gw.run(g_stop);
        std::printf("shutting down: %llu sessions, %llu messages in, %llu out, %llu trades, "
                    "%llu md packets\n",
                    static_cast<unsigned long long>(st.sessions_accepted),
                    static_cast<unsigned long long>(st.messages_in),
                    static_cast<unsigned long long>(st.messages_out),
                    static_cast<unsigned long long>(st.trades),
                    static_cast<unsigned long long>(st.md_packets));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "lob_gateway: %s\n", e.what());
        return 1;
    }
    return 0;
}
