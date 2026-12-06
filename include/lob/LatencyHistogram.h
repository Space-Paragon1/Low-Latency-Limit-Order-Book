#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace lob {

// Fixed-memory log-linear histogram of non-negative values (e.g. nanoseconds),
// in the spirit of HdrHistogram.  Values are grouped by their highest set bit
// into "octaves", each split into 32 linear sub-buckets, so any recorded value
// is reported within ~3% of its true value.  Recording is a couple of
// instructions and never allocates, so it can sit on a hot path.
class LatencyHistogram {
public:
    static constexpr unsigned kSubBits = 5;   // 32 sub-buckets per octave
    static constexpr unsigned kSub     = 1U << kSubBits;
    static constexpr unsigned kOctaves = 64 - kSubBits + 1;

    void record(std::uint64_t v) noexcept {
        ++counts_[index(v)];
        ++total_;
        min_ = std::min(min_, v);
        max_ = std::max(max_, v);
        sum_ += static_cast<double>(v);
    }

    void merge(const LatencyHistogram& o) noexcept {
        for (std::size_t i = 0; i < counts_.size(); ++i) counts_[i] += o.counts_[i];
        total_ += o.total_;
        min_ = std::min(min_, o.min_);
        max_ = std::max(max_, o.max_);
        sum_ += o.sum_;
    }

    void reset() noexcept { *this = LatencyHistogram{}; }

    [[nodiscard]] std::uint64_t count() const noexcept { return total_; }
    [[nodiscard]] std::uint64_t min()   const noexcept { return total_ ? min_ : 0; }
    [[nodiscard]] std::uint64_t max()   const noexcept { return max_; }
    [[nodiscard]] double        mean()  const noexcept {
        return total_ ? sum_ / static_cast<double>(total_) : 0.0;
    }

    // Value at percentile p (0..100): the upper edge of the bucket holding the
    // ceil(p% * count)-th smallest value, clamped to the observed max.
    [[nodiscard]] std::uint64_t percentile(double p) const noexcept {
        if (total_ == 0) return 0;
        auto rank = static_cast<std::uint64_t>(p / 100.0 * static_cast<double>(total_) + 0.999999);
        rank      = std::clamp<std::uint64_t>(rank, 1, total_);
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            seen += counts_[i];
            if (seen >= rank) return std::min(upperEdge(i), max_);
        }
        return max_;
    }

private:
    static std::size_t index(std::uint64_t v) noexcept {
        if (v < kSub) return static_cast<std::size_t>(v);   // octave 0 is exact
        const auto     msb   = static_cast<unsigned>(63 - clz(v));   // >= kSubBits here
        const unsigned shift = msb - kSubBits;
        const auto sub  = static_cast<std::size_t>((v >> shift) & (kSub - 1));
        return static_cast<std::size_t>(shift + 1) * kSub + sub;
    }

    static std::uint64_t upperEdge(std::size_t i) noexcept {
        const std::size_t octave = i / kSub;
        const std::uint64_t sub  = i % kSub;
        if (octave == 0) return sub;
        const auto shift = static_cast<unsigned>(octave - 1);
        const std::uint64_t base = (std::uint64_t{kSub} | sub) << shift;
        return base + ((std::uint64_t{1} << shift) - 1);
    }

    static int clz(std::uint64_t v) noexcept {
#if defined(__GNUC__) || defined(__clang__)
        return __builtin_clzll(v);
#else
        int n = 0;
        for (std::uint64_t bit = std::uint64_t{1} << 63; (v & bit) == 0; bit >>= 1) ++n;
        return n;
#endif
    }

    std::array<std::uint64_t, static_cast<std::size_t>(kOctaves) * kSub> counts_{};
    std::uint64_t total_{0};
    std::uint64_t min_{~std::uint64_t{0}};
    std::uint64_t max_{0};
    double        sum_{0};
};

}  // namespace lob
