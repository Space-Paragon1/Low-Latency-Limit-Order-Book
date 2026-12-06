#pragma once

#include "lob/LatencyHistogram.h"
#include "lob/MatchingEngine.h"
#include "lob/OrderEvent.h"
#include "lob/SpscQueue.h"
#include "lob/Types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

namespace lob {

// Acknowledgement of one inbound event, emitted after its trades and TOB.
struct ExecReport {
    OrderId       order_id{0};      // REPLACE: the new id
    Qty           filled_qty{0};
    Qty           leaves_qty{0};
    std::uint32_t trades{0};        // trades this event caused (incl. triggered stops)
    std::uint32_t stp_cancels{0};
    std::uint32_t expired{0};       // GTD orders this event's time expired
    OrderType     type{OrderType::LIMIT};
    OrderStatus   status{OrderStatus::ACTIVE};
    RejectReason  reject_reason{RejectReason::NONE};
};

// One message from an engine thread to the publisher thread.
struct OutboundMsg {
    std::uint64_t seq{0};             // 1-based sequence number of the inbound event
    std::uint64_t ingress_ticks{0};   // clock::ticks() when the event was submitted
    std::variant<ExecReport, Trade, TOBUpdate, StatusUpdate> body;
};

namespace detail {
struct PipelineInbound {
    OrderEvent    event;
    std::uint64_t seq{0};
    std::uint64_t ingress_ticks{0};
};
}  // namespace detail

enum class WaitPolicy : std::uint8_t {
    BUSY_SPIN,         // lowest latency; burns a core per stage while idle
    SPIN_THEN_YIELD,   // spin briefly, then yield the CPU (CI / shared machines)
};

struct PipelineConfig {
    std::size_t shards                   = 1;         // engine threads, each owning a disjoint set of symbols
    std::size_t inbound_capacity         = 1 << 16;   // per shard
    std::size_t outbound_capacity        = 1 << 16;   // per shard
    std::size_t expected_orders_per_book = 1 << 16;
    int         engine_cpu               = -1;   // pin shard i to CPU engine_cpu + i (Linux/Windows); -1 = don't
    int         publisher_cpu            = -1;
    WaitPolicy  wait                     = WaitPolicy::SPIN_THEN_YIELD;
    bool        measure_latency          = true;
};

// ─── Threaded matching pipeline, sharded by symbol ────────────────────────────
//
//                          ┌─SPSC─▶ engine thread 0 ─SPSC─┐
//   caller thread ─route──▶├─SPSC─▶ engine thread 1 ─SPSC─┼─▶ publisher thread ─▶ sink
//     submit()             └─SPSC─▶ engine thread N-1 ─SPSC┘   Sink(OutboundMsg)
//
// Each engine thread owns one MatchingEngine and the books of the symbols
// routed to it: by assignSymbol(), otherwise by symbol hash.  Books share no
// state, so no book is ever touched by two threads and matching needs no
// locks.  For every inbound event its shard emits the event's trades, then a
// TOB update if the top changed, then a status update if the book halted or
// resumed, then an ExecReport.
//
// Ordering: every message for one symbol reaches the sink in exactly the
// order a single-threaded MatchingEngine would produce it, and each shard's
// messages arrive in increasing `seq`.  Messages of symbols on different
// shards interleave arbitrarily; with one shard the whole stream is in the
// single-threaded engine's order.
//
// The publisher thread runs the sink (I/O, serialisation, network fan-out), so
// the sink need not be thread-safe and slow consumers never stall matching; a
// full queue applies back-pressure by spinning the stage behind it.
//
// Exactly one thread may call assignSymbol(), start(), submit()/trySubmit()
// and stop().
//
// Latency (when measured) is taken from the producer's tick at submit:
//   queue_wait   submit → dequeued by an engine thread
//   service      dequeued → all outputs pushed to the outbound queue
//   end_to_end   submit → ExecReport handed to the sink
class Pipeline {
public:
    using Sink = std::function<void(const OutboundMsg&)>;

    // Throws std::invalid_argument if config.shards is 0.
    explicit Pipeline(Sink sink, PipelineConfig config = {});
    ~Pipeline();

    Pipeline(const Pipeline&)            = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    // Routes `symbol` to `shard` instead of by hash, e.g. to balance load.
    // Only before start(); throws std::logic_error after, and
    // std::out_of_range for a shard that does not exist.
    void assignSymbol(const Symbol& symbol, std::size_t shard);
    [[nodiscard]] std::size_t shardOf(const Symbol& symbol) const noexcept;
    [[nodiscard]] std::size_t shards() const noexcept { return shards_.size(); }

    void start();
    bool trySubmit(const OrderEvent& event);   // false if the shard's inbound queue is full
    void submit(const OrderEvent& event);      // waits while the shard's inbound queue is full
    // Processes and publishes everything submitted so far, then joins all
    // threads.  Idempotent.
    void stop();

    [[nodiscard]] std::uint64_t submitted() const noexcept { return next_seq_ - 1; }
    [[nodiscard]] std::uint64_t processed() const noexcept;
    [[nodiscard]] std::uint64_t published() const noexcept { return published_.load(std::memory_order_acquire); }

    // Valid after stop().  queueWait() and service() cover every shard.
    [[nodiscard]] const LatencyHistogram& queueWait() const noexcept { return queue_wait_; }
    [[nodiscard]] const LatencyHistogram& service()   const noexcept { return service_; }
    [[nodiscard]] const LatencyHistogram& endToEnd()  const noexcept { return end_to_end_; }
    [[nodiscard]] const MatchingEngine&   engine(std::size_t shard = 0) const { return shards_.at(shard)->engine; }
    [[nodiscard]] bool enginePinned(std::size_t shard = 0) const { return shards_.at(shard)->pinned; }
    [[nodiscard]] bool publisherPinned() const noexcept { return publisher_pinned_; }

private:
    using InboundMsg = detail::PipelineInbound;

    struct Shard {
        Shard(std::size_t index, const PipelineConfig& config);

        std::size_t            index;
        MatchingEngine         engine;
        SpscQueue<InboundMsg>  inbound;
        SpscQueue<OutboundMsg> outbound;
        std::thread            thread;
        LatencyHistogram       queue_wait;   // this shard's thread
        LatencyHistogram       service;      // this shard's thread
        bool                   pinned{false};
        alignas(kFalseSharingRange) std::atomic<std::uint64_t> processed{0};
        alignas(kFalseSharingRange) std::atomic<bool> done{false};
    };

    void engineLoop(Shard& shard);
    void publisherLoop();
    void process(Shard& shard, const InboundMsg& in);
    void emit(Shard& shard, const OutboundMsg& msg);
    void idle(unsigned& spins) const noexcept;
    [[nodiscard]] bool enginesFinished() noexcept;   // publisher thread (consumer side)

    PipelineConfig                      config_;
    Sink                                sink_;
    std::vector<std::unique_ptr<Shard>> shards_;
    std::unordered_map<Symbol, std::size_t, SymbolHash> assigned_;   // producer thread only

    std::thread publisher_thread_;

    alignas(kFalseSharingRange) std::atomic<bool> stop_requested_{false};
    alignas(kFalseSharingRange) std::atomic<std::uint64_t> published_{0};

    std::uint64_t next_seq_{1};   // producer thread only
    bool          started_{false};
    bool          stopped_{false};
    bool          publisher_pinned_{false};

    LatencyHistogram queue_wait_;   // merged from the shards at stop()
    LatencyHistogram service_;      // merged from the shards at stop()
    LatencyHistogram end_to_end_;   // publisher thread
};

}  // namespace lob
