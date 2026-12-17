// Two-tier fixed-bucket latency histogram: O(1) record, no allocation on the hot path.
// Fine tier: 10 ns buckets up to 100 us. Coarse tier: 1 us buckets up to 10 ms. Beyond that: overflow.
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <algorithm>

namespace hft {

class LatencyHistogram {
public:
    static constexpr uint64_t kFineNs = 10, kFineMax = 100'000;          // 10 ns x 10,000
    static constexpr uint64_t kCoarseNs = 1'000, kCoarseMax = 10'000'000; // 1 us x 10,000

    void record(uint64_t ns) noexcept {
        ++count_;
        max_ = std::max(max_, ns);
        min_ = std::min(min_, ns);
        if (ns < kFineMax) ++fine_[ns / kFineNs];
        else if (ns < kCoarseMax) ++coarse_[ns / kCoarseNs];
        else ++overflow_;
    }

    uint64_t percentile(double p) const {
        if (count_ == 0) return 0;
        const uint64_t target = static_cast<uint64_t>(p / 100.0 * static_cast<double>(count_));
        uint64_t seen = 0;
        for (size_t i = 0; i < fine_.size(); ++i)   { seen += fine_[i];   if (seen > target) return (i + 1) * kFineNs; }
        for (size_t i = 0; i < coarse_.size(); ++i) { seen += coarse_[i]; if (seen > target) return (i + 1) * kCoarseNs; }
        return max_;
    }

    void print(const char* label) const {
        if (count_ == 0) { std::printf("  %-30s (no samples)\n", label); return; }
        auto us = [](uint64_t ns) { return static_cast<double>(ns) / 1000.0; };
        std::printf("  %-30s n=%-8llu min=%8.2fus p50=%8.2fus p90=%8.2fus p99=%8.2fus p99.9=%8.2fus max=%9.2fus\n",
                    label, static_cast<unsigned long long>(count_), us(min_), us(percentile(50)),
                    us(percentile(90)), us(percentile(99)), us(percentile(99.9)), us(max_));
    }

    uint64_t count() const { return count_; }

private:
    std::array<uint64_t, kFineMax / kFineNs> fine_{};
    std::array<uint64_t, kCoarseMax / kCoarseNs> coarse_{};
    uint64_t overflow_ = 0, count_ = 0, max_ = 0, min_ = UINT64_MAX;
};

} // namespace hft
