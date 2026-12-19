// Historical replay: run REAL exchange order-book data through the engine's own feed handler,
// signal engine and forecaster, and measure whether the relationships found in simulation hold.
//
// Input: LOBSTER files (Nasdaq ITCH reconstructions, https://lobsterdata.com).
//   message file : time(s after midnight), type, order id, size, price($*10000), direction(+1 buy / -1 sell)
//                  type 1 submit, 2 partial cancel, 3 delete, 4 visible execution, 5 hidden execution, 7 halt
//   checkpoints  : "row0,<full level-N orderbook row 0>" then "row,ask,asksz,bid,bidsz" lines taken from the
//                  matching LOBSTER orderbook file. Row 0 seeds the book; the others check the reconstruction.
//
// Path: each LOBSTER message -> wire::MdMsg packet ('L' absolute level qty, 'T' trade) -> FeedHandler::on_packet
//       -> Event (top of book) -> SignalEngine -> Forecaster at several horizons (walk-forward, no look-ahead).
//
// Usage: replay --messages MSFT_..._message_10.csv --checkpoints MSFT_checkpoints.csv --name MSFT --out research/replay
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include "hft/config.hpp"
#include "feed_handler.hpp"
#include "forecaster.hpp"
#include "signals.hpp"

using namespace hft;
using namespace hft::engine;

namespace {

struct Msg { uint64_t t_ns; int type; int64_t size, price; int dir; };

// "34200.01399412" -> ns since midnight, exact (no floating point).
uint64_t parse_time_ns(const std::string& s) {
    const auto dot = s.find('.');
    uint64_t sec = std::stoull(s.substr(0, dot));
    uint64_t frac = 0;
    if (dot != std::string::npos) {
        std::string f = s.substr(dot + 1);
        f.resize(9, '0');
        frac = std::stoull(f.substr(0, 9));
    }
    return sec * 1'000'000'000ULL + frac;
}

std::vector<Msg> load_messages(const std::string& path) {
    std::ifstream in(path);
    if (!in) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); std::exit(1); }
    std::vector<Msg> v;
    v.reserve(1 << 20);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string tok[6];
        for (auto& t : tok) std::getline(ss, t, ',');
        v.push_back({parse_time_ns(tok[0]), std::stoi(tok[1]), std::stoll(tok[3]), std::stoll(tok[4]), std::stoi(tok[5])});
    }
    return v;
}

struct Check { size_t row; int64_t ask, asksz, bid, bidsz; };

void load_checkpoints(const std::string& path, std::vector<int64_t>& row0, std::vector<Check>& checks) {
    std::ifstream in(path);
    if (!in) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); std::exit(1); }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string first, tok;
        std::getline(ss, first, ',');
        std::vector<int64_t> f;
        while (std::getline(ss, tok, ',')) f.push_back(std::stoll(tok));
        if (first == "row0") row0 = f;
        else checks.push_back({std::stoull(first), f[0], f[1], f[2], f[3]});
    }
}

double corr(const std::vector<double>& a, const std::vector<double>& b) {
    const double n = static_cast<double>(a.size());
    if (n < 10) return 0;
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    for (size_t i = 0; i < a.size(); ++i) { sa += a[i]; sb += b[i]; saa += a[i] * a[i]; sbb += b[i] * b[i]; sab += a[i] * b[i]; }
    const double va = saa / n - (sa / n) * (sa / n), vb = sbb / n - (sb / n) * (sb / n);
    return (va > 0 && vb > 0) ? (sab / n - (sa / n) * (sb / n)) / std::sqrt(va * vb) : 0;
}

class PacketWriter {   // builds wire-format packets exactly as the exchange would send them
public:
    void begin(uint32_t seq, uint64_t ns) {
        wire::MdHeader h{};
        h.seq = seq; h.venue = 0; h.count = 0; h.send_ns = ns;
        std::memcpy(buf_, &h, sizeof(h));
        count_ = 0;
    }
    void add(char type, int side, int32_t qty, int64_t price) {
        wire::MdMsg m{};
        m.type = static_cast<uint8_t>(type); m.side = static_cast<uint8_t>(side); m.qty = qty; m.price = price;
        std::memcpy(buf_ + sizeof(wire::MdHeader) + count_ * sizeof(wire::MdMsg), &m, sizeof(m));
        ++count_;
        buf_[5] = static_cast<uint8_t>(count_);          // MdHeader::count
    }
    const uint8_t* data() const { return buf_; }
    size_t size() const { return sizeof(wire::MdHeader) + count_ * sizeof(wire::MdMsg); }
private:
    alignas(64) uint8_t buf_[wire::kMaxMdPacket];
    size_t count_ = 0;
};

} // namespace

int main(int argc, char** argv) {
    Args a(argc, argv);
    const std::string msg_path = a.str("messages", "");
    const std::string chk_path = a.str("checkpoints", "");
    const std::string name = a.str("name", "SYM");
    const std::string out_dir = a.str("out", "research/replay");
    const double tau_ms = a.dbl("tau-ms", 20.0);       // same default as the live engine
    if (msg_path.empty() || chk_path.empty()) {
        std::fprintf(stderr, "usage: replay --messages FILE --checkpoints FILE [--name SYM] [--out DIR] [--tau-ms 20]\n");
        return 1;
    }

    auto msgs = load_messages(msg_path);
    std::vector<int64_t> row0;
    std::vector<Check> checks;
    load_checkpoints(chk_path, row0, checks);
    const int levels = static_cast<int>(row0.size() / 4);

    // LOBSTER prices are $ * 10000; engine ticks are $0.01, so divide by 100.
    constexpr int64_t kPxDiv = 100;
    std::map<int64_t, int64_t> bids, asks;            // reconstruction of the visible book, LOBSTER units
    for (int l = 0; l < levels; ++l) {
        asks[row0[4 * l + 0]] = row0[4 * l + 1];
        bids[row0[4 * l + 2]] = row0[4 * l + 3];
    }

    FeedHandler feed(0);
    SignalEngine sig(tau_ms);
    const uint64_t horizons_ms[] = {50, 1000, 10000};
    constexpr int NH = 3;
    std::vector<Forecaster> fc;
    std::vector<std::vector<Forecaster::Scored>> scored(NH);
    for (int h = 0; h < NH; ++h) {
        fc.emplace_back(horizons_ms[h] * 1'000'000ULL, horizons_ms[h] * 1'000'000ULL / 50);
    }
    for (int h = 0; h < NH; ++h) fc[h].sink = &scored[h];

    PacketWriter pw;
    uint32_t seq = 1;
    Event ev;
    Top cur;
    uint64_t events = 0, trades_vis = 0, trades_hidden = 0, halts = 0, subpenny = 0, neg_level = 0, stale_removed = 0;

    // Snapshot packet: 'C' then every visible level of row 0 (this is how the feed handler gets in sync).
    pw.begin(seq++, msgs[0].t_ns);
    pw.add('C', 0, 0, 0);
    for (auto& [px, q] : bids) pw.add('L', 0, static_cast<int32_t>(q), px / kPxDiv);
    for (auto& [px, q] : asks) pw.add('L', 1, static_cast<int32_t>(q), px / kPxDiv);
    if (feed.on_packet(pw.data(), pw.size(), msgs[0].t_ns, ev)) {
        cur.bid = ev.bid_px; cur.ask = ev.ask_px; cur.bid_qty = ev.bid_qty; cur.ask_qty = ev.ask_qty;
    }

    size_t ci = 0, check_ok = 0, check_n = 0, check_px = 0;
    std::vector<std::string> check_fail;
    const auto t0 = std::chrono::steady_clock::now();

    // Row 0 is the book AFTER message 0, so replay starts at message 1.
    for (size_t i = 1; i < msgs.size(); ++i) {
        const Msg& m = msgs[i];
        if (m.type == 7) { ++halts; continue; }
        if (m.price % kPxDiv) ++subpenny;
        const int side = m.dir == 1 ? 0 : 1;                  // side of the resting order
        auto& book = side == 0 ? bids : asks;
        pw.begin(seq++, m.t_ns);
        if (m.type == 1 || m.type == 2 || m.type == 3 || m.type == 4) {
            int64_t& q = book[m.price];
            q += (m.type == 1) ? m.size : -m.size;
            if (q < 0) { ++neg_level; q = 0; }               // order rested there while the level was out of view
            pw.add('L', side, static_cast<int32_t>(q), m.price / kPxDiv);
            if (q == 0) book.erase(m.price);
            // A level-N file only reports events inside the top N levels. Levels pushed beyond N stop being
            // updated, so drop them (they would go stale), and remove any stale level a new order proves wrong:
            // a resting order can never cross the opposite side.
            if (m.type == 1) {
                auto& opp = side == 0 ? asks : bids;
                int healed = 0;
                while (!opp.empty() && healed < 8) {
                    auto it = side == 0 ? opp.begin() : std::prev(opp.end());       // opposite best
                    const bool crossed = side == 0 ? it->first <= m.price : it->first >= m.price;
                    if (!crossed) break;
                    pw.add('L', 1 - side, 0, it->first / kPxDiv);
                    opp.erase(it);
                    ++healed; ++stale_removed;
                }
            }
            while (static_cast<int>(book.size()) > levels) {
                auto it = side == 0 ? book.begin() : std::prev(book.end());        // worst visible level
                pw.add('L', side, 0, it->first / kPxDiv);
                book.erase(it);
            }
        }
        if (m.type == 4 || m.type == 5) {                    // trade: aggressor is the opposite side
            pw.add('T', 1 - side, static_cast<int32_t>(m.size), m.price / kPxDiv);
            (m.type == 4 ? trades_vis : trades_hidden)++;
        }
        if (feed.on_packet(pw.data(), pw.size(), m.t_ns, ev)) {
            ++events;
            cur.bid = ev.bid_px; cur.ask = ev.ask_px; cur.bid_qty = ev.bid_qty; cur.ask_qty = ev.ask_qty;
            const Features f = sig.update(cur, ev.trade_flow, m.t_ns);
            if (cur.valid())
                for (int h = 0; h < NH; ++h) fc[h].observe(f, cur.mid(), m.t_ns, cur.spread());
        }
        // Compare the reconstructed top of book with LOBSTER's own orderbook file at checkpoint rows.
        while (ci < checks.size() && checks[ci].row < i) ++ci;
        if (ci < checks.size() && checks[ci].row == i) {
            const Check& c = checks[ci];
            ++check_n;
            const bool ok = cur.ask == c.ask / kPxDiv && cur.bid == c.bid / kPxDiv &&
                            cur.ask_qty == c.asksz && cur.bid_qty == c.bidsz;
            if (cur.ask == c.ask / kPxDiv && cur.bid == c.bid / kPxDiv) ++check_px;
            if (ok) ++check_ok;
            else {
                char b[200];
                std::snprintf(b, sizeof b, "row %zu: got %lld x %d / %lld x %d, lobster %lld x %lld / %lld x %lld", c.row,
                              (long long)cur.bid, cur.bid_qty, (long long)cur.ask, cur.ask_qty,
                              (long long)(c.bid / kPxDiv), (long long)c.bidsz, (long long)(c.ask / kPxDiv), (long long)c.asksz);
                check_fail.emplace_back(b);
            }
            ++ci;
        }
    }
    const double wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    const double day_h = (msgs.back().t_ns - msgs.front().t_ns) / 3.6e12;
    std::printf("\n=== %s  (LOBSTER level-%d, %zu messages, %.2f h of trading) ===\n", name.c_str(), levels, msgs.size(), day_h);
    std::printf("replay: %.1f ms wall for feed handler + signals + %d forecasters (%.0f ns/message)\n",
                wall_ms, NH, wall_ms * 1e6 / msgs.size());
    std::printf("feed: %llu packets, %llu gaps, %llu top-of-book events, %llu visible + %llu hidden trades, %llu halts\n",
                (unsigned long long)feed.packets(), (unsigned long long)feed.gaps(), (unsigned long long)events,
                (unsigned long long)trades_vis, (unsigned long long)trades_hidden, (unsigned long long)halts);
    std::printf("book check vs LOBSTER orderbook file: best prices %zu / %zu, prices and sizes %zu / %zu\n", check_px, check_n, check_ok, check_n);
    std::printf("  (sub-penny prints, all hidden midpoint executions: %llu; out-of-view orders seen leaving: %llu; stale levels healed: %llu)\n",
                (unsigned long long)subpenny, (unsigned long long)neg_level, (unsigned long long)stale_removed);
    for (size_t k = 0; k < check_fail.size() && k < 5; ++k) std::printf("   mismatch %s\n", check_fail[k].c_str());

    std::string csv = out_dir + "/" + name + "_replay.csv";
    FILE* out = std::fopen(csv.c_str(), "w");
    if (out) std::fprintf(out, "symbol,horizon_ms,kind,key,value\n");

    const char* fname[] = {"microprice", "queue_imbalance", "ofi", "trade_flow"};
    for (int h = 0; h < NH; ++h) {
        auto& s = scored[h];
        const uint64_t H = horizons_ms[h];
        size_t sign_hit = 0, sign_n = 0, zero = 0, thr_n = 0;
        double avg_spread = 0;
        std::vector<double> p, y;
        for (auto& r : s) {
            p.push_back(r.pred); y.push_back(r.y); avg_spread += r.aux;
            if (r.y == 0) ++zero;
            if (r.pred != 0 && r.y != 0) { ++sign_n; if ((r.pred > 0) == (r.y > 0)) ++sign_hit; }
            if (std::fabs(r.pred) > 0.25 && r.y != 0) ++thr_n;
        }
        avg_spread = s.empty() ? 0 : avg_spread / s.size();
        std::printf("\n-- horizon %llu ms: %zu walk-forward predictions (mid unchanged in %.0f%% of them), avg spread %.2f ticks\n",
                    (unsigned long long)H, s.size(), s.empty() ? 0.0 : 100.0 * zero / s.size(), avg_spread);
        std::printf("   IC %.3f | hit rate when |pred|>0.25 tick %.1f%% (n=%zu) | sign accuracy when mid moved %.1f%% (n=%zu)\n",
                    fc[h].ic(), 100 * fc[h].hit_rate(), thr_n, sign_n ? 100.0 * sign_hit / sign_n : 0.0, sign_n);
        std::printf("   single-feature IC:");
        for (int k = 0; k < Features::N; ++k) {
            std::vector<double> xk;
            for (auto& r : s) xk.push_back(r.x[k + 1]);
            const double c = corr(xk, y);
            std::printf(" %s %.3f", fname[k], c);
            if (out) std::fprintf(out, "%s,%llu,feature_ic,%s,%.5f\n", name.c_str(), (unsigned long long)H, fname[k], c);
        }
        std::printf("\n");
        if (out) {
            std::fprintf(out, "%s,%llu,summary,ic,%.5f\n", name.c_str(), (unsigned long long)H, fc[h].ic());
            std::fprintf(out, "%s,%llu,summary,hit_rate_thresh,%.5f\n", name.c_str(), (unsigned long long)H, fc[h].hit_rate());
            std::fprintf(out, "%s,%llu,summary,sign_accuracy,%.5f\n", name.c_str(), (unsigned long long)H, sign_n ? (double)sign_hit / sign_n : 0.0);
            std::fprintf(out, "%s,%llu,summary,n,%zu\n", name.c_str(), (unsigned long long)H, s.size());
            std::fprintf(out, "%s,%llu,summary,n_thresh,%zu\n", name.c_str(), (unsigned long long)H, thr_n);
            std::fprintf(out, "%s,%llu,summary,n_moved,%zu\n", name.c_str(), (unsigned long long)H, sign_n);
            std::fprintf(out, "%s,%llu,summary,zero_move_frac,%.5f\n", name.c_str(), (unsigned long long)H, s.empty() ? 0.0 : (double)zero / s.size());
            std::fprintf(out, "%s,%llu,summary,avg_spread,%.5f\n", name.c_str(), (unsigned long long)H, avg_spread);
        }

        // Deciles of |prediction|: directional gain (ticks, mid to mid) vs the round-trip cost of crossing the spread.
        std::vector<size_t> idx(s.size());
        for (size_t k = 0; k < idx.size(); ++k) idx[k] = k;
        std::sort(idx.begin(), idx.end(), [&](size_t i1, size_t i2) { return std::fabs(s[i1].pred) < std::fabs(s[i2].pred); });
        std::printf("   decile  |pred|  gain(ticks)  spread  taker net\n");
        for (int d = 0; d < 10 && !s.empty(); ++d) {
            const size_t lo = idx.size() * d / 10, hi = idx.size() * (d + 1) / 10;
            double ap = 0, g = 0, sp = 0;
            for (size_t k = lo; k < hi; ++k) {
                const auto& r = s[idx[k]];
                ap += std::fabs(r.pred);
                g += (r.pred > 0 ? 1 : r.pred < 0 ? -1 : 0) * r.y;
                sp += r.aux;
            }
            const double n = static_cast<double>(hi - lo);
            std::printf("   %6d  %6.3f  %11.3f  %6.2f  %9.3f\n", d + 1, ap / n, g / n, sp / n, g / n - sp / n);
            if (out) {
                std::fprintf(out, "%s,%llu,decile_pred,%d,%.5f\n", name.c_str(), (unsigned long long)H, d + 1, ap / n);
                std::fprintf(out, "%s,%llu,decile_gain,%d,%.5f\n", name.c_str(), (unsigned long long)H, d + 1, g / n);
                std::fprintf(out, "%s,%llu,decile_spread,%d,%.5f\n", name.c_str(), (unsigned long long)H, d + 1, sp / n);
            }
        }
    }
    if (out) {
        std::fprintf(out, "%s,0,book,checkpoints_ok,%zu\n%s,0,book,checkpoints_px,%zu\n%s,0,book,checkpoints_n,%zu\n",
                     name.c_str(), check_ok, name.c_str(), check_px, name.c_str(), check_n);
        std::fprintf(out, "%s,0,perf,ns_per_message,%.1f\n%s,0,perf,messages,%zu\n", name.c_str(), wall_ms * 1e6 / msgs.size(), name.c_str(), msgs.size());
        std::fclose(out);
        std::printf("\nwrote %s\n", csv.c_str());
    }
    return 0;
}
