#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

// Minimal logarithmic-bin latency histogram.
// Real shops use HdrHistogram; this is enough to expose tail behavior.

namespace vpin {

template <std::size_t Buckets = 64>
class HdrLite {
public:
    void record(std::uint64_t value_ns) noexcept {
        if (value_ns == 0) value_ns = 1;
        const auto idx = bucket_for(value_ns);
        ++counts_[idx];
        ++count_;
        sum_ += value_ns;
        if (value_ns > max_) max_ = value_ns;
    }

    std::uint64_t count() const noexcept { return count_; }
    std::uint64_t max()   const noexcept { return max_; }
    double        mean()  const noexcept { return count_ ? double(sum_) / double(count_) : 0.0; }

    std::uint64_t percentile(double p) const noexcept {
        if (count_ == 0) return 0;
        const auto target = static_cast<std::uint64_t>(p * count_);
        std::uint64_t cum = 0;
        for (std::size_t i = 0; i < Buckets; ++i) {
            cum += counts_[i];
            if (cum >= target) return upper_bound_for(i);
        }
        return max_;
    }

    void dump(const char* label) const noexcept {
        std::printf("%-20s n=%-8lu mean=%-8.0f p50=%-8lu p99=%-8lu p999=%-8lu max=%lu (ns)\n",
                    label, (unsigned long)count_, mean(),
                    (unsigned long)percentile(0.50),
                    (unsigned long)percentile(0.99),
                    (unsigned long)percentile(0.999),
                    (unsigned long)max_);
    }

private:
    static std::size_t bucket_for(std::uint64_t v) noexcept {
        // log2-style bucketing.
        std::size_t b = 0;
        while (v > 1 && b + 1 < Buckets) { v >>= 1; ++b; }
        return b;
    }
    static std::uint64_t upper_bound_for(std::size_t b) noexcept {
        return std::uint64_t{1} << b;
    }

    std::array<std::uint64_t, Buckets> counts_{};
    std::uint64_t count_{0};
    std::uint64_t sum_{0};
    std::uint64_t max_{0};
};

} // namespace vpin
