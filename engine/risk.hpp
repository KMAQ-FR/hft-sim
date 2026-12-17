// Pre-trade risk gate. Every child order passes through check() on the strategy thread before it
// can reach a socket. All checks are O(1), branch-light and allocation-free.
#pragma once
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include "hft/types.hpp"

namespace hft::engine {

enum RiskReason : uint8_t {
    RISK_OK = 0,
    RISK_MAX_ORDER_QTY,
    RISK_MAX_POSITION,
    RISK_MAX_NOTIONAL,
    RISK_PRICE_COLLAR,
    RISK_RATE_LIMIT,
    RISK_MAX_OPEN_ORDERS,
    RISK_STALE_DATA,
    RISK_KILL_SWITCH,
    RISK_NUM_REASONS
};

inline const char* risk_reason_name(uint8_t r) {
    static const char* names[] = {"ok", "max_order_qty", "max_position", "max_notional", "price_collar",
                                  "rate_limit", "max_open_orders", "stale_data", "kill_switch"};
    return r < RISK_NUM_REASONS ? names[r] : "?";
}

struct RiskLimits {
    Qty      max_order_qty     = 500;
    int64_t  max_position      = 1000;          // shares, absolute, including working orders
    double   max_notional      = 1'000'000.0;   // currency units per order
    double   collar_ticks      = 10.0;          // |order px - mid| must be within this
    double   max_orders_per_s  = 200.0;         // token bucket refill rate
    double   burst             = 20.0;          // token bucket depth
    int      max_open_orders   = 4;
    uint64_t max_data_age_ns   = 100'000'000;   // 100 ms
    double   max_loss          = 5'000.0;       // currency; breach engages the kill switch
};

class RiskManager {
public:
    explicit RiskManager(const RiskLimits& l) : lim_(l), tokens_(l.burst) {}

    // reduces = order only shrinks the absolute position (allowed even when the kill switch is on).
    RiskReason check(Side side, Qty qty, Price px, int64_t position, int64_t working_buy, int64_t working_sell,
                     int open_orders, double mid, uint64_t data_age_ns, double pnl, uint64_t now) {
        if (pnl < -lim_.max_loss && !kill_.load(std::memory_order_relaxed)) kill_.store(true);
        const bool reduces = (side == Side::Sell && position > 0 && qty <= position) ||
                             (side == Side::Buy && position < 0 && qty <= -position);
        if (kill_.load(std::memory_order_relaxed) && !reduces) return RISK_KILL_SWITCH;
        if (qty <= 0 || qty > lim_.max_order_qty) return RISK_MAX_ORDER_QTY;
        const int64_t worst = side == Side::Buy ? position + working_buy + qty : position - working_sell - qty;
        if (std::llabs(worst) > lim_.max_position) return RISK_MAX_POSITION;
        if (static_cast<double>(qty) * px * kTickSize > lim_.max_notional) return RISK_MAX_NOTIONAL;
        if (std::fabs(static_cast<double>(px) - mid) > lim_.collar_ticks) return RISK_PRICE_COLLAR;
        if (open_orders >= lim_.max_open_orders) return RISK_MAX_OPEN_ORDERS;
        if (data_age_ns > lim_.max_data_age_ns) return RISK_STALE_DATA;
        refill(now);
        if (tokens_ < 1.0) return RISK_RATE_LIMIT;
        tokens_ -= 1.0;
        return RISK_OK;
    }

    void engage_kill_switch() { kill_.store(true); }
    bool killed() const { return kill_.load(std::memory_order_relaxed); }
    const RiskLimits& limits() const { return lim_; }

private:
    void refill(uint64_t now) {
        if (last_ns_) tokens_ = std::min(lim_.burst, tokens_ + (now - last_ns_) * 1e-9 * lim_.max_orders_per_s);
        last_ns_ = now;
    }
    RiskLimits lim_;
    double tokens_;
    uint64_t last_ns_ = 0;
    std::atomic<bool> kill_{false};
};

} // namespace hft::engine
