// Online forecaster: recursive least squares (RLS) with exponential forgetting.
//
// Target  y = mid(t + H) - mid(t)   (ticks), H = forecast horizon (default 50 ms).
// Model   y ~ w . [1, f0, f1, f2, f3]
//
// A feature snapshot is stored every `sample_ns`. Only once its horizon has fully elapsed is the
// realised y known; at that moment (and not before) the pair is used to update w. Predictions are
// therefore strictly out-of-sample, and the running information coefficient (corr(pred, realised))
// and hit rate printed at shutdown are honest walk-forward statistics.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>
#include "signals.hpp"

namespace hft::engine {

class Forecaster {
public:
    static constexpr int D = Features::N + 1;   // + intercept

    Forecaster(uint64_t horizon_ns, uint64_t sample_ns, double lambda = 0.9995)
        : horizon_ns_(horizon_ns), sample_ns_(sample_ns), lambda_(lambda) {
        for (int i = 0; i < D; ++i) for (int j = 0; j < D; ++j) P_[i][j] = (i == j) ? 100.0 : 0.0;
    }

    double predict(const Features& f) const {
        auto x = vec(f);
        double y = 0;
        for (int i = 0; i < D; ++i) y += w_[i] * x[i];
        return y;
    }

    // Optional: every out-of-sample (prediction, realised) pair is also appended here, so offline tools
    // (replay/) can compute deciles, per-feature ICs and spread-adjusted P&L. Unused by the live engine.
    struct Scored { double pred, y, aux; std::array<double, Features::N + 1> x; };
    std::vector<Scored>* sink = nullptr;

    // Call on every book update. Learns from matured samples, stores a new sample on schedule.
    // `aux` is carried with the sample into the sink (the replay stores the spread at sample time).
    void observe(const Features& f, double mid, uint64_t now, double aux = 0.0) {
        while (count_ > 0) {
            Sample& s = buf_[head_];
            if (now < s.t + horizon_ns_) break;
            const double y = mid - s.mid;
            if (updates_ >= kWarmup) {                   // out-of-sample scoring
                score(s.pred, y);
                if (sink) sink->push_back({s.pred, y, s.aux, s.x});
            }
            rls_update(s.x, y);
            head_ = (head_ + 1) & (kCap - 1);
            --count_;
        }
        if (now - last_sample_ >= sample_ns_ && count_ < kCap) {
            Sample& s = buf_[(head_ + count_) & (kCap - 1)];
            s.t = now; s.mid = mid; s.x = vec(f); s.pred = predict(f); s.aux = aux;
            ++count_;
            last_sample_ = now;
        }
    }

    bool ready() const { return updates_ >= kWarmup; }
    uint64_t updates() const { return updates_; }
    const std::array<double, D>& weights() const { return w_; }

    double ic() const {
        if (n_ < 10) return 0;
        const double mp = sp_ / n_, my = sy_ / n_;
        const double cov = spy_ / n_ - mp * my;
        const double vp = spp_ / n_ - mp * mp, vy = syy_ / n_ - my * my;
        return (vp > 0 && vy > 0) ? cov / std::sqrt(vp * vy) : 0;
    }
    double hit_rate() const { return hits_ + misses_ ? static_cast<double>(hits_) / (hits_ + misses_) : 0; }
    uint64_t scored() const { return n_; }

    static constexpr uint64_t kWarmup = 2000;

private:
    struct Sample { uint64_t t; double mid; std::array<double, D> x; double pred; double aux; };
    static constexpr size_t kCap = 1024;

    static std::array<double, D> vec(const Features& f) {
        std::array<double, D> x{};
        x[0] = 1.0;
        for (int i = 0; i < Features::N; ++i) x[i + 1] = f.f[i];
        return x;
    }

    void rls_update(const std::array<double, D>& x, double y) {
        double Px[D] = {};
        for (int i = 0; i < D; ++i) for (int j = 0; j < D; ++j) Px[i] += P_[i][j] * x[j];
        double denom = lambda_;
        for (int i = 0; i < D; ++i) denom += x[i] * Px[i];
        double k[D];
        for (int i = 0; i < D; ++i) k[i] = Px[i] / denom;
        double err = y;
        for (int i = 0; i < D; ++i) err -= w_[i] * x[i];
        for (int i = 0; i < D; ++i) w_[i] += k[i] * err;
        for (int i = 0; i < D; ++i)
            for (int j = 0; j < D; ++j) P_[i][j] = (P_[i][j] - k[i] * Px[j]) / lambda_;
        // Numerical hygiene: classic RLS drifts asymmetric / indefinite over millions of updates.
        double trace = 0;
        for (int i = 0; i < D; ++i) {
            for (int j = i + 1; j < D; ++j) P_[i][j] = P_[j][i] = 0.5 * (P_[i][j] + P_[j][i]);
            trace += P_[i][i];
        }
        if (!(trace < 1e4) || !std::isfinite(trace)) {          // covariance wind-up: re-seed, keep weights
            for (int i = 0; i < D; ++i) for (int j = 0; j < D; ++j) P_[i][j] = (i == j) ? 1.0 : 0.0;
        }
        ++updates_;
    }

    void score(double p, double y) {
        ++n_; sp_ += p; sy_ += y; spy_ += p * y; spp_ += p * p; syy_ += y * y;
        if (std::fabs(p) > 0.25 && y != 0.0) ((p > 0) == (y > 0) ? hits_ : misses_)++;
    }

    uint64_t horizon_ns_, sample_ns_;
    double lambda_;
    std::array<double, D> w_{};
    double P_[D][D];
    std::array<Sample, kCap> buf_{};
    size_t head_ = 0, count_ = 0;
    uint64_t last_sample_ = 0, updates_ = 0;
    double n_ = 0, sp_ = 0, sy_ = 0, spy_ = 0, spp_ = 0, syy_ = 0;
    uint64_t hits_ = 0, misses_ = 0;
};

} // namespace hft::engine
