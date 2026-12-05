#include "lob/Pipeline.h"

#include "lob/Clock.h"
#include "lob/Threading.h"

#include <cmath>
#include <utility>

namespace lob {

namespace {

constexpr std::size_t kDrainBatch    = 64;
constexpr unsigned    kSpinsBeforeYield = 256;

std::uint64_t ticksToNs(std::uint64_t delta) noexcept {
    return static_cast<std::uint64_t>(std::llround(TickClock::get().toNs(delta)));
}

}  // namespace

Pipeline::Pipeline(Sink sink, PipelineConfig config)
    : config_(config),
      sink_(std::move(sink)),
      engine_(config.expected_orders_per_book),
      inbound_(config.inbound_capacity),
      outbound_(config.outbound_capacity) {
    (void)TickClock::get();   // calibrate before any thread starts timing
}

Pipeline::~Pipeline() { stop(); }

void Pipeline::start() {
    if (started_) return;
    started_          = true;
    publisher_thread_ = std::thread([this] { publisherLoop(); });
    engine_thread_    = std::thread([this] { engineLoop(); });
}

bool Pipeline::trySubmit(const OrderEvent& event) {
    InboundMsg msg;
    msg.event         = event;
    msg.seq           = next_seq_;
    msg.ingress_ticks = config_.measure_latency ? clock::ticks() : 0;
    if (!inbound_.tryPush(std::move(msg))) return false;
    ++next_seq_;
    return true;
}

void Pipeline::submit(const OrderEvent& event) {
    unsigned spins = 0;
    while (!trySubmit(event)) idle(spins);
}

void Pipeline::stop() {
    if (!started_ || stopped_) return;
    stopped_ = true;
    stop_requested_.store(true, std::memory_order_release);
    engine_thread_.join();
    publisher_thread_.join();
}

void Pipeline::idle(unsigned& spins) const noexcept {
    if (config_.wait == WaitPolicy::SPIN_THEN_YIELD && ++spins > kSpinsBeforeYield) {
        std::this_thread::yield();
        return;
    }
    clock::cpuRelax();
}

// ─── Engine stage ─────────────────────────────────────────────────────────────

void Pipeline::emit(OutboundMsg&& msg) {
    unsigned spins = 0;
    while (!outbound_.tryPush(std::move(msg))) idle(spins);   // back-pressure
}

void Pipeline::process(const InboundMsg& in) {
    const std::uint64_t t_start = config_.measure_latency ? clock::ticks() : 0;

    const OrderEvent& ev = in.event;
    const MatchResult r  = engine_.processEvent(ev);

    for (const Trade& t : r.trades) emit(OutboundMsg{in.seq, in.ingress_ticks, t});
    if (r.tob_changed) {
        if (const OrderBook* book = engine_.getBook(ev.symbol))
            emit(OutboundMsg{in.seq, in.ingress_ticks, book->makeTOB(ev.timestamp)});
    }
    if (r.status_changed) {
        if (const OrderBook* book = engine_.getBook(ev.symbol))
            emit(OutboundMsg{in.seq, in.ingress_ticks, book->makeStatus(ev.timestamp)});
    }
    ExecReport rep;
    rep.order_id      = ev.type == OrderType::REPLACE ? ev.new_order_id : ev.order_id;
    rep.filled_qty    = r.filled_qty;
    rep.leaves_qty    = r.leaves_qty;
    rep.trades        = static_cast<std::uint32_t>(r.trades.size());
    rep.stp_cancels   = static_cast<std::uint32_t>(r.stp_cancels.size());
    rep.expired       = static_cast<std::uint32_t>(r.expired.size());
    rep.type          = ev.type;
    rep.status        = r.status;
    rep.reject_reason = r.reject_reason;
    emit(OutboundMsg{in.seq, in.ingress_ticks, rep});

    if (config_.measure_latency) {
        const std::uint64_t t_end = clock::ticks();
        queue_wait_.record(t_start > in.ingress_ticks ? ticksToNs(t_start - in.ingress_ticks) : 0);
        service_.record(ticksToNs(t_end - t_start));
    }
}

void Pipeline::engineLoop() {
    nameThisThread("lob-engine");
    markLatencyCritical();
    engine_pinned_ = pinThisThread(config_.engine_cpu);
    unsigned spins = 0;
    for (;;) {
        const std::size_t n =
            inbound_.drain([this](const InboundMsg& m) { process(m); }, kDrainBatch);
        if (n != 0) {
            processed_.fetch_add(n, std::memory_order_release);
            spins = 0;
            continue;
        }
        // Every submit happens-before stop_requested_ is set, so once the flag
        // is seen, an empty queue really is the end of the stream.
        if (stop_requested_.load(std::memory_order_acquire) && inbound_.front() == nullptr) break;
        idle(spins);
    }
    engine_done_.store(true, std::memory_order_release);
}

// ─── Publisher stage ──────────────────────────────────────────────────────────

void Pipeline::publisherLoop() {
    nameThisThread("lob-publisher");
    markLatencyCritical();
    publisher_pinned_ = pinThisThread(config_.publisher_cpu);
    unsigned spins = 0;
    for (;;) {
        const std::size_t n = outbound_.drain(
            [this](const OutboundMsg& m) {
                sink_(m);
                if (config_.measure_latency && std::holds_alternative<ExecReport>(m.body)) {
                    const std::uint64_t now = clock::ticks();
                    end_to_end_.record(now > m.ingress_ticks ? ticksToNs(now - m.ingress_ticks) : 0);
                }
            },
            kDrainBatch);
        if (n != 0) {
            published_.fetch_add(n, std::memory_order_release);
            spins = 0;
            continue;
        }
        if (engine_done_.load(std::memory_order_acquire) && outbound_.front() == nullptr) break;
        idle(spins);
    }
}

}  // namespace lob
