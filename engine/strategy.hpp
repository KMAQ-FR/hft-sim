// Strategy thread logic: consolidate venues -> features -> forecast -> decide -> SOR -> risk -> send.
//
// Two modes, both driven by the same forecast:
//
// MAKER (default) - signal-protected market making, how HFT firms mostly monetise short-term signals:
//   quote passively at the best bid and offer to earn the spread, and use the forecast to PULL the quote
//   that is about to be run over (buy quote when the forecast turns down, sell quote when it turns up).
//   Inventory skews quoting; a strong adverse forecast or a stale position is flattened with an IOC.
//   Speed matters here mostly for cancels: a co-located venue lets you pull before you are picked off.
//
// TAKER - cross the spread when the predicted move beats the cost of crossing:
//   BUY  when forecast >  entry threshold + (ask - mid) + fee,  SELL symmetric;
//   exit when the forecast no longer supports the position, or after max_hold.
//
// Neither trades until the forecaster has warmed up on live data.
#pragma once
#include <arpa/inet.h>
#include <sys/socket.h>
#include <cstdio>
#include "hft/config.hpp"
#include "hft/latency.hpp"
#include "hft/protocol.hpp"
#include "hft/sys.hpp"
#include "events.hpp"
#include "forecaster.hpp"
#include "oms.hpp"
#include "risk.hpp"
#include "signals.hpp"
#include "sor.hpp"

namespace hft::engine {

struct StrategyParams {
    bool     trade = true;
    double   entry_ticks = 0.6;             // required edge beyond crossing cost
    double   exit_ticks = 0.0;
    Qty      clip = 100;                    // shares per parent order
    uint64_t max_hold_ns = 300'000'000;     // 300 ms
    uint64_t cooldown_ns = 5'000'000;       // 5 ms between order waves
    uint64_t horizon_ns = 50'000'000;       // forecast horizon 50 ms
    uint64_t sample_ns = 1'000'000;         // forecaster sampling 1 ms
    uint64_t signal_log_ns = 5'000'000;     // research log sampling 5 ms
    double   latency_cost = 0.002;          // ticks per us of one-way latency (SOR)
    // maker mode
    bool     maker = true;
    double   pull_ticks = 0.15;             // pull the bid if forecast < -pull, the ask if forecast > +pull
    double   skew_ticks = 0.10;             // extra forecast needed to add to an existing position
    double   stop_ticks = 0.60;             // forecast this far against inventory -> flatten aggressively
    uint64_t requote_ns = 2'000'000;        // min time between posting new quotes on a side
    int      maker_venue = -1;              // -1 = auto (best price, then lowest latency)
};

struct OrderSender {
    int fd = -1;
    sockaddr_in venue_addr[kNumVenues]{};
    void send(int venue, const wire::OrderMsg& m) const {
        ::sendto(fd, &m, sizeof(m), 0, reinterpret_cast<const sockaddr*>(&venue_addr[venue]), sizeof(sockaddr_in));
    }
};

class Strategy {
public:
    Strategy(const StrategyParams& p, RiskManager& risk, Oms& oms, const OrderSender& tx)
        : p_(p), risk_(risk), oms_(oms), tx_(tx), fc_(p.horizon_ns, p.sample_ns), sor_(p.latency_cost) {}

    void on_event(const Event& e, uint64_t now) {
        if (e.kind == EV_EXEC) {
            const int64_t before = oms_.position();
            oms_.on_exec(e, now, last_mid_);
            if (before == 0 && oms_.position() != 0) entry_ns_ = now;
            return;
        }
        VenueTop& vt = tops_[e.venue];
        vt.stale = e.stale;
        vt.last_ns = now;
        if (!e.stale) { vt.bid = e.bid_px; vt.ask = e.ask_px; vt.bid_qty = e.bid_qty; vt.ask_qty = e.ask_qty; }
        ++book_events_;

        const Top top = consolidated();
        if (!top.valid()) return;
        const Features f = sig_.update(top, e.trade_flow, now);
        const double mid = top.mid();
        last_mid_ = mid;
        fc_.observe(f, mid, now);
        const double pred = fc_.predict(f);

        if (now - last_sig_log_ >= p_.signal_log_ns) {
            oms_.log_signal(f.f, fc_.ready() ? pred : 0.0, mid, now);
            last_sig_log_ = now;
        }
        decide(top, pred, e.rx_ns, now);
        decide_ns_.record(now_ns() - now);
    }

    void print_status(uint64_t now) const {
        (void)now;
        std::printf("[engine] book_events=%llu  forecaster updates=%llu ic=%.3f hit=%.1f%%  pos=%lld  pnl=%.2f%s\n",
                    (unsigned long long)book_events_, (unsigned long long)fc_.updates(), fc_.ic(), 100 * fc_.hit_rate(),
                    (long long)oms_.position(), oms_.pnl(last_mid_), risk_.killed() ? "  [KILL SWITCH]" : "");
        std::fflush(stdout);
    }

    void print_report() const {
        std::printf("\nLATENCY\n");
        t2t_.print("tick-to-trade (rx->send)");
        decide_ns_.print("strategy compute per event");
        std::printf("\nSTRATEGY  mode=%s\n", p_.maker ? "maker (signal-protected quoting)" : "taker (cross when edge > cost)");
        std::printf("\nFORECAST (walk-forward, out-of-sample)\n");
        std::printf("  horizon=%.0fms  samples scored=%llu  IC(pred,realised)=%.3f  hit rate(|pred|>0.25)=%.1f%%\n",
                    p_.horizon_ns / 1e6, (unsigned long long)fc_.scored(), fc_.ic(), 100 * fc_.hit_rate());
        const auto& w = fc_.weights();
        std::printf("  weights: bias=%.3f microprice=%.3f imbalance=%.3f ofi=%.3f tradeflow=%.3f\n", w[0], w[1], w[2], w[3], w[4]);
        std::printf("\nRISK\n");
        const uint64_t* rr = oms_.risk_rejects();
        bool any = false;
        for (int i = 1; i < RISK_NUM_REASONS; ++i)
            if (rr[i]) { std::printf("  rejected %-16s %llu\n", risk_reason_name(i), (unsigned long long)rr[i]); any = true; }
        if (!any) std::printf("  no pre-trade rejections\n");
        std::printf("  kill switch: %s\n", risk_.killed() ? "ENGAGED" : "off");
        oms_.print(last_mid_);
    }

private:
    struct VenueTop {
        Price bid = kNoPrice, ask = kNoPrice;
        Qty bid_qty = 0, ask_qty = 0;
        uint8_t stale = 1;
        uint64_t last_ns = 0;
        bool usable() const { return !stale && bid != kNoPrice && ask != kNoPrice; }
    };

    Top consolidated() const {
        Top t;
        for (const auto& v : tops_) {
            if (!v.usable()) continue;
            if (t.bid == kNoPrice || v.bid > t.bid) { t.bid = v.bid; t.bid_qty = v.bid_qty; }
            else if (v.bid == t.bid) t.bid_qty += v.bid_qty;
            if (t.ask == kNoPrice || v.ask < t.ask) { t.ask = v.ask; t.ask_qty = v.ask_qty; }
            else if (v.ask == t.ask) t.ask_qty += v.ask_qty;
        }
        return t;
    }

    void decide(const Top& top, double pred, uint64_t rx_ns, uint64_t now) {
        if (!p_.trade || !fc_.ready()) return;
        if (p_.maker) maker(top, pred, rx_ns, now);
        else taker(top, pred, rx_ns, now);
    }

    // ---------------- maker mode ----------------
    struct Quote { uint64_t cl = 0; Price px = kNoPrice; int venue = 0; bool cancel_sent = false; uint64_t posted_ns = 0; };

    void maker(const Top& top, double pred, uint64_t rx_ns, uint64_t now) {
        const int64_t pos = oms_.position();
        const int64_t max_pos = risk_.limits().max_position;
        const double mid = top.mid();

        const bool stale_inventory = pos != 0 && now - entry_ns_ > p_.max_hold_ns;
        const bool against = (pos > 0 && pred < -p_.stop_ticks) || (pos < 0 && pred > p_.stop_ticks);
        if (stale_inventory || against) {                       // risk-off: pull quotes, then cross to flatten
            manage(Side::Buy, false, top.bid, mid, rx_ns, now);
            manage(Side::Sell, false, top.ask, mid, rx_ns, now);
            if (oms_.open_orders() == 0 && now - last_order_ns_ >= p_.cooldown_ns) {
                if (pos > 0) send_parent(Side::Sell, flatten_qty(pos), top.bid - 1, mid, rx_ns, now);
                else         send_parent(Side::Buy, flatten_qty(pos), top.ask + 1, mid, rx_ns, now);
            }
            return;
        }
        const bool want_bid = pos + p_.clip <= max_pos && pred > -p_.pull_ticks + (pos > 0 ? p_.skew_ticks : 0.0);
        const bool want_ask = pos - p_.clip >= -max_pos && pred < p_.pull_ticks - (pos < 0 ? p_.skew_ticks : 0.0);
        manage(Side::Buy, want_bid, top.bid, mid, rx_ns, now);
        manage(Side::Sell, want_ask, top.ask, mid, rx_ns, now);
    }

    void manage(Side side, bool want, Price touch, double mid, uint64_t rx_ns, uint64_t now) {
        Quote& q = quotes_[static_cast<int>(side)];
        if (q.cl && !oms_.is_open(q.cl)) { const uint64_t t = q.posted_ns; q = Quote{}; q.posted_ns = t; }   // filled/cancelled
        if (q.cl) {
            if (!q.cancel_sent && (!want || q.px != touch)) {            // forecast flipped or touch moved: pull
                wire::OrderMsg m{};
                m.type = 'C'; m.side = static_cast<uint8_t>(side); m.cl_ord_id = q.cl; m.price = q.px; m.send_ns = now_ns();
                tx_.send(q.venue, m);
                oms_.on_cancel_sent(q.cl, now, mid);
                q.cancel_sent = true;
            }
            return;
        }
        if (!want || now - q.posted_ns < p_.requote_ns) return;
        const int v = pick_passive_venue(side, touch);
        if (v < 0) return;
        const Qty qty = p_.clip;
        const RiskReason r = risk_.check(side, qty, touch, oms_.position(), oms_.working_buy(), oms_.working_sell(),
                                         oms_.open_orders(), mid, now - tops_[v].last_ns, oms_.pnl(mid), now);
        if (r != RISK_OK) { oms_.on_risk_reject(r, side, touch, qty, now, mid); q.posted_ns = now; return; }
        wire::OrderMsg m{};
        m.type = 'N'; m.side = static_cast<uint8_t>(side); m.tif = wire::DAY;
        m.qty = qty; m.price = touch; m.cl_ord_id = oms_.next_id();
        const uint64_t t_send = now_ns();
        m.send_ns = t_send;
        tx_.send(v, m);
        t2t_.record(t_send - rx_ns);
        oms_.on_sent(m.cl_ord_id, v, side, touch, qty, t_send, t_send - rx_ns, mid, /*passive=*/true);
        q = Quote{m.cl_ord_id, touch, v, false, now};
    }

    Qty flatten_qty(int64_t pos) const {     // flatten in clips no larger than the risk max order size
        return static_cast<Qty>(std::min<int64_t>(std::llabs(pos), risk_.limits().max_order_qty));
    }

    int pick_passive_venue(Side side, Price touch) const {
        if (p_.maker_venue >= 0 && p_.maker_venue < kNumVenues && tops_[p_.maker_venue].usable()) return p_.maker_venue;
        int best = -1;
        for (int v = 0; v < kNumVenues; ++v) {
            if (!tops_[v].usable()) continue;
            const Price px = side == Side::Buy ? tops_[v].bid : tops_[v].ask;
            if (px != touch) continue;
            if (best < 0 || oms_.venue_latency_us(v) < oms_.venue_latency_us(best)) best = v;
        }
        return best;
    }

    // ---------------- taker mode ----------------
    void taker(const Top& top, double pred, uint64_t rx_ns, uint64_t now) {
        if (now - last_order_ns_ < p_.cooldown_ns || oms_.open_orders() > 0) return;
        const int64_t pos = oms_.position();
        const double mid = top.mid();
        const int64_t max_pos = risk_.limits().max_position;

        if (pos > 0 && (pred < p_.exit_ticks || now - entry_ns_ > p_.max_hold_ns)) {
            send_parent(Side::Sell, flatten_qty(pos), top.bid - 1, mid, rx_ns, now);
            return;
        }
        if (pos < 0 && (pred > -p_.exit_ticks || now - entry_ns_ > p_.max_hold_ns)) {
            send_parent(Side::Buy, flatten_qty(pos), top.ask + 1, mid, rx_ns, now);
            return;
        }
        const double fee = kVenues[0].taker_fee_ticks;
        const double buy_cost = (top.ask - mid) + fee, sell_cost = (mid - top.bid) + fee;
        if (pred > p_.entry_ticks + buy_cost && pos + p_.clip <= max_pos)
            send_parent(Side::Buy, p_.clip, top.ask, mid, rx_ns, now);
        else if (pred < -(p_.entry_ticks + sell_cost) && pos - p_.clip >= -max_pos)
            send_parent(Side::Sell, p_.clip, top.bid, mid, rx_ns, now);
    }

    void send_parent(Side side, Qty qty, Price limit, double mid, uint64_t rx_ns, uint64_t now) {
        VenueQuote q[kNumVenues];
        for (int v = 0; v < kNumVenues; ++v) {
            const VenueTop& t = tops_[v];
            q[v].valid = t.usable();
            q[v].px = side == Side::Buy ? t.ask : t.bid;
            q[v].qty = side == Side::Buy ? t.ask_qty : t.bid_qty;
            q[v].fee_ticks = kVenues[v].taker_fee_ticks;
            q[v].latency_us = oms_.venue_latency_us(v);
        }
        ChildOrder kids[kNumVenues];
        const int n = sor_.route(side, qty, limit, q, kids);
        for (int i = 0; i < n; ++i) {
            const ChildOrder& c = kids[i];
            const RiskReason r = risk_.check(side, c.qty, c.px, oms_.position(), oms_.working_buy(), oms_.working_sell(),
                                             oms_.open_orders(), mid, now - tops_[c.venue].last_ns, oms_.pnl(mid), now);
            if (r != RISK_OK) { oms_.on_risk_reject(r, side, c.px, c.qty, now, mid); continue; }
            wire::OrderMsg m{};
            m.type = 'N'; m.side = static_cast<uint8_t>(side); m.tif = wire::IOC;
            m.qty = c.qty; m.price = c.px; m.cl_ord_id = oms_.next_id();
            const uint64_t t_send = now_ns();
            m.send_ns = t_send;
            tx_.send(c.venue, m);                       // <- the "trade" in tick-to-trade
            t2t_.record(t_send - rx_ns);
            oms_.on_sent(m.cl_ord_id, c.venue, side, c.px, c.qty, t_send, t_send - rx_ns, mid);
        }
        last_order_ns_ = now;
    }

    StrategyParams p_;
    RiskManager& risk_;
    Oms& oms_;
    const OrderSender& tx_;
    SignalEngine sig_;
    Forecaster fc_;
    SmartOrderRouter sor_;
    VenueTop tops_[kNumVenues];
    Quote quotes_[2];
    double last_mid_ = 0;
    uint64_t last_sig_log_ = 0, last_order_ns_ = 0, entry_ns_ = 0, book_events_ = 0;
    LatencyHistogram t2t_, decide_ns_;
};

} // namespace hft::engine
