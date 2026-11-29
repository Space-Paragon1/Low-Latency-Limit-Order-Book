// lob_bench — throughput and per-operation latency of the matching engine.
//
//   lob_bench [events]
//   lob_bench --events N --scenario realistic|deep --seed S --repeat R
//
// Scenarios
//   realistic  Random-walk mid price; passive orders cluster near the touch
//              (geometric distance), ~8% marketable limits, ~35% cancels of
//              live orders, qty-down and price-move replaces, market orders and
//              stops.  The book stays at a steady size, like a real session.
//   deep       The original v1 workload: non-crossing limits on 20 levels per
//              side, 20% cancels, 10% markets, 10% replaces.  The book grows to
//              hundreds of thousands of orders, which stresses cancel at depth.
//
// (Workloads: see workload.h.)  Throughput is measured without per-event
// timing (median of --repeat runs); latency is measured in a separate pass
// with two raw tick-counter reads per event (rdtsc / cntvct_el0, calibrated
// to ns), so it includes one read's overhead (printed below the table).

#include "lob/Clock.h"
#include "lob/MatchingEngine.h"
#include "lob/OrderBook.h"
#include "workload.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace lob;
using namespace lobbench;
using Clock = std::chrono::steady_clock;

namespace {

struct Options {
    std::size_t events   = 1'000'000;
    std::string scenario = "realistic";
    unsigned    seed     = 42;
    int         repeat   = 5;
};

// ─── Measurement ──────────────────────────────────────────────────────────────

std::uint64_t g_sink = 0;   // keeps callback work observable

MatchingEngine makeEngine(const Workload& w) {
    MatchingEngine engine(w.peak_orders + w.peak_orders / 4 + 1024);
    engine.setTradeHandler([](const Trade& t) { g_sink += t.qty; });
    engine.setTOBHandler([](const TOBUpdate& u) { g_sink += u.best_bid_qty; });
    engine.getOrCreateBook(kSym);   // allocate (and pre-fault) outside the timed region
    return engine;
}

double throughputRun(const Workload& w) {
    MatchingEngine engine = makeEngine(w);
    const auto t0 = Clock::now();
    for (const auto& ev : w.events) g_sink += engine.processEvent(ev).filled_qty;
    const auto t1 = Clock::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count();
}

enum Op { kLimit, kMarket, kCancel, kReplace, kStop, kOpCount };
constexpr std::array<const char*, kOpCount> kOpNames = {"limit", "market", "cancel", "replace", "stop"};

Op opOf(OrderType t) {
    switch (t) {
        case OrderType::LIMIT:       return kLimit;
        case OrderType::MARKET:      return kMarket;
        case OrderType::CANCEL:      return kCancel;
        case OrderType::REPLACE:     return kReplace;
        case OrderType::STOP_MARKET:
        case OrderType::STOP_LIMIT:  return kStop;
    }
    return kLimit;
}

std::array<std::vector<std::int64_t>, kOpCount> latencyRun(const Workload& w) {
    std::array<std::vector<std::int64_t>, kOpCount> lat;
    for (auto& v : lat) v.reserve(w.events.size() / 2);
    MatchingEngine engine = makeEngine(w);
    const double ns_per_tick = TickClock::get().nsPerTick();
    for (const auto& ev : w.events) {
        const std::uint64_t t0 = clock::ticks();
        g_sink += engine.processEvent(ev).filled_qty;
        const std::uint64_t t1 = clock::ticks();
        lat[opOf(ev.type)].push_back(
            static_cast<std::int64_t>(std::llround(static_cast<double>(t1 - t0) * ns_per_tick)));
    }
    return lat;
}

std::int64_t pctile(const std::vector<std::int64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    auto idx = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(sorted.size())));
    return sorted[std::min(sorted.size() - 1, idx == 0 ? 0 : idx - 1)];
}

void printRow(const char* name, std::vector<std::int64_t>& v) {
    if (v.empty()) return;
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (auto x : v) sum += static_cast<double>(x);
    std::printf("  %-8s %10zu %8.0f %7lld %7lld %7lld %8lld %9lld\n", name, v.size(),
                sum / static_cast<double>(v.size()), static_cast<long long>(pctile(v, 50)),
                static_cast<long long>(pctile(v, 90)), static_cast<long long>(pctile(v, 99)),
                static_cast<long long>(pctile(v, 99.9)), static_cast<long long>(v.back()));
}

const char* compilerName() {
#if defined(__clang__)
    return "clang " __clang_version__;
#elif defined(__GNUC__)
    return "gcc " __VERSION__;
#elif defined(_MSC_VER)
    static std::string s = "msvc " + std::to_string(_MSC_FULL_VER);
    return s.c_str();
#else
    return "unknown compiler";
#endif
}

bool parseArgs(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto value = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "--events" || a == "-n") {
            const char* v = value();
            if (!v) return false;
            o.events = std::strtoull(v, nullptr, 10);
        } else if (a == "--scenario") {
            const char* v = value();
            if (!v) return false;
            o.scenario = v;
        } else if (a == "--seed") {
            const char* v = value();
            if (!v) return false;
            o.seed = static_cast<unsigned>(std::strtoul(v, nullptr, 10));
        } else if (a == "--repeat") {
            const char* v = value();
            if (!v) return false;
            o.repeat = std::max(1, std::atoi(v));
        } else if (!a.empty() && a[0] != '-') {
            o.events = std::strtoull(argv[i], nullptr, 10);
        } else {
            return false;
        }
    }
    return o.events > 0 && (o.scenario == "realistic" || o.scenario == "deep");
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parseArgs(argc, argv, opt)) {
        std::cerr << "usage: " << argv[0]
                  << " [events] [--events N] [--scenario realistic|deep] [--seed S] [--repeat R]\n";
        return 1;
    }

    Generator gen(opt.seed);
    Workload  w = opt.scenario == "deep" ? gen.deep(opt.events) : gen.realistic(opt.events);

    std::array<std::size_t, kOpCount> mix{};
    for (const auto& ev : w.events) ++mix[opOf(ev.type)];

    std::printf("Matching engine benchmark\n");
    std::printf("  scenario   : %s (seed %u)\n", opt.scenario.c_str(), opt.seed);
    std::printf("  compiler   : %s\n", compilerName());
    std::printf("  events     : %zu  (", w.events.size());
    for (int i = 0; i < kOpCount; ++i)
        std::printf("%s%s %.1f%%", i ? ", " : "", kOpNames[static_cast<std::size_t>(i)],
                    100.0 * static_cast<double>(mix[static_cast<std::size_t>(i)]) /
                        static_cast<double>(w.events.size()));
    std::printf(")\n");
    std::printf("  trades     : %llu\n", static_cast<unsigned long long>(w.trades));
    std::printf("  book       : peak %zu orders; final %zu orders on %zu levels\n\n",
                w.peak_orders, w.final_orders, w.final_levels);

    throughputRun(w);   // warm-up: caches, branch predictors, allocator
    std::vector<double> runs;
    for (int i = 0; i < opt.repeat; ++i) runs.push_back(throughputRun(w));
    std::sort(runs.begin(), runs.end());
    const double median_ns = runs[runs.size() / 2];
    const double per_event = median_ns / static_cast<double>(w.events.size());
    std::printf("Throughput (median of %d): %.2f M events/s   (%.1f ns/event, best %.1f ns)\n\n",
                opt.repeat, 1e3 / per_event, per_event,
                runs.front() / static_cast<double>(w.events.size()));

    auto lat = latencyRun(w);
    std::vector<std::int64_t> all;
    for (const auto& v : lat) all.insert(all.end(), v.begin(), v.end());

    std::printf("Latency per event, ns\n");
    std::printf("  %-8s %10s %8s %7s %7s %7s %8s %9s\n", "op", "count", "mean", "p50", "p90",
                "p99", "p99.9", "max");
    for (int i = 0; i < kOpCount; ++i) printRow(kOpNames[static_cast<std::size_t>(i)], lat[static_cast<std::size_t>(i)]);
    printRow("all", all);

    const TickClock& tc = TickClock::get();
    std::printf("\n  clock: %s, %.3f ticks/ns, ~%.1f ns per read, %.1f ns resolution"
                " (latencies include one read)\n",
                clock::tickSource(), tc.ticksPerNs(), tc.overheadNs(), tc.resolutionNs());
    return g_sink == 42 ? 2 : 0;   // never true in practice; defeats dead-code elimination
}
