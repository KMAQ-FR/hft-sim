// Smart order router. Splits a parent order across venues by *effective* price:
//
//     effective = touch price  +/- taker fee  +/- (one-way latency x latency cost)
//
// The latency term is the economic value of co-location: a quote 150 us away is more likely to be
// gone (or to have been picked off) by the time our order lands, so the router charges for distance.
// Venue latency is learned live from ack round-trip times measured by the OMS.
#pragma once
#include <algorithm>
#include <cstdint>
#include "hft/config.hpp"
#include "hft/types.hpp"

namespace hft::engine {

struct VenueQuote {
    bool   valid = false;
    Price  px = kNoPrice;       // ask (for buys) or bid (for sells)
    Qty    qty = 0;
    double fee_ticks = 0;
    double latency_us = 0;      // estimated one-way latency
};

struct ChildOrder { int venue; Price px; Qty qty; };

class SmartOrderRouter {
public:
    explicit SmartOrderRouter(double latency_cost_ticks_per_us = 0.002) : lat_cost_(latency_cost_ticks_per_us) {}

    // Returns number of child orders written to out[]. `limit` caps how far we will pay.
    int route(Side side, Qty qty, Price limit, const VenueQuote (&q)[kNumVenues], ChildOrder (&out)[kNumVenues]) const {
        int order[kNumVenues];
        for (int i = 0; i < kNumVenues; ++i) order[i] = i;
        std::sort(order, order + kNumVenues, [&](int a, int b) { return better(side, q[a], q[b]); });

        int n = 0;
        Qty remaining = qty;
        for (int k = 0; k < kNumVenues && remaining > 0; ++k) {
            const VenueQuote& v = q[order[k]];
            if (!v.valid) continue;
            if (side == Side::Buy ? v.px > limit : v.px < limit) continue;
            const Qty take = std::min(remaining, v.qty);
            if (take <= 0) continue;
            out[n++] = {order[k], v.px, take};
            remaining -= take;
        }
        if (remaining > 0 && n > 0) out[0].qty += remaining;   // leftover goes to the best venue (IOC: may partially fill)
        return n;
    }

    double effective(Side side, const VenueQuote& v) const {
        const double cost = v.fee_ticks + v.latency_us * lat_cost_;
        return side == Side::Buy ? v.px + cost : v.px - cost;
    }

private:
    bool better(Side side, const VenueQuote& a, const VenueQuote& b) const {
        if (a.valid != b.valid) return a.valid;
        const double ea = effective(side, a), eb = effective(side, b);
        if (ea != eb) return side == Side::Buy ? ea < eb : ea > eb;
        return a.qty > b.qty;
    }
    double lat_cost_;
};

} // namespace hft::engine
