// Order management system: order state machine, positions, P&L, venue latency estimates,
// and the audit trail. Every state transition is written to the shared-memory log ring; the
// separate oms_logger process persists it, so logging never blocks the trading thread.
//
//   NEW_SENT --ack--> WORKING --fill--> PARTIAL --fill--> FILLED
//        \                 \---cancel/IOC expiry--> CANCELLED
//         \--reject--> REJECTED
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include "hft/config.hpp"
#include "hft/latency.hpp"
#include "hft/oms_log.hpp"
#include "hft/sys.hpp"
#include "events.hpp"

namespace hft::engine {

enum OrdState : uint8_t { OS_FREE = 0, OS_SENT, OS_WORKING, OS_PARTIAL, OS_FILLED, OS_CANCELLED, OS_REJECTED };

struct OmsOrder {
    uint64_t cl_ord_id;
    int      venue;
    Side     side;
    Price    px;
    Qty      qty;
    Qty      filled;
    OrdState state;
    bool     passive;      // resting (maker) order vs IOC (taker)
    uint64_t sent_ns;
};

class Oms {
public:
    explicit Oms(LogShm* log) : log_(log) {}

    uint64_t next_id() { return ++last_id_; }

    void on_sent(uint64_t cl, int venue, Side s, Price px, Qty qty, uint64_t now, uint64_t tick_to_trade_ns, double mid,
                 bool passive = false) {
        OmsOrder& o = slot(cl);
        o = OmsOrder{cl, venue, s, px, qty, 0, OS_SENT, passive, now};
        ++open_;
        (s == Side::Buy ? working_buy_ : working_sell_) += qty;
        ++sent_[venue];
        LogRecord r = base(LOG_NEW_SENT, venue, s, cl, px, qty, now, mid);
        r.latency_ns = tick_to_trade_ns;
        log(r);
    }

    void on_risk_reject(uint8_t reason, Side s, Price px, Qty qty, uint64_t now, double mid) {
        ++risk_rejects_[reason];
        LogRecord r = base(LOG_RISK_REJECT, 255, s, 0, px, qty, now, mid);
        r.reason = reason;
        log(r);
    }

    void on_exec(const Event& e, uint64_t now, double mid) {
        OmsOrder& o = slot(e.id);
        if (o.cl_ord_id != e.id || o.state == OS_FREE) { ++unknown_; return; }
        if (o.state == OS_FILLED || o.state == OS_CANCELLED || o.state == OS_REJECTED) return;   // already terminal
        const Side s = o.side;
        switch (e.exec_type) {
            case 'A': {
                const uint64_t rtt = now - o.sent_ns;
                ack_rtt_[o.venue].record(rtt);
                const double one_way_us = rtt / 2000.0;
                lat_us_[o.venue] = lat_us_[o.venue] == 0 ? one_way_us : 0.9 * lat_us_[o.venue] + 0.1 * one_way_us;
                if (o.state == OS_SENT) o.state = OS_WORKING;
                LogRecord r = base(LOG_ACK, o.venue, s, o.cl_ord_id, o.px, o.qty, now, mid);
                r.latency_ns = rtt;
                log(r);
                break;
            }
            case 'F': {
                const Qty q = e.bid_qty;
                const Price px = e.bid_px;
                o.filled += q;
                o.state = o.filled >= o.qty ? OS_FILLED : OS_PARTIAL;
                (s == Side::Buy ? working_buy_ : working_sell_) -= q;
                position_ += sign(s) * q;
                cash_ -= sign(s) * static_cast<double>(q) * px;
                fees_ += q * (o.passive ? kVenues[o.venue].maker_fee_ticks : kVenues[o.venue].taker_fee_ticks);
                (o.passive ? passive_qty_ : aggressive_qty_) += q;
                ++fills_[o.venue];
                filled_qty_[o.venue] += q;
                log(base(LOG_FILL, o.venue, s, o.cl_ord_id, px, q, now, mid));
                if (o.state == OS_FILLED) close(o);
                break;
            }
            case 'X':
                log(base(LOG_CANCELLED, o.venue, s, o.cl_ord_id, o.px, o.qty - o.filled, now, mid));
                o.state = OS_CANCELLED;
                close(o);
                break;
            case 'R':
                ++exch_rejects_;
                log(base(LOG_EXCH_REJECT, o.venue, s, o.cl_ord_id, o.px, o.qty, now, mid));
                o.state = OS_REJECTED;
                close(o);
                break;
        }
    }

    void on_cancel_sent(uint64_t cl, uint64_t now, double mid) {
        const OmsOrder& o = slot(cl);
        ++cancels_sent_;
        log(base(LOG_CANCEL_SENT, o.venue, o.side, cl, o.px, o.qty - o.filled, now, mid));
    }

    bool is_open(uint64_t cl) const {
        const OmsOrder& o = orders_[cl & (kSlots - 1)];
        return cl != 0 && o.cl_ord_id == cl && (o.state == OS_SENT || o.state == OS_WORKING || o.state == OS_PARTIAL);
    }

    void log_signal(const double (&f)[4], double forecast, double mid, uint64_t now) {
        LogRecord r = base(LOG_SIGNAL, 255, Side::Buy, 0, 0, 0, now, mid);
        for (int i = 0; i < 4; ++i) r.f[i] = f[i];
        r.forecast = forecast;
        log(r);
    }

    // P&L in currency: cash + inventory marked at mid - fees.
    double pnl(double mid) const { return (cash_ + position_ * mid - fees_) * kTickSize; }
    int64_t position() const { return position_; }
    int64_t working_buy() const { return working_buy_; }
    int64_t working_sell() const { return working_sell_; }
    int open_orders() const { return open_; }
    double venue_latency_us(int v) const { return lat_us_[v]; }

    void print(double mid) const {
        std::printf("\nOMS\n");
        for (int v = 0; v < kNumVenues; ++v) {
            std::printf("  %-8s child orders=%-6llu fills=%-6llu filled qty=%-8lld est one-way latency=%.1fus\n",
                        kVenues[v].name, (unsigned long long)sent_[v], (unsigned long long)fills_[v],
                        (long long)filled_qty_[v], lat_us_[v]);
            ack_rtt_[v].print((std::string("  ack round-trip ") + kVenues[v].name).c_str());
        }
        std::printf("  filled as maker=%lld  as taker=%lld  cancels sent=%llu\n", (long long)passive_qty_,
                    (long long)aggressive_qty_, (unsigned long long)cancels_sent_);
        std::printf("  position=%lld  P&L=%.2f (fees %.2f)  exchange rejects=%llu  unknown execs=%llu  log drops=%llu\n",
                    (long long)position_, pnl(mid), fees_ * kTickSize, (unsigned long long)exch_rejects_,
                    (unsigned long long)unknown_, log_ ? (unsigned long long)log_->dropped.load() : 0ULL);
    }
    const uint64_t* risk_rejects() const { return risk_rejects_; }

private:
    OmsOrder& slot(uint64_t cl) { return orders_[cl & (kSlots - 1)]; }   // ids are sequential: direct index, no hashing
    void close(OmsOrder& o) {
        const Qty open_qty = o.qty - o.filled;
        if (open_qty > 0) (o.side == Side::Buy ? working_buy_ : working_sell_) -= open_qty;
        --open_;
    }
    LogRecord base(uint8_t type, int venue, Side s, uint64_t cl, Price px, Qty q, uint64_t now, double mid) const {
        LogRecord r{};
        r.ts_ns = now; r.type = type; r.venue = static_cast<uint8_t>(venue); r.side = static_cast<uint8_t>(s);
        r.cl_ord_id = cl; r.price = px; r.qty = q; r.position = position_; r.pnl = pnl(mid); r.mid = mid;
        return r;
    }
    void log(const LogRecord& r) {
        if (log_ && !log_->ring.try_push(r)) log_->dropped.fetch_add(1, std::memory_order_relaxed);   // never block
    }

    static constexpr size_t kSlots = 4096;
    LogShm* log_;
    std::array<OmsOrder, kSlots> orders_{};
    uint64_t last_id_ = 0;
    int open_ = 0;
    int64_t position_ = 0, working_buy_ = 0, working_sell_ = 0;
    double cash_ = 0, fees_ = 0;
    double lat_us_[kNumVenues] = {};
    LatencyHistogram ack_rtt_[kNumVenues];
    uint64_t sent_[kNumVenues] = {}, fills_[kNumVenues] = {};
    int64_t filled_qty_[kNumVenues] = {};
    uint64_t exch_rejects_ = 0, unknown_ = 0, cancels_sent_ = 0;
    int64_t passive_qty_ = 0, aggressive_qty_ = 0;
    uint64_t risk_rejects_[16] = {};
};

} // namespace hft::engine
