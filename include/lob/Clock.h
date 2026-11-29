#pragma once
// Low-overhead timestamps for latency measurement.
//
//   lob::clock::ticks()        raw counter: rdtsc (x86-64), cntvct_el0 (AArch64),
//                              steady_clock nanoseconds elsewhere
//   lob::clock::cpuRelax()     spin-wait hint (pause / yield)
//   lob::TickClock::get()      calibrated tick → nanosecond conversion
//
// The raw counters cost a few nanoseconds to read versus ~20 ns for
// steady_clock on some platforms, and on x86 resolve well under a nanosecond.
// They are synchronised across cores on every machine this targets (invariant
// TSC; the ARM generic timer), so ticks taken on one thread may be compared
// with ticks taken on another — which is what the pipeline latency
// measurement relies on.

#include <chrono>
#include <cstdint>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

namespace lob {
namespace clock {

inline std::uint64_t steadyNs() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

inline std::uint64_t ticks() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    return __rdtsc();
#elif defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#elif defined(__aarch64__)
    std::uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return steadyNs();
#endif
}

inline constexpr const char* tickSource() noexcept {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
    return "rdtsc";
#elif defined(__aarch64__)
    return "cntvct_el0";
#else
    return "steady_clock";
#endif
}

inline void cpuRelax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#else
    std::this_thread::yield();
#endif
}

}  // namespace clock

// Tick → nanosecond conversion, calibrated once against steady_clock.
class TickClock {
public:
    static const TickClock& get() {
        static const TickClock instance;
        return instance;
    }

    [[nodiscard]] double ticksPerNs() const noexcept { return ticks_per_ns_; }
    [[nodiscard]] double nsPerTick()  const noexcept { return 1.0 / ticks_per_ns_; }

    [[nodiscard]] double toNs(std::uint64_t tick_delta) const noexcept {
        return static_cast<double>(tick_delta) / ticks_per_ns_;
    }

    // Smallest non-zero difference between consecutive reads, in ns.
    [[nodiscard]] double resolutionNs() const noexcept { return resolution_ns_; }
    // Average cost of one ticks() call, in ns.
    [[nodiscard]] double overheadNs() const noexcept { return overhead_ns_; }

private:
    TickClock() {
        // Calibrate over ~20 ms; long enough that steady_clock's own
        // granularity is negligible.
        const std::uint64_t ns0 = clock::steadyNs();
        const std::uint64_t t0  = clock::ticks();
        std::uint64_t       ns1 = ns0;
        while (ns1 - ns0 < 20'000'000) ns1 = clock::steadyNs();
        const std::uint64_t t1 = clock::ticks();
        ticks_per_ns_ = static_cast<double>(t1 - t0) / static_cast<double>(ns1 - ns0);
        if (ticks_per_ns_ <= 0) ticks_per_ns_ = 1;

        constexpr int kReads    = 200'000;
        std::uint64_t min_step  = ~std::uint64_t{0};
        std::uint64_t prev      = clock::ticks();
        const std::uint64_t beg = prev;
        for (int i = 0; i < kReads; ++i) {
            const std::uint64_t now = clock::ticks();
            if (now > prev && now - prev < min_step) min_step = now - prev;
            prev = now;
        }
        overhead_ns_   = toNs(prev - beg) / kReads;
        resolution_ns_ = min_step == ~std::uint64_t{0} ? 0.0 : toNs(min_step);
    }

    double ticks_per_ns_{1};
    double resolution_ns_{0};
    double overhead_ns_{0};
};

}  // namespace lob
