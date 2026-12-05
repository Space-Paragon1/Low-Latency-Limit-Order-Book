// SPSC queue, latency histogram, and the threaded pipeline.

#include "flow.h"
#include "helpers.h"
#include "lob/Clock.h"
#include "lob/LatencyHistogram.h"
#include "lob/MatchingEngine.h"
#include "lob/MessageParser.h"
#include "lob/Pipeline.h"
#include "lob/SpscQueue.h"

#include <cstdint>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace lob;

// ─── SpscQueue ────────────────────────────────────────────────────────────────

TEST(spsc_capacity_rounds_up_and_fills) {
    SpscQueue<int> q(5);
    ASSERT_EQ(q.capacity(), 8u);
    for (int i = 0; i < 8; ++i) ASSERT_TRUE(q.tryPush(i));
    ASSERT_FALSE(q.tryPush(99));
    ASSERT_EQ(q.sizeApprox(), 8u);
    int v = -1;
    for (int i = 0; i < 8; ++i) {
        ASSERT_TRUE(q.tryPop(v));
        ASSERT_EQ(v, i);
    }
    ASSERT_FALSE(q.tryPop(v));
    ASSERT_TRUE(q.emptyApprox());
}

TEST(spsc_wraps_around_many_times) {
    SpscQueue<std::uint64_t> q(4);
    std::uint64_t next_in = 0, next_out = 0;
    for (int round = 0; round < 1000; ++round) {
        const int burst = 1 + round % 4;
        for (int i = 0; i < burst; ++i) ASSERT_TRUE(q.tryPush(next_in++));
        std::uint64_t v = 0;
        while (q.tryPop(v)) ASSERT_EQ(v, next_out++);
    }
    ASSERT_EQ(next_in, next_out);
}

TEST(spsc_front_pop_and_drain) {
    SpscQueue<int> q(16);
    ASSERT_TRUE(q.front() == nullptr);
    for (int i = 0; i < 10; ++i) q.tryPush(i);
    ASSERT_EQ(*q.front(), 0);
    q.pop();
    int sum = 0;
    ASSERT_EQ(q.drain([&](int& x) { sum += x; }, 4), 4u);   // 1+2+3+4
    ASSERT_EQ(sum, 10);
    ASSERT_EQ(q.drain([&](int& x) { sum += x; }, 100), 5u);
    ASSERT_EQ(sum, 45);
    ASSERT_EQ(q.drain([&](int&) {}, 100), 0u);
}

TEST(spsc_concurrent_producer_consumer_preserves_order) {
    // A tiny queue forces constant full/empty transitions on both sides.
    constexpr std::uint64_t kCount = 2'000'000;
    SpscQueue<std::uint64_t> q(64);
    std::thread producer([&] {
        for (std::uint64_t i = 1; i <= kCount; ++i)
            while (!q.tryPush(i)) clock::cpuRelax();
    });
    std::uint64_t expected = 1, bad = 0;
    while (expected <= kCount) {
        q.drain([&](std::uint64_t& v) { bad += v != expected++; }, 32);
    }
    producer.join();
    ASSERT_EQ(bad, 0u);
    ASSERT_TRUE(q.emptyApprox());
}

TEST(spsc_concurrent_with_non_trivial_elements) {
    constexpr int kCount = 200'000;
    SpscQueue<std::string> q(128);
    std::thread producer([&] {
        for (int i = 0; i < kCount; ++i) {
            std::string s = "message-" + std::to_string(i);   // heap-allocated past SSO
            while (!q.tryPush(s)) std::this_thread::yield();
        }
    });
    int         got = 0;
    std::string s;
    int         bad = 0;
    while (got < kCount) {
        if (q.tryPop(s)) bad += s != "message-" + std::to_string(got++);
    }
    producer.join();
    ASSERT_EQ(bad, 0);
}

// ─── LatencyHistogram ─────────────────────────────────────────────────────────

TEST(histogram_is_exact_for_small_values_and_close_for_large) {
    LatencyHistogram h;
    for (std::uint64_t v = 1; v <= 1000; ++v) h.record(v);
    ASSERT_EQ(h.count(), 1000u);
    ASSERT_EQ(h.min(), 1u);
    ASSERT_EQ(h.max(), 1000u);
    ASSERT_EQ(h.percentile(100), 1000u);
    const auto p50 = h.percentile(50);
    ASSERT_GE(p50, 500u);
    ASSERT_LE(p50, 516u);   // within one sub-bucket (~3%)
    const auto p99 = h.percentile(99);
    ASSERT_GE(p99, 990u);
    ASSERT_LE(p99, 1000u);

    LatencyHistogram small;
    for (std::uint64_t v : {3u, 3u, 7u, 20u}) small.record(v);
    ASSERT_EQ(small.percentile(50), 3u);
    ASSERT_EQ(small.percentile(75), 7u);
    ASSERT_EQ(small.mean(), 8.25);
}

TEST(histogram_handles_extremes_and_merge) {
    LatencyHistogram a, b;
    a.record(0);
    b.record(~std::uint64_t{0});
    a.merge(b);
    ASSERT_EQ(a.count(), 2u);
    ASSERT_EQ(a.min(), 0u);
    ASSERT_EQ(a.percentile(100), ~std::uint64_t{0});
    ASSERT_EQ(LatencyHistogram{}.percentile(99), 0u);
}

TEST(tick_clock_is_monotonic_and_calibrated) {
    const auto& c = TickClock::get();
    ASSERT_GT(c.ticksPerNs(), 0.0);
    const std::uint64_t t0 = clock::ticks();
    const std::uint64_t n0 = clock::steadyNs();
    while (clock::steadyNs() - n0 < 2'000'000) {}   // 2 ms
    const double measured = c.toNs(clock::ticks() - t0);
    ASSERT_GT(measured, 1'500'000.0);
    ASSERT_LT(measured, 50'000'000.0);   // generous: CI machines get preempted
}

// ─── Pipeline ─────────────────────────────────────────────────────────────────

namespace {

std::string flattenStatus(const StatusUpdate& u) {
    return "S " + std::to_string(u.timestamp) + ' ' + u.symbol.str() + ' ' +
           std::string(toString(u.status)) + ' ' + std::string(toString(u.reason));
}

// Single-threaded reference output: the exact message stream the pipeline
// must reproduce, flattened to text.
std::vector<std::string> referenceStream(const std::vector<OrderEvent>& events) {
    std::vector<std::string> out;
    MatchingEngine           engine(1024);
    engine.setTradeHandler([&](const Trade& t) { out.push_back("T " + MessageParser::tradeToCsv(t)); });
    engine.setTOBHandler([&](const TOBUpdate& u) { out.push_back("Q " + MessageParser::tobToCsv(u)); });
    engine.setStatusHandler([&](const StatusUpdate& u) { out.push_back(flattenStatus(u)); });
    for (const auto& ev : events) {
        const MatchResult r = engine.processEvent(ev);
        out.push_back("R " + std::string(toString(r.status)) + ' ' +
                      std::string(toString(r.reject_reason)) + ' ' + std::to_string(r.filled_qty) +
                      ' ' + std::to_string(r.leaves_qty));
    }
    return out;
}

std::string flatten(const OutboundMsg& m) {
    if (const auto* t = std::get_if<Trade>(&m.body)) return "T " + MessageParser::tradeToCsv(*t);
    if (const auto* u = std::get_if<TOBUpdate>(&m.body)) return "Q " + MessageParser::tobToCsv(*u);
    if (const auto* u = std::get_if<StatusUpdate>(&m.body)) return flattenStatus(*u);
    const auto& r = std::get<ExecReport>(m.body);
    return "R " + std::string(toString(r.status)) + ' ' + std::string(toString(r.reject_reason)) +
           ' ' + std::to_string(r.filled_qty) + ' ' + std::to_string(r.leaves_qty);
}

void runAndCompare(std::size_t events, PipelineConfig cfg, bool slow_sink) {
    const auto flow = th::randomFlow(events, 7);
    const auto want = referenceStream(flow);

    std::vector<std::string> got;
    got.reserve(want.size());
    std::uint64_t last_seq = 0, seq_errors = 0;
    Pipeline p(
        [&](const OutboundMsg& m) {
            seq_errors += m.seq < last_seq;   // sequence numbers never go backwards
            last_seq = m.seq;
            got.push_back(flatten(m));
            if (slow_sink && got.size() % 97 == 0) std::this_thread::yield();
        },
        cfg);
    p.start();
    for (const auto& ev : flow) p.submit(ev);
    p.stop();

    ASSERT_EQ(seq_errors, 0u);
    ASSERT_EQ(p.submitted(), flow.size());
    ASSERT_EQ(p.processed(), flow.size());
    ASSERT_EQ(p.published(), want.size());
    ASSERT_EQ(got.size(), want.size());
    for (std::size_t i = 0; i < want.size(); ++i)
        if (got[i] != want[i]) FAIL("message " << i << "\n  got:  " << got[i] << "\n  want: " << want[i]);
    ASSERT_EQ(p.endToEnd().count(), flow.size());
}

}  // namespace

TEST(pipeline_output_identical_to_single_threaded_engine) {
    PipelineConfig cfg;
    cfg.expected_orders_per_book = 1024;
    runAndCompare(50'000, cfg, false);
}

TEST(pipeline_tiny_queues_and_slow_sink_apply_backpressure) {
    PipelineConfig cfg;
    cfg.inbound_capacity         = 2;
    cfg.outbound_capacity        = 2;
    cfg.expected_orders_per_book = 1024;
    runAndCompare(20'000, cfg, true);
}

TEST(pipeline_start_stop_without_events) {
    Pipeline p([](const OutboundMsg&) {});
    p.start();
    p.stop();
    p.stop();   // idempotent
    ASSERT_EQ(p.published(), 0u);
    Pipeline never_started([](const OutboundMsg&) {});   // destructor must not hang
}

TEST(pipeline_rejects_are_reported) {
    std::vector<ExecReport> reports;
    Pipeline p([&](const OutboundMsg& m) {
        if (const auto* r = std::get_if<ExecReport>(&m.body)) reports.push_back(*r);
    });
    p.start();
    p.submit(OrderEvent::limit(1, th::kSym, 1, Side::BUY, 10000, 0));       // zero qty
    p.submit(OrderEvent::cancel(2, Symbol("NOPE"), 5));                     // unknown book
    p.submit(OrderEvent::limit(3, th::kSym, 2, Side::BUY, 10000, 10));
    p.submit(OrderEvent::replace(4, th::kSym, 2, 3, 10000, 5));
    p.stop();
    ASSERT_EQ(reports.size(), 4u);
    ASSERT_EQ(reports[0].reject_reason, RejectReason::INVALID_QUANTITY);
    ASSERT_EQ(reports[1].reject_reason, RejectReason::UNKNOWN_ORDER);
    ASSERT_EQ(reports[2].status, OrderStatus::ACTIVE);
    ASSERT_EQ(reports[3].order_id, 3u);   // REPLACE reports the new id
    ASSERT_EQ(reports[3].leaves_qty, 5u);
}
