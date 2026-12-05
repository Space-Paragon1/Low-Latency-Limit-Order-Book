#pragma once

#include "lob/LatencyHistogram.h"
#include "lob/MatchingEngine.h"
#include "lob/OrderEvent.h"
#include "lob/SpscQueue.h"
#include "lob/Types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <variant>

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

// One message from the engine thread to the publisher thread.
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
    std::size_t inbound_capacity         = 1 << 16;
    std::size_t outbound_capacity        = 1 << 16;
    std::size_t expected_orders_per_book = 1 << 16;
    int         engine_cpu               = -1;   // pin (Linux/Windows); -1 = don't
    int         publisher_cpu            = -1;
    WaitPolicy  wait                     = WaitPolicy::SPIN_THEN_YIELD;
    bool        measure_latency          = true;
};

// ─── Three-stage threaded matching pipeline ───────────────────────────────────
//
//   caller thread ──SPSC──▶ engine thread ──SPSC──▶ publisher thread ──▶ sink
//     submit()               MatchingEngine            Sink(OutboundMsg)
//
// The engine thread owns the MatchingEngine outright: it is the only thread
// that ever touches a book, so matching needs no locks.  For every inbound
// event it emits the event's trades, then a TOB update if the top changed,
// then an ExecReport, preserving the single-threaded engine's output order
// exactly.  The publisher thread runs the sink (I/O, serialisation, network
// fan-out) so slow consumers never stall matching; a full queue applies
// back-pressure by spinning the stage behind it.
//
// Exactly one thread may call submit()/trySubmit() and stop().
//
// Latency (when measured) is taken from the producer's tick at submit:
//   queue_wait   submit → dequeued by the engine thread
//   service      dequeued → all outputs pushed to the outbound queue
//   end_to_end   submit → ExecReport handed to the sink
class Pipeline {
public:
    using Sink = std::function<void(const OutboundMsg&)>;

    explicit Pipeline(Sink sink, PipelineConfig config = {});
    ~Pipeline();

    Pipeline(const Pipeline&)            = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    void start();
    bool trySubmit(const OrderEvent& event);   // false if the inbound queue is full
    void submit(const OrderEvent& event);      // waits while the inbound queue is full
    // Processes and publishes everything submitted so far, then joins both
    // threads.  Idempotent.
    void stop();

    [[nodiscard]] std::uint64_t submitted() const noexcept { return next_seq_ - 1; }
    [[nodiscard]] std::uint64_t processed() const noexcept { return processed_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t published() const noexcept { return published_.load(std::memory_order_acquire); }

    // Valid after stop().
    [[nodiscard]] const LatencyHistogram& queueWait() const noexcept { return queue_wait_; }
    [[nodiscard]] const LatencyHistogram& service()   const noexcept { return service_; }
    [[nodiscard]] const LatencyHistogram& endToEnd()  const noexcept { return end_to_end_; }
    [[nodiscard]] const MatchingEngine&   engine()    const noexcept { return engine_; }
    [[nodiscard]] bool enginePinned()    const noexcept { return engine_pinned_; }
    [[nodiscard]] bool publisherPinned() const noexcept { return publisher_pinned_; }

private:
    using InboundMsg = detail::PipelineInbound;

    void engineLoop();
    void publisherLoop();
    void process(const InboundMsg& in);
    void emit(OutboundMsg&& msg);
    void idle(unsigned& spins) const noexcept;

    PipelineConfig          config_;
    Sink                    sink_;
    MatchingEngine          engine_;
    SpscQueue<InboundMsg>   inbound_;
    SpscQueue<OutboundMsg>  outbound_;

    std::thread engine_thread_;
    std::thread publisher_thread_;

    alignas(kFalseSharingRange) std::atomic<bool> stop_requested_{false};
    alignas(kFalseSharingRange) std::atomic<bool> engine_done_{false};
    alignas(kFalseSharingRange) std::atomic<std::uint64_t> processed_{0};
    alignas(kFalseSharingRange) std::atomic<std::uint64_t> published_{0};

    std::uint64_t next_seq_{1};   // producer thread only
    bool          started_{false};
    bool          stopped_{false};
    bool          engine_pinned_{false};
    bool          publisher_pinned_{false};

    LatencyHistogram queue_wait_;   // engine thread
    LatencyHistogram service_;      // engine thread
    LatencyHistogram end_to_end_;   // publisher thread
};

}  // namespace lob
