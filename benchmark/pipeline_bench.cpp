// lob_pipeline_bench — throughput and cross-thread latency of the threaded
// pipeline (producer → SPSC → engine thread → SPSC → publisher thread).
//
//   lob_pipeline_bench [--events N] [--rate EVENTS_PER_SEC] [--seed S]
//                      [--engine-cpu C] [--publisher-cpu C] [--yield]
//
// Two phases over the same deterministic "realistic" workload:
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

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string_view>

using namespace lob;
using namespace lobbench;

namespace {

struct Options {
    std::size_t events        = 1'000'000;
    double      rate          = 1e6;
    unsigned    seed          = 42;
    int         engine_cpu    = -1;
    int         publisher_cpu = -1;
    bool        yield         = false;
};

bool parseArgs(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--yield") { o.yield = true; continue; }
        if (a == "--events" && (v = next()))             o.events = std::strtoull(v, nullptr, 10);
        else if (a == "--rate" && (v = next()))          o.rate = std::strtod(v, nullptr);
        else if (a == "--seed" && (v = next()))          o.seed = static_cast<unsigned>(std::strtoul(v, nullptr, 10));
        else if (a == "--engine-cpu" && (v = next()))    o.engine_cpu = std::atoi(v);
        else if (a == "--publisher-cpu" && (v = next())) o.publisher_cpu = std::atoi(v);
        else return false;
    }
    return o.events > 0 && o.rate > 0;
}

std::uint64_t g_sink = 0;

PipelineConfig makeConfig(const Options& o, const Workload& w) {
    PipelineConfig cfg;
    cfg.expected_orders_per_book = w.peak_orders + w.peak_orders / 4 + 1024;
    cfg.engine_cpu               = o.engine_cpu;
    cfg.publisher_cpu            = o.publisher_cpu;
    cfg.wait = o.yield ? WaitPolicy::SPIN_THEN_YIELD : WaitPolicy::BUSY_SPIN;
    return cfg;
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
                  << " [--events N] [--rate EVENTS_PER_SEC] [--seed S] [--engine-cpu C]"
                     " [--publisher-cpu C] [--yield]\n";
        return 1;
    }
    markLatencyCritical();   // the producer thread too
    Generator gen(opt.seed);
    Workload  w = gen.realistic(opt.events);
    const TickClock& tc = TickClock::get();

    std::printf("Pipeline benchmark  (producer → engine thread → publisher thread)\n");
    std::printf("  events     : %zu realistic (seed %u), %llu trades\n", w.events.size(), opt.seed,
                static_cast<unsigned long long>(w.trades));
    std::printf("  clock      : %s, %.1f ns resolution, %.1f ns/read\n", clock::tickSource(),
                tc.resolutionNs(), tc.overheadNs());
    std::printf("  wait       : %s;  %d hardware threads\n", opt.yield ? "spin-then-yield" : "busy-spin",
                hardwareThreads());

    // ── Saturation ──────────────────────────────────────────────────────────
    double throughput = 0;
    {
        Pipeline p(sink, makeConfig(opt, w));
        p.start();
        const std::uint64_t t0 = clock::ticks();
        for (const auto& ev : w.events) p.submit(ev);
        p.stop();
        const double ns = tc.toNs(clock::ticks() - t0);
        throughput      = static_cast<double>(w.events.size()) / ns * 1e3;
        std::printf("  pinning    : engine %s, publisher %s\n\n",
                    p.enginePinned() ? "pinned" : "not pinned",
                    p.publisherPinned() ? "pinned" : "not pinned");
        std::printf("Saturation: %.2f M events/s end to end  (%llu messages published)\n\n", throughput,
                    static_cast<unsigned long long>(p.published()));
    }

    // ── Paced ───────────────────────────────────────────────────────────────
    {
        Pipeline p(sink, makeConfig(opt, w));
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
