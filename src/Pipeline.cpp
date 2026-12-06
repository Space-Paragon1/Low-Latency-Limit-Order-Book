#include "lob/Pipeline.h"

#include "lob/Clock.h"
#include "lob/Threading.h"

#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>

namespace lob {

namespace {

constexpr std::size_t kDrainBatch    = 64;
constexpr unsigned    kSpinsBeforeYield = 256;

std::uint64_t ticksToNs(std::uint64_t delta) noexcept {
    return static_cast<std::uint64_t>(std::llround(TickClock::get().toNs(delta)));
}

}  // namespace

Pipeline::Shard::Shard(std::size_t i, const PipelineConfig& config)
    : index(i),
      engine(config.expected_orders_per_book),
      inbound(config.inbound_capacity),
      outbound(config.outbound_capacity) {}

Pipeline::Pipeline(Sink sink, PipelineConfig config) : config_(config), sink_(std::move(sink)) {
    if (config.shards == 0) throw std::invalid_argument("Pipeline: shards must be at least 1");
    shards_.reserve(config.shards);
    for (std::size_t i = 0; i < config.shards; ++i) shards_.push_back(std::make_unique<Shard>(i, config));
    (void)TickClock::get();   // calibrate before any thread starts timing
}

Pipeline::~Pipeline() { stop(); }

void Pipeline::assignSymbol(const Symbol& symbol, std::size_t shard) {
    if (started_) throw std::logic_error("Pipeline::assignSymbol: already started");
    if (shard >= shards_.size()) throw std::out_of_range("Pipeline::assignSymbol: no such shard");
    assigned_[symbol] = shard;
}

std::size_t Pipeline::shardOf(const Symbol& symbol) const noexcept {
    if (shards_.size() == 1) return 0;
    if (!assigned_.empty()) {
        const auto it = assigned_.find(symbol);
        if (it != assigned_.end()) return it->second;
    }
    return symbol.hash() % shards_.size();
}

std::uint64_t Pipeline::processed() const noexcept {
    std::uint64_t n = 0;
    for (const auto& s : shards_) n += s->processed.load(std::memory_order_acquire);
    return n;
}

void Pipeline::start() {
    if (started_) return;
    started_          = true;
    publisher_thread_ = std::thread([this] { publisherLoop(); });
    for (auto& s : shards_) s->thread = std::thread([this, sh = s.get()] { engineLoop(*sh); });
}

bool Pipeline::trySubmit(const OrderEvent& event) {
    InboundMsg msg;
    msg.event         = event;
    msg.seq           = next_seq_;
    msg.ingress_ticks = config_.measure_latency ? clock::ticks() : 0;
    if (!shards_[shardOf(event.symbol)]->inbound.tryPush(std::move(msg))) return false;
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
    for (auto& s : shards_) s->thread.join();
    publisher_thread_.join();
    for (const auto& s : shards_) {
        queue_wait_.merge(s->queue_wait);
        service_.merge(s->service);
    }
}

void Pipeline::idle(unsigned& spins) const noexcept {
    if (config_.wait == WaitPolicy::SPIN_THEN_YIELD && ++spins > kSpinsBeforeYield) {
        std::this_thread::yield();
        return;
    }
    clock::cpuRelax();
}

// ─── Engine stage (one thread per shard) ──────────────────────────────────────

void Pipeline::emit(Shard& shard, OutboundMsg&& msg) {
    unsigned spins = 0;
    while (!shard.outbound.tryPush(std::move(msg))) idle(spins);   // back-pressure
}

void Pipeline::process(Shard& shard, const InboundMsg& in) {
    const std::uint64_t t_start = config_.measure_latency ? clock::ticks() : 0;

    const OrderEvent& ev = in.event;
    const MatchResult r  = shard.engine.processEvent(ev);

    for (const Trade& t : r.trades) emit(shard, OutboundMsg{in.seq, in.ingress_ticks, t});
    if (r.tob_changed) {
        if (const OrderBook* book = shard.engine.getBook(ev.symbol))
            emit(shard, OutboundMsg{in.seq, in.ingress_ticks, book->makeTOB(ev.timestamp)});
    }
    if (r.status_changed) {
        if (const OrderBook* book = shard.engine.getBook(ev.symbol))
            emit(shard, OutboundMsg{in.seq, in.ingress_ticks, book->makeStatus(ev.timestamp)});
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
    emit(shard, OutboundMsg{in.seq, in.ingress_ticks, rep});

    if (config_.measure_latency) {
        const std::uint64_t t_end = clock::ticks();
        shard.queue_wait.record(t_start > in.ingress_ticks ? ticksToNs(t_start - in.ingress_ticks) : 0);
        shard.service.record(ticksToNs(t_end - t_start));
    }
}

void Pipeline::engineLoop(Shard& shard) {
    nameThisThread("lob-engine-" + std::to_string(shard.index));
    markLatencyCritical();
    shard.pinned = pinThisThread(config_.engine_cpu < 0 ? -1 : config_.engine_cpu + static_cast<int>(shard.index));
    unsigned spins = 0;
    for (;;) {
        const std::size_t n =
            shard.inbound.drain([this, &shard](const InboundMsg& m) { process(shard, m); }, kDrainBatch);
        if (n != 0) {
            shard.processed.fetch_add(n, std::memory_order_release);
            spins = 0;
            continue;
        }
        // Every submit happens-before stop_requested_ is set, so once the flag
        // is seen, an empty queue really is the end of the stream.
        if (stop_requested_.load(std::memory_order_acquire) && shard.inbound.front() == nullptr) break;
        idle(spins);
    }
    shard.done.store(true, std::memory_order_release);
}

// ─── Publisher stage ──────────────────────────────────────────────────────────

// True once every engine thread has finished and its output is drained.  A
// shard's done flag is read before its queue, so its last push is visible.
bool Pipeline::enginesFinished() noexcept {
    for (const auto& s : shards_)
        if (!s->done.load(std::memory_order_acquire) || s->outbound.front() != nullptr) return false;
    return true;
}

void Pipeline::publisherLoop() {
    nameThisThread("lob-publisher");
    markLatencyCritical();
    publisher_pinned_ = pinThisThread(config_.publisher_cpu);
    auto publish = [this](const OutboundMsg& m) {
        sink_(m);
        if (config_.measure_latency && std::holds_alternative<ExecReport>(m.body)) {
            const std::uint64_t now = clock::ticks();
            end_to_end_.record(now > m.ingress_ticks ? ticksToNs(now - m.ingress_ticks) : 0);
        }
    };
    unsigned spins = 0;
    for (;;) {
        std::size_t n = 0;
        for (auto& s : shards_) n += s->outbound.drain(publish, kDrainBatch);
        if (n != 0) {
            published_.fetch_add(n, std::memory_order_release);
            spins = 0;
            continue;
        }
        if (enginesFinished()) break;
        idle(spins);
    }
}

}  // namespace lob
