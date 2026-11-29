#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace lob {

// Distance that keeps two hot atomics from sharing a cache line (or an
// adjacent-line prefetch pair).  128 covers Apple Silicon and Intel's spatial
// prefetcher; on 64-byte-line machines it only costs a little padding.
inline constexpr std::size_t kFalseSharingRange = 128;

// ─── Bounded lock-free single-producer / single-consumer ring buffer ─────────
//
// Exactly one thread may call the producer functions (tryPush/tryEmplace) and
// exactly one other thread the consumer functions (tryPop/front/pop/drain).
//
//   * head_ (consumer) and tail_ (producer) are monotonically increasing
//     counters on separate cache lines; the slot index is counter & mask.
//   * Each side keeps a private cached copy of the other side's counter and
//     only reloads it (an acquire load of a line the other core owns) when
//     the cached value says the queue looks full/empty.  In steady state a
//     push or pop therefore touches no shared line except the slot itself.
//   * Publication is a release store of the counter after the slot is
//     written (push) or read (pop); the other side's acquire load pairs with
//     it, so slot contents are always fully visible.  No CAS, no locks.
//
// Capacity is rounded up to a power of two.
template <class T>
class SpscQueue {
    static_assert(std::is_default_constructible_v<T>, "slots are pre-constructed");
    static_assert(std::is_move_assignable_v<T>, "elements are moved in and out");

public:
    explicit SpscQueue(std::size_t capacity)
        : capacity_(roundUp(capacity)), mask_(capacity_ - 1), slots_(new T[capacity_]) {}

    SpscQueue(const SpscQueue&)            = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

    // Approximate when called concurrently; exact when the queue is quiescent.
    [[nodiscard]] std::size_t sizeApprox() const noexcept {
        const std::size_t t = tail_.load(std::memory_order_acquire);
        const std::size_t h = head_.load(std::memory_order_acquire);
        return t - h;
    }
    [[nodiscard]] bool emptyApprox() const noexcept { return sizeApprox() == 0; }

    // ── Producer ──────────────────────────────────────────────────────────────
    bool tryPush(const T& v) { return tryEmplace(v); }
    bool tryPush(T&& v) { return tryEmplace(std::move(v)); }

    template <class... Args>
    bool tryEmplace(Args&&... args) {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        if (t - head_cache_ == capacity_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (t - head_cache_ == capacity_) return false;   // full
        }
        slots_[t & mask_] = T(std::forward<Args>(args)...);
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

    // ── Consumer ──────────────────────────────────────────────────────────────
    bool tryPop(T& out) {
        T* slot = front();
        if (slot == nullptr) return false;
        out = std::move(*slot);
        pop();
        return true;
    }

    // Pointer to the oldest element, or nullptr if empty.  Valid until pop().
    [[nodiscard]] T* front() noexcept {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        if (h == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (h == tail_cache_) return nullptr;   // empty
        }
        return &slots_[h & mask_];
    }

    // Releases the element returned by front().  Precondition: front() != nullptr.
    void pop() noexcept {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        assert(h != tail_cache_);
        head_.store(h + 1, std::memory_order_release);
    }

    // Calls f(T&) on up to `max` available elements in order, then publishes
    // the consumed slots with a single release store.  Returns the count.
    template <class F>
    std::size_t drain(F&& f, std::size_t max) {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        if (h == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (h == tail_cache_) return 0;
        }
        std::size_t n = tail_cache_ - h;
        if (n > max) n = max;
        for (std::size_t i = 0; i < n; ++i) f(slots_[(h + i) & mask_]);
        head_.store(h + n, std::memory_order_release);
        return n;
    }

private:
    static std::size_t roundUp(std::size_t n) noexcept {
        std::size_t c = 2;
        while (c < n) c <<= 1;
        return c;
    }

    // Read-mostly configuration.
    const std::size_t    capacity_;
    const std::size_t    mask_;
    std::unique_ptr<T[]> slots_;

    // Consumer-owned line: its counter plus its cache of the producer's.
    alignas(kFalseSharingRange) std::atomic<std::size_t> head_{0};
    std::size_t tail_cache_{0};

    // Producer-owned line.
    alignas(kFalseSharingRange) std::atomic<std::size_t> tail_{0};
    std::size_t head_cache_{0};

    // Keep whatever follows this object off the producer's line.
    alignas(kFalseSharingRange) char pad_[1] = {};
};

}  // namespace lob
