// lob_gateway — order-entry gateway + UDP market data publisher.
//
//   lob_gateway [--bind ADDR] [--port N] [--md HOST:PORT] [--md-ttl N]
//               [--journal PATH] [--instruments PATH] [--users PATH]
//               [--logon-timeout MS] [--rate N] [--burst N]
//               [--rate-drop-after N] [--max-order-qty N] [--max-notional P]
//               [--max-open-orders N] [--busy-poll]
//   lob_gateway --hash-token < token.txt
//
//   --md 239.1.1.1:30001   publish market data to a multicast group
//   --md 127.0.0.1:30001   ... or to a unicast address (or host name, resolved
//                          once at start-up)
//   --journal PATH         write-ahead journal; replayed (and resting orders
//                          cancelled) at start-up
//   --instruments PATH     reference data (tick/lot size, ...); only listed
//                          symbols trade
//   --users PATH           users file (see include/lob/net/Auth.h); sessions
//                          must log on, and owner ids and roles come from it
//   --logon-timeout MS     with --users: drop sessions not logged on by then
//                          (default 5000)
//   --rate N               per-session limit of N requests per second
//                          (cancels are never refused, but count)
//   --burst N              requests allowed in a burst (default: N of --rate)
//   --rate-drop-after N    drop a session after N over-limit requests in a
//                          row (default 100, 0 = never)
//   --max-order-qty N      pre-trade risk defaults for every user (users file
//   --max-notional P       entries may override them): largest order, largest
//   --max-open-orders N    price × quantity (e.g. 250000.00), most resting
//                          orders per user (per session without --users)
//   --hash-token           read a token from stdin and print the SHA-256 the
//                          users file expects (stdin keeps it out of shell
//                          history and the process list)
//
// Stops cleanly on SIGINT/SIGTERM.

#include "lob/MessageParser.h"
#include "lob/Sha256.h"
#include "lob/net/Gateway.h"
#include "lob/net/Protocol.h"

#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>

namespace {

std::atomic<bool> g_stop{false};

extern "C" void onSignal(int) { g_stop = true; }

// Parses all of `s` as a decimal integer in [lo, hi].
template <class T>
bool parseInt(const char* s, T& out, T lo = std::numeric_limits<T>::min(), T hi = std::numeric_limits<T>::max()) {
    const char* end = s + std::strlen(s);
    T           v{};
    const auto [ptr, ec] = std::from_chars(s, end, v);
    if (ec != std::errc() || ptr != end || ptr == s || v < lo || v > hi) return false;
    out = v;
    return true;
}

bool parseArgs(int argc, char** argv, lob::net::GatewayConfig& c) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--busy-poll") {
            c.busy_poll = true;
            continue;
        }
        if (i + 1 >= argc) return false;   // every other option takes a value
        const char* v  = argv[++i];
        bool        ok = true;
        if (a == "--bind") {
            c.bind_address = v;
        } else if (a == "--port") {
            ok = parseInt(v, c.port);
        } else if (a == "--md") {
            const std::string_view s     = v;
            const auto             colon = s.rfind(':');
            ok = colon != std::string_view::npos && colon != 0 &&
                 parseInt(v + colon + 1, c.md_port, std::uint16_t{1});
            if (ok) c.md_address = std::string(s.substr(0, colon));
        } else if (a == "--md-ttl") {
            ok = parseInt(v, c.md_ttl, 0, 255);
        } else if (a == "--journal") {
            c.journal_path = v;
        } else if (a == "--instruments") {
            c.instruments_path = v;
        } else if (a == "--users") {
            c.users_path = v;
        } else if (a == "--logon-timeout") {
            ok = parseInt(v, c.logon_timeout_ms, 0);
        } else if (a == "--rate") {
            ok = parseInt(v, c.max_msgs_per_sec);
        } else if (a == "--burst") {
            ok = parseInt(v, c.msg_burst);
        } else if (a == "--rate-drop-after") {
            ok = parseInt(v, c.rate_drop_after);
        } else if (a == "--max-order-qty") {
            ok = parseInt(v, c.risk_limits.max_order_qty);
        } else if (a == "--max-notional") {
            const auto p = lob::MessageParser::parsePrice(v);
            ok           = p.has_value();
            if (ok) c.risk_limits.max_notional = *p;
        } else if (a == "--max-open-orders") {
            ok = parseInt(v, c.risk_limits.max_open_orders);
        } else {
            return false;
        }
        if (!ok) return false;
    }
    return true;
}

// Reads one token line from stdin and prints its SHA-256 for the users file.
int hashToken() {
    std::string token;
    std::getline(std::cin, token);
    while (!token.empty() && (token.back() == '\r' || token.back() == '\n')) token.pop_back();
    lob::net::FixedText<32> checked;
    if (token.empty() || !lob::net::FixedText<32>::tryParse(token, checked)) {
        std::fprintf(stderr, "lob_gateway: a token is 1-32 printable ASCII characters without spaces\n");
        return 1;
    }
    std::printf("%s\n", lob::Sha256::toHex(lob::Sha256::hash(token)).c_str());
    return 0;
}

int run(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--hash-token") return hashToken();
    lob::net::GatewayConfig cfg;
    cfg.port = 9000;
    if (!parseArgs(argc, argv, cfg)) {
        std::fprintf(stderr,
                     "usage: %s [--bind ADDR] [--port N] [--md HOST:PORT] [--md-ttl N]"
                     " [--journal PATH] [--instruments PATH] [--users PATH] [--logon-timeout MS]"
                     " [--rate N] [--burst N] [--rate-drop-after N] [--max-order-qty N]"
                     " [--max-notional P] [--max-open-orders N] [--busy-poll]\n       %s --hash-token < token.txt\n",
                     argv[0], argv[0]);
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
        if (!cfg.users_path.empty()) std::printf(", logon required (users %s)", cfg.users_path.c_str());
        if (cfg.max_msgs_per_sec != 0) std::printf(", %u requests/s per session", cfg.max_msgs_per_sec);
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

}  // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "lob_gateway: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "lob_gateway: unknown error\n");
    }
    return 1;
}
