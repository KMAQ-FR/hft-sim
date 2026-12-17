// Short-horizon price-forecasting features from the limit order book. Each has published evidence:
//
//  f0  Micro-price deviation  (microprice - mid), ticks.  Stoikov (2018), "The micro-price: a high-frequency
//      estimator of future prices", Quantitative Finance. Size-weighted mid leans toward the thin side.
//  f1  Queue imbalance  (Qbid - Qask)/(Qbid + Qask).  Gould & Bonart (2016), "Queue imbalance as a one-tick-ahead
//      price predictor in a limit order book", Market Microstructure and Liquidity.
//  f2  Order flow imbalance (OFI), time-decayed, normalised by depth.  Cont, Kukanov & Stoikov (2014),
//      "The price impact of order book events", Journal of Financial Econometrics: short-horizon mid changes
//      are close to linear in OFI.
//  f3  Signed trade flow (aggressor buy volume - sell volume), time-decayed, normalised by depth.
//
// The features are combined by an online linear model (forecaster.hpp) that is re-estimated continuously
// on realised future mid changes, so the weights adapt and nothing looks ahead.
#pragma once
#include <cmath>
#include <cstdint>
#include "hft/types.hpp"

namespace hft::engine {

struct Top {                     // consolidated best bid/offer across venues
    Price bid = kNoPrice, ask = kNoPrice;
    Qty bid_qty = 0, ask_qty = 0;
    bool valid() const { return bid != kNoPrice && ask != kNoPrice && ask > bid && bid_qty > 0 && ask_qty > 0; }
    double mid() const { return 0.5 * static_cast<double>(bid + ask); }
    double spread() const { return static_cast<double>(ask - bid); }
};

struct Features {
    static constexpr int N = 4;
    double f[N] = {0, 0, 0, 0};
};

class SignalEngine {
public:
    explicit SignalEngine(double tau_ms = 20.0) : tau_ns_(tau_ms * 1e6) {}

    Features update(const Top& t, int64_t signed_trade_qty, uint64_t now) {
        Features out;
        if (!t.valid()) return last_;
        const double dt = last_ns_ ? static_cast<double>(now - last_ns_) : 0.0;
        const double decay = last_ns_ ? std::exp(-dt / tau_ns_) : 0.0;
        last_ns_ = now;

        // OFI increment e_n (Cont-Kukanov-Stoikov definition, best level only)
        double e = 0.0;
        if (prev_.valid()) {
            if (t.bid >= prev_.bid) e += t.bid_qty;
            if (t.bid <= prev_.bid) e -= prev_.bid_qty;
            if (t.ask <= prev_.ask) e -= t.ask_qty;
            if (t.ask >= prev_.ask) e += prev_.ask_qty;
        }
        prev_ = t;

        const double depth = 0.5 * (t.bid_qty + t.ask_qty);
        depth_ = depth_ == 0.0 ? depth : 0.99 * depth_ + 0.01 * depth;
        ofi_ = ofi_ * decay + e;
        flow_ = flow_ * decay + static_cast<double>(signed_trade_qty);

        const double qb = t.bid_qty, qa = t.ask_qty;
        const double micro = (t.bid * qa + t.ask * qb) / (qa + qb);
        out.f[0] = micro - t.mid();
        out.f[1] = (qb - qa) / (qb + qa);
        out.f[2] = ofi_ / (depth_ + 1.0);
        out.f[3] = flow_ / (depth_ + 1.0);
        last_ = out;
        return out;
    }

private:
    double tau_ns_;
    uint64_t last_ns_ = 0;
    Top prev_;
    double ofi_ = 0, flow_ = 0, depth_ = 0;
    Features last_;
};

} // namespace hft::engine
