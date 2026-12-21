// Maker (quoting) test on REAL data, with queue position tracked from LOBSTER order IDs.
//
// The question the signal test could not answer: the forecast is real but smaller than the spread, so it loses as a
// taker. Does it make money when used the way the engine's maker mode uses it - quote at the touch, earn the spread,
// and pull the quote that the forecast says is about to be run over?
//
// Queue model. A simulated quote of `clip` shares joins the back of the queue at the best bid / ask. Every order
// already resting there is ahead of it. LOBSTER gives every order an ID, so each later event at that level is exact:
//   - an execution or cancel of an order that was ahead of us moves us up by its size;
//   - an execution of an order that joined AFTER us means the aggressor has already passed our place: we are filled;
//   - a trade at a price worse than ours (through our level) fills us too.
// Two fill rules are reported so the result is a range, not one optimistic number:
//   queue  : the rules above;
//   strict : only trades through our price fill us (the conservative "price must trade through" rule).
// Our orders do not change the real data (the usual small-order assumption), and our quote reaches the exchange,
// or is cancelled, `latency` after the decision; a quote can still be filled while its cancel is in flight.
//
// Usage: maker_replay --messages FILE --checkpoints FILE --name MSFT --out research/replay
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>
#include "hft/config.hpp"
#include "lobster.hpp"
#include "feed_handler.hpp"
#include "forecaster.hpp"
#include "signals.hpp"

using namespace hft;
using namespace hft::engine;
using namespace hft::replay;

namespace {

struct Config {
    std::string label;
    bool strict;          // fill only on trade-through
    double pull;          // pull a quote when the forecast against it exceeds this (ticks); <0 = never pull
    uint64_t latency_ns;
};

struct Quote {
    bool live = false;
    int64_t px = 0;            // LOBSTER units
    uint64_t join_seq = 0;     // orders with a sequence number below this were ahead of us when we joined
    int64_t ahead = 0;         // visible shares still ahead of us
    bool pending = false;      // a change is in flight
    bool target_on = false;
    int64_t target_px = 0;
    uint64_t effective_ns = 0;
};

struct Fill { uint64_t t; int side; int64_t px; };   // side 0 = our bid filled (we bought)

struct Result {
    std::string label;
    uint64_t fills = 0, quotes_sent = 0, cancels = 0;
    int64_t max_abs_pos = 0, end_pos = 0;
    double pnl = 0, pnl_rebate = 0, edge_cents = 0, markout1_cents = 0, markout10_cents = 0, spread_cents = 0;
};

class MidTape {   // mid price after every book event, to price fills a fixed time later
public:
    void push(uint64_t t, double mid) { t_.push_back(t); m_.push_back(mid); }
    double at(uint64_t t) const {     // last mid at or before t
        auto it = std::upper_bound(t_.begin(), t_.end(), t);
        if (it == t_.begin()) return m_.front();
        return m_[static_cast<size_t>(it - t_.begin()) - 1];
    }
    double last() const { return m_.back(); }
private:
    std::vector<uint64_t> t_;
    std::vector<double> m_;
};

Result run(const Config& cfg, const std::vector<Msg>& msgs, const std::vector<int64_t>& row0, int64_t clip,
           int64_t max_pos, double rebate_per_share) {
    BookBuilder book(row0);
    FeedHandler feed(0);
    SignalEngine sig(20.0);                                   // same settings as the live engine
    Forecaster fc(50'000'000ULL, 1'000'000ULL);               // 50 ms horizon, 1 ms sampling
    PacketWriter pw;
    Event ev;
    Top cur;
    uint32_t seq = 1;
    book.snapshot(pw, seq++, msgs[0].t_ns);
    if (feed.on_packet(pw.data(), pw.size(), msgs[0].t_ns, ev)) {
        cur.bid = ev.bid_px; cur.ask = ev.ask_px; cur.bid_qty = ev.bid_qty; cur.ask_qty = ev.ask_qty;
    }

    std::unordered_map<int64_t, uint64_t> order_seq;          // order id -> message index it was submitted at
    order_seq.reserve(1 << 20);
    auto seq_of = [&](int64_t id) { auto it = order_seq.find(id); return it == order_seq.end() ? 0ULL : it->second; };

    Quote q[2];
    std::vector<Fill> fills;
    MidTape tape;
    int64_t pos = 0;
    double cash = 0;
    Result r;
    r.label = cfg.label;
    const uint64_t stop_quoting = msgs.back().t_ns - 5ULL * 60 * 1'000'000'000ULL;   // stop 5 min before the close
    double pred = 0;

    auto fill = [&](int side, uint64_t t) {
        Quote& z = q[side];
        const int sgn = side == 0 ? +1 : -1;
        pos += sgn * clip;
        cash -= sgn * static_cast<double>(z.px) * clip / 10000.0;
        fills.push_back({t, side, z.px});
        z.live = false;
        r.max_abs_pos = std::max<int64_t>(r.max_abs_pos, pos < 0 ? -pos : pos);
    };

    for (size_t i = 1; i < msgs.size(); ++i) {
        const Msg& m = msgs[i];

        // 1. Our own order changes that have reached the exchange by now.
        for (int s = 0; s < 2; ++s) {
            Quote& z = q[s];
            if (!z.pending || m.t_ns < z.effective_ns) continue;
            z.pending = false;
            if (z.live && (!z.target_on || z.px != z.target_px)) { z.live = false; ++r.cancels; }
            if (z.target_on && !z.live) {
                z.live = true;
                z.px = z.target_px;
                z.join_seq = i;
                z.ahead = book.level_qty(s, z.px);            // everyone resting there is ahead of us
                ++r.quotes_sent;
            }
        }

        // 2. Does this message fill or advance our quotes?
        if (m.type >= 2 && m.type <= 5) {
            const int rs = m.dir == 1 ? 0 : 1;                  // side of the resting order
            Quote& z = q[rs];
            if (z.live) {
                const bool through = rs == 0 ? m.price < z.px : m.price > z.px;
                if ((m.type == 4 || m.type == 5) && through) {
                    fill(rs, m.t_ns);
                } else if (m.price == z.px && m.type != 5) {
                    const bool was_ahead = seq_of(m.id) < z.join_seq;
                    if (was_ahead) z.ahead = std::max<int64_t>(0, z.ahead - m.size);
                    else if (m.type == 4 && !cfg.strict) fill(rs, m.t_ns);   // aggressor reached orders behind us
                }
            }
        }
        if (m.type == 1) order_seq[m.id] = i;

        // 3. Feed the real message through the engine's feed handler and signals.
        if (!book.apply(m, pw, seq++)) continue;
        if (!feed.on_packet(pw.data(), pw.size(), m.t_ns, ev)) continue;
        cur.bid = ev.bid_px; cur.ask = ev.ask_px; cur.bid_qty = ev.bid_qty; cur.ask_qty = ev.ask_qty;
        const Features f = sig.update(cur, ev.trade_flow, m.t_ns);
        if (!cur.valid()) continue;
        fc.observe(f, cur.mid(), m.t_ns);
        pred = fc.predict(f);
        tape.push(m.t_ns, cur.mid() * kPxDiv);                   // back to LOBSTER units

        // 4. Decide where we want to be quoted.
        if (!fc.ready()) continue;
        const bool open = m.t_ns < stop_quoting;
        bool want[2] = {open && pos < max_pos, open && pos > -max_pos};
        if (cfg.pull >= 0) {
            if (pred < -cfg.pull) want[0] = false;               // price expected down: our bid would be run over
            if (pred > +cfg.pull) want[1] = false;
        }
        const int64_t best[2] = {cur.bid * kPxDiv, cur.ask * kPxDiv};
        for (int s = 0; s < 2; ++s) {
            Quote& z = q[s];
            const bool on_now = z.pending ? z.target_on : z.live;
            const int64_t px_now = z.pending ? z.target_px : z.px;
            const bool same = on_now == want[s] && (!want[s] || px_now == best[s]);
            if (same) continue;                                  // keep our place in the queue
            z.pending = true;
            z.target_on = want[s];
            z.target_px = best[s];
            z.effective_ns = m.t_ns + cfg.latency_ns;
        }
    }

    // Close out: residual inventory valued at the last mid minus half a spread (as if crossed to flatten).
    const double last_mid = tape.last();
    r.end_pos = pos;
    r.fills = fills.size();
    const double half_spread_px = 0.5 * 100.0;                   // MSFT spread was ~1 cent (100 LOBSTER units)
    r.pnl = cash + pos * last_mid / 10000.0 - static_cast<double>(pos < 0 ? -pos : pos) * half_spread_px / 10000.0;
    r.pnl_rebate = r.pnl + rebate_per_share * clip * fills.size();

    // Per-share decomposition, in cents: edge at fill vs the mid, and value after 1 s / 10 s (markout).
    double e = 0, m1 = 0, m10 = 0;
    for (const auto& fl : fills) {
        const int sgn = fl.side == 0 ? +1 : -1;
        e += sgn * (tape.at(fl.t) - fl.px);
        m1 += sgn * (tape.at(fl.t + 1'000'000'000ULL) - fl.px);
        m10 += sgn * (tape.at(fl.t + 10'000'000'000ULL) - fl.px);
    }
    if (!fills.empty()) {
        r.edge_cents = e / fills.size() / 100.0;
        r.markout1_cents = m1 / fills.size() / 100.0;
        r.markout10_cents = m10 / fills.size() / 100.0;
    }
    return r;
}

} // namespace

int main(int argc, char** argv) {
    Args a(argc, argv);
    const std::string msg_path = a.str("messages", "");
    const std::string chk_path = a.str("checkpoints", "");
    const std::string name = a.str("name", "SYM");
    const std::string out_dir = a.str("out", "research/replay");
    const int64_t clip = a.num("clip", 100);
    const int64_t max_pos = a.num("max-position", 500);
    const double rebate = a.dbl("rebate", 0.0020);     // $/share for adding liquidity (assumption, see README)
    const double pull = a.dbl("pull-ticks", 0.05);
    if (msg_path.empty() || chk_path.empty()) {
        std::fprintf(stderr, "usage: maker_replay --messages FILE --checkpoints FILE [--name SYM] [--out DIR]\n"
                             "                    [--clip 100] [--max-position 500] [--rebate 0.0020] [--pull-ticks 0.05]\n");
        return 1;
    }
    const auto msgs = load_messages(msg_path);
    std::vector<int64_t> row0;
    std::vector<Check> checks;
    load_checkpoints(chk_path, row0, checks);

    // Every scenario is reported, not just the best one. Note: one stock, one day, and the pull thresholds are
    // compared on the same day, so the best threshold is optimistic.
    std::vector<Config> cfgs = {{"quote blind,      queue fill,  10 us", false, -1.0, 10'000}};
    for (double p : {0.02, 0.05, 0.10, 0.15, 0.25}) {
        char b[64];
        std::snprintf(b, sizeof b, "pull at %.2f tick, queue fill,  10 us", p);
        cfgs.push_back({b, false, p, 10'000});
    }
    char b1[64], b2[64];
    std::snprintf(b1, sizeof b1, "pull at %.2f tick, queue fill,   1 ms", pull);
    std::snprintf(b2, sizeof b2, "pull at %.2f tick, strict fill, 10 us", pull);
    cfgs.push_back({b1, false, pull, 1'000'000});
    cfgs.push_back({"quote blind,      strict fill, 10 us", true, -1.0, 10'000});
    cfgs.push_back({b2, true, pull, 10'000});

    std::printf("\n=== %s maker test: %lld-share quotes at the touch, max position %lld, %zu messages ===\n",
                name.c_str(), (long long)clip, (long long)max_pos, msgs.size());
    std::printf("%-40s %7s %8s %10s %10s %9s %9s %9s %8s\n", "scenario", "fills", "maxpos", "P&L $", "+rebate $",
                "edge c", "1s mark c", "10s mark c", "endpos");
    std::string csv = out_dir + "/" + name + "_maker.csv";
    FILE* out = std::fopen(csv.c_str(), "w");
    if (out) std::fprintf(out, "symbol,scenario,strict,pull,latency_us,fills,quotes,cancels,max_pos,end_pos,pnl,pnl_rebate,edge_cents,markout1_cents,markout10_cents\n");
    for (const auto& c : cfgs) {
        const Result r = run(c, msgs, row0, clip, max_pos, rebate);
        std::printf("%-40s %7llu %8lld %10.2f %10.2f %9.3f %9.3f %9.3f %8lld\n", r.label.c_str(),
                    (unsigned long long)r.fills, (long long)r.max_abs_pos, r.pnl, r.pnl_rebate, r.edge_cents,
                    r.markout1_cents, r.markout10_cents, (long long)r.end_pos);
        if (out)
            std::fprintf(out, "%s,\"%s\",%d,%.3f,%.0f,%llu,%llu,%llu,%lld,%lld,%.4f,%.4f,%.5f,%.5f,%.5f\n", name.c_str(),
                         r.label.c_str(), c.strict ? 1 : 0, c.pull, c.latency_ns / 1000.0, (unsigned long long)r.fills,
                         (unsigned long long)r.quotes_sent, (unsigned long long)r.cancels, (long long)r.max_abs_pos,
                         (long long)r.end_pos, r.pnl, r.pnl_rebate, r.edge_cents, r.markout1_cents, r.markout10_cents);
    }
    if (out) { std::fclose(out); std::printf("\nwrote %s\n", csv.c_str()); }
    std::printf("edge c = cents/share earned vs the mid at the moment of the fill; 1s/10s mark c = the same, valued at the mid\n"
                "1 s / 10 s later (negative = adverse selection). Rebate assumed $%.4f/share for adding liquidity.\n", rebate);
    return 0;
}
