// lob_pipeline_bench — throughput and cross-thread latency of the threaded
// pipeline (producer → SPSC → engine threads → SPSC → publisher thread).
//
//   lob_pipeline_bench [--events N] [--rate EVENTS_PER_SEC] [--seed S]
//                      [--shards N] [--symbols K] [--scaling] [--repeat R]
//                      [--engine-cpu C] [--publisher-cpu C] [--yield]
//
// With --symbols K > 1 the workload is K independent "realistic" streams
// interleaved at random, and the symbols are spread evenly over the shards.
//
// --scaling: saturation throughput of the same K-symbol stream (default 16
// symbols) for 1, 2, 3, ... shards up to --shards (default: as many as fit
// beside the producer and publisher threads), best of R runs (default 3).
//
// Otherwise, two phases over the same deterministic workload:
//   saturation  the producer submits as fast as the pipeline accepts; reports
//               sustained throughput (latency here is mostly queueing).
//   paced       the producer submits at a fixed rate (default 1M events/s),
//               so latency reflects the pipeline, not a growing backlog.
//               Reported per stage: queue wait, engine service time, and
//               end-to-end (submit → ExecReport handed to the sink).
//
// Stages busy-spin by default; --yield switches to spin-then-yield (use on
// machines with fewer than 3 free cores).  Timestamps are raw tick-counter
// reads compared across cores (invariant TSC / ARM generic timer).

#include "lob/Clock.h"
#include "lob/LatencyHistogram.h"
#include "lob/Pipeline.h"
#include "lob/Threading.h"
#include "workload.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

using namespace lob;
using namespace lobbench;

namespace {

struct Options {
    std::size_t events        = 1'000'000;
    double      rate          = 1e6;
    unsigned    seed          = 42;
    std::size_t shards        = 0;   // 0 = default
    std::size_t symbols       = 0;   // 0 = default
    unsigned    repeat        = 3;
    int         engine_cpu    = -1;
    int         publisher_cpu = -1;
    bool        yield         = false;
    bool        scaling       = false;
};

bool parseArgs(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--yield") { o.yield = true; continue; }
        if (a == "--scaling") { o.scaling = true; continue; }
        if (a == "--events" && (v = next()))             o.events = std::strtoull(v, nullptr, 10);
        else if (a == "--rate" && (v = next()))          o.rate = std::strtod(v, nullptr);
        else if (a == "--seed" && (v = next()))          o.seed = static_cast<unsigned>(std::strtoul(v, nullptr, 10));
        else if (a == "--shards" && (v = next()))        o.shards = std::strtoull(v, nullptr, 10);
        else if (a == "--symbols" && (v = next()))       o.symbols = std::strtoull(v, nullptr, 10);
        else if (a == "--repeat" && (v = next()))        o.repeat = static_cast<unsigned>(std::strtoul(v, nullptr, 10));
        else if (a == "--engine-cpu" && (v = next()))    o.engine_cpu = std::atoi(v);
        else if (a == "--publisher-cpu" && (v = next())) o.publisher_cpu = std::atoi(v);
        else return false;
    }
    if (o.symbols == 0) o.symbols = o.scaling ? 16 : 1;
    if (o.shards == 0) o.shards = o.scaling ? static_cast<std::size_t>(std::max(1, hardwareThreads() - 2)) : 1;
    return o.events > 0 && o.rate > 0 && o.repeat > 0 && o.shards <= 256 && o.symbols <= 1000 &&
           o.events >= o.symbols;
}

std::uint64_t g_sink = 0;

PipelineConfig makeConfig(const Options& o, const Workload& w, std::size_t shards) {
    PipelineConfig cfg;
    cfg.shards                   = shards;
    cfg.expected_orders_per_book = w.peak_orders + w.peak_orders / 4 + 1024;
    cfg.engine_cpu               = o.engine_cpu;
    cfg.publisher_cpu            = o.publisher_cpu;
    cfg.wait = o.yield ? WaitPolicy::SPIN_THEN_YIELD : WaitPolicy::BUSY_SPIN;
    return cfg;
}

// Spreads the workload's symbols evenly over the shards.
void assignSymbols(Pipeline& p, std::size_t symbols) {
    if (symbols > 1)
        for (std::size_t i = 0; i < symbols; ++i) p.assignSymbol(multiSymbolName(i), i % p.shards());
}

// Saturation throughput in M events/s: submit as fast as the pipeline accepts.
double saturate(const Options& o, const Workload& w, std::size_t shards, Pipeline::Sink sink_fn,
                std::string* pinning = nullptr) {
    const TickClock& tc = TickClock::get();
    Pipeline         p(std::move(sink_fn), makeConfig(o, w, shards));
    assignSymbols(p, o.symbols);
    p.start();
    const std::uint64_t t0 = clock::ticks();
    for (const auto& ev : w.events) p.submit(ev);
    p.stop();
    const double ns = tc.toNs(clock::ticks() - t0);
    if (pinning != nullptr) {
        std::size_t pinned = 0;
        for (std::size_t i = 0; i < shards; ++i) pinned += p.enginePinned(i);
        *pinning = std::to_string(pinned) + "/" + std::to_string(shards) + " engine threads pinned, publisher " +
                   (p.publisherPinned() ? "pinned" : "not pinned");
    }
    return static_cast<double>(w.events.size()) / ns * 1e3;
}

void sink(const OutboundMsg& m) {
    // Stand-in for serialisation: touch the payload so it is not optimised away.
    if (const auto* t = std::get_if<Trade>(&m.body)) g_sink += t->qty;
    else if (const auto* u = std::get_if<TOBUpdate>(&m.body)) g_sink += u->best_bid_qty;
    else g_sink += std::get<ExecReport>(m.body).leaves_qty;
}

void printHeader() {
    std::printf("  %-12s %9s %8s %7s %7s %7s %8s %9s %9s\n", "stage", "count", "mean", "p50", "p90",
                "p99", "p99.9", "p99.99", "max");
}

void printRow(const char* name, const LatencyHistogram& h) {
    std::printf("  %-12s %9llu %8.0f %7llu %7llu %7llu %8llu %9llu %9llu\n", name,
                static_cast<unsigned long long>(h.count()), h.mean(),
                static_cast<unsigned long long>(h.percentile(50)),
                static_cast<unsigned long long>(h.percentile(90)),
                static_cast<unsigned long long>(h.percentile(99)),
                static_cast<unsigned long long>(h.percentile(99.9)),
                static_cast<unsigned long long>(h.percentile(99.99)),
                static_cast<unsigned long long>(h.max()));
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parseArgs(argc, argv, opt)) {
        std::cerr << "usage: " << argv[0]
                  << " [--events N] [--rate EVENTS_PER_SEC] [--seed S] [--shards N] [--symbols K]"
                     " [--scaling] [--repeat R] [--engine-cpu C] [--publisher-cpu C] [--yield]\n";
        return 1;
    }
    markLatencyCritical();   // the producer thread too
    const Workload w = opt.symbols == 1 ? Generator(opt.seed).realistic(opt.events)
                                        : multiSymbol(opt.symbols, opt.events, opt.seed);
    const TickClock& tc = TickClock::get();

    std::printf("Pipeline benchmark  (producer → %s%zu engine thread%s → publisher thread)\n",
                opt.scaling ? "1 to " : "", opt.shards, opt.shards == 1 ? "" : "s");
    std::printf("  events     : %zu realistic over %zu symbol%s (seed %u), %llu trades\n", w.events.size(),
                opt.symbols, opt.symbols == 1 ? "" : "s", opt.seed, static_cast<unsigned long long>(w.trades));
    std::printf("  clock      : %s, %.1f ns resolution, %.1f ns/read\n", clock::tickSource(),
                tc.resolutionNs(), tc.overheadNs());
    std::printf("  wait       : %s;  %d hardware threads\n", opt.yield ? "spin-then-yield" : "busy-spin",
                hardwareThreads());

    // ── Shard scaling ───────────────────────────────────────────────────────
    if (opt.scaling) {
        std::printf("\nShard scaling: saturation throughput, best of %u runs\n", opt.repeat);
        std::printf("  %6s %14s %9s %16s\n", "shards", "M events/s", "speedup", "per shard M/s");
        double base = 0;
        for (std::size_t n = 1; n <= opt.shards; ++n) {
            double best = 0;
            for (unsigned r = 0; r < opt.repeat; ++r) best = std::max(best, saturate(opt, w, n, sink));
            if (n == 1) base = best;
            std::printf("  %6zu %14.2f %8.2fx %16.2f\n", n, best, best / base, best / static_cast<double>(n));
        }
        return g_sink == 42 ? 2 : 0;
    }

    // ── Saturation ──────────────────────────────────────────────────────────
    {
        std::string  pinning;
        std::uint64_t published = 0;
        const double throughput = saturate(
            opt, w, opt.shards,
            [&](const OutboundMsg& m) {
                ++published;
                sink(m);
            },
            &pinning);
        std::printf("  pinning    : %s\n\n", pinning.c_str());
        std::printf("Saturation: %.2f M events/s end to end  (%llu messages published)\n\n", throughput,
                    static_cast<unsigned long long>(published));
    }

    // ── Paced ───────────────────────────────────────────────────────────────
    {
        Pipeline p(sink, makeConfig(opt, w, opt.shards));
        assignSymbols(p, opt.symbols);
        p.start();
        const double        ticks_per_event = tc.ticksPerNs() * 1e9 / opt.rate;
        const std::uint64_t start           = clock::ticks();
        double              due             = 0;
        std::uint64_t       late            = 0;
        for (const auto& ev : w.events) {
            const auto target = start + static_cast<std::uint64_t>(due);
            std::uint64_t now = clock::ticks();
            if (now > target + static_cast<std::uint64_t>(ticks_per_event)) ++late;
            while (now < target) {
                clock::cpuRelax();
                now = clock::ticks();
            }
            p.submit(ev);
            due += ticks_per_event;
        }
        p.stop();
        std::printf("Paced at %.2f M events/s: latency in ns  (%.2f%% of submits behind schedule)\n",
                    opt.rate / 1e6,
                    100.0 * static_cast<double>(late) / static_cast<double>(w.events.size()));
        printHeader();
        printRow("queue wait", p.queueWait());
        printRow("service", p.service());
        printRow("end to end", p.endToEnd());
    }
    return g_sink == 42 ? 2 : 0;
}
