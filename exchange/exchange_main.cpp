// Simulated exchange: two venues listing the same instrument, run in one process/thread.
//
// What it models
//  - Price-time priority matching (order_book.hpp)
//  - L2 market data on UDP multicast with per-venue sequence numbers and periodic snapshots
//  - Order entry over UDP with ack / fill / cancel / reject execution reports
//  - CO-LOCATION: every packet between our participant and a venue is held in a delay queue for the
//    configured one-way wire latency. Venue A defaults to 5 us (rack in the exchange data centre),
//    Venue B to 150 us (across town). The background market is unaffected - it is "already there".
//  - A background market with real microstructure: a latent fair value V (random walk), market makers
//    who re-quote around V with a lag, informed traders whose market orders lean toward V - mid,
//    and noise traders. Informed flow arrives *before* quotes catch up, which is exactly the effect
//    order-flow-imbalance signals exploit (Cont, Kukanov & Stoikov 2014).
#include <csignal>
#include <cmath>
#include <cstdio>
#include <deque>
#include <random>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include "hft/config.hpp"
#include "hft/net/udp.hpp"
#include "hft/protocol.hpp"
#include "hft/sys.hpp"
#include "order_book.hpp"

using namespace hft;
using namespace hft::wire;

static volatile std::sig_atomic_t g_running = 1;
static void on_signal(int) { g_running = 0; }

struct Delayed {
    uint64_t    release_ns;
    uint16_t    len;
    sockaddr_in addr;
    uint8_t     buf[kMaxMdPacket];
};

struct Market {                       // state shared by both venues
    double V = 10000.0;               // latent fair value in ticks (= 100.00)
    double sigma = 0.15;              // per-ms random-walk std dev in ticks
    uint64_t next_step_ns = 0;
    std::mt19937_64 rng{42};
    std::normal_distribution<double> gauss{0.0, 1.0};
    void advance(uint64_t now) {
        if (next_step_ns == 0) next_step_ns = now;
        int steps = 0;
        while (now >= next_step_ns && steps++ < 1000) { V += sigma * gauss(rng); next_step_ns += 1'000'000; }
        if (now > next_step_ns + 100'000'000) next_step_ns = now;   // resync after a long stall
    }
};

class Venue {
public:
    Venue(int idx, const std::string& iface, uint64_t latency_ns, double rate, uint64_t mm_refresh_ns,
          double alpha, Market& mkt, uint64_t seed)
        : idx_(idx), spec_(kVenues[idx]), latency_ns_(latency_ns), rate_(rate),
          mm_refresh_ns_(mm_refresh_ns), alpha_(alpha), mkt_(mkt), rng_(seed) {
        md_fd_ = net::mcast_sender(iface);
        md_addr_ = net::make_addr(spec_.mcast_group, spec_.mcast_port);
        ord_fd_ = net::udp_bound(iface, spec_.order_port);
    }

    // One pass of the venue's event loop. Returns true if it did any work.
    bool poll(uint64_t now) {
        bool busy = false;
        busy |= receive_orders(now);
        while (!inbound_.empty() && inbound_.front().release_ns <= now) {
            OrderMsg m;
            std::memcpy(&m, inbound_.front().buf, sizeof(m));
            handle_order(m, inbound_.front().addr, now);
            inbound_.pop_front();
            busy = true;
        }
        if (next_event_ns_ == 0) next_event_ns_ = now;
        if (now > next_event_ns_ + 50'000'000) next_event_ns_ = now;         // don't burst after a stall
        for (int n = 0; n < 64 && next_event_ns_ <= now; ++n) {
            background_event(now);
            next_event_ns_ += static_cast<uint64_t>(exp_(rng_) / rate_ * 1e9);
            busy = true;
        }
        if (now >= next_mm_ns_) { refresh_market_maker(now); next_mm_ns_ = now + mm_refresh_ns_; busy = true; }
        if (now >= next_snap_ns_) { publish_snapshot(now); next_snap_ns_ = now + 200'000'000; busy = true; }
        while (!outbound_.empty() && outbound_.front().release_ns <= now) {
            const Delayed& d = outbound_.front();
            int fd = d.addr.sin_addr.s_addr == md_addr_.sin_addr.s_addr && d.addr.sin_port == md_addr_.sin_port ? md_fd_ : ord_fd_;
            ::sendto(fd, d.buf, d.len, 0, reinterpret_cast<const sockaddr*>(&d.addr), sizeof(d.addr));
            outbound_.pop_front();
            busy = true;
        }
        return busy;
    }

    void print_stats() const {
        std::printf("[%s] lat=%5.0fus bid=%7.2f ask=%7.2f V=%8.3f | bg_events=%llu trades=%llu | our orders=%llu fills=%llu rejects=%llu | resting=%zu\n",
                    spec_.name, latency_ns_ / 1000.0,
                    book_.best_bid() == kNoPrice ? 0.0 : book_.best_bid() * kTickSize,
                    book_.best_ask() == kNoPrice ? 0.0 : book_.best_ask() * kTickSize,
                    mkt_.V * kTickSize,
                    (unsigned long long)bg_events_, (unsigned long long)trades_,
                    (unsigned long long)p_orders_, (unsigned long long)p_fills_, (unsigned long long)p_rejects_,
                    book_.order_count());
    }

private:
    // ---------------- order entry ----------------
    bool receive_orders(uint64_t now) {
        bool any = false;
        for (;;) {
            Delayed d;
            socklen_t al = sizeof(d.addr);
            ssize_t n = ::recvfrom(ord_fd_, d.buf, sizeof(d.buf), 0, reinterpret_cast<sockaddr*>(&d.addr), &al);
            if (n <= 0) break;
            if (n != sizeof(OrderMsg)) continue;
            d.len = static_cast<uint16_t>(n);
            d.release_ns = std::max(now + latency_ns_, inbound_.empty() ? 0 : inbound_.back().release_ns);  // wire delay
            inbound_.push_back(d);
            any = true;
        }
        return any;
    }

    void handle_order(const OrderMsg& m, const sockaddr_in& from, uint64_t now) {
        client_ = from;
        ev_.clear();
        if (m.type == 'N') {
            ++p_orders_;
            Side s = m.side == 0 ? Side::Buy : Side::Sell;
            if (m.qty <= 0 || m.qty > 100'000 || m.price <= 0) { send_exec('R', s, m.cl_ord_id, m.qty, m.price, 0, now); ++p_rejects_; return; }
            send_exec('A', s, m.cl_ord_id, m.qty, m.price, m.qty, now);
            auto r = book_.submit(s, m.price, m.qty, exch::PARTICIPANT, m.cl_ord_id, m.tif == IOC, ev_);
            if (r.rested > 0) cl_to_id_[m.cl_ord_id] = r.id;
            report_fills(now);
            if (m.tif == IOC && r.filled < m.qty)
                send_exec('X', s, m.cl_ord_id, m.qty - r.filled, m.price, 0, now);   // unfilled IOC remainder
            publish(now);
        } else if (m.type == 'C') {
            auto it = cl_to_id_.find(m.cl_ord_id);
            exch::Resting r{};
            if (it != cl_to_id_.end() && book_.cancel(it->second, ev_, &r)) {
                send_exec('X', m.side == 0 ? Side::Buy : Side::Sell, m.cl_ord_id, r.qty, m.price, 0, now);
                cl_to_id_.erase(it);
                publish(now);
            } else {
                send_exec('R', m.side == 0 ? Side::Buy : Side::Sell, m.cl_ord_id, 0, m.price, 0, now);
            }
        }
    }

    void report_fills(uint64_t now) {
        for (const auto& f : ev_.fills) {
            if (f.owner != exch::PARTICIPANT) continue;
            ++p_fills_;
            send_exec('F', f.side, f.cl_ord_id, f.qty, f.price, f.leaves, now);
            if (f.leaves == 0) cl_to_id_.erase(f.cl_ord_id);
        }
    }

    void send_exec(uint8_t type, Side s, uint64_t cl, Qty qty, Price px, Qty leaves, uint64_t now) {
        Delayed d;
        ExecReport e{};
        e.type = type; e.side = static_cast<uint8_t>(s); e.venue = static_cast<uint8_t>(idx_);
        e.qty = qty; e.price = px; e.cl_ord_id = cl; e.leaves = leaves; e.exch_ns = now;
        std::memcpy(d.buf, &e, sizeof(e));
        d.len = sizeof(e);
        d.addr = client_;
        enqueue_out(d, now);
    }

    void enqueue_out(Delayed& d, uint64_t now) {
        d.release_ns = std::max(now + latency_ns_, outbound_.empty() ? 0 : outbound_.back().release_ns);
        outbound_.push_back(d);
    }

    // ---------------- market data ----------------
    void publish(uint64_t now) {
        if (ev_.touched.empty() && ev_.trades.empty()) return;
        MdMsg msgs[256];
        size_t n = 0;
        for (const auto& t : ev_.trades) {
            if (n >= 256) break;
            msgs[n++] = MdMsg{'T', static_cast<uint8_t>(t.aggressor), 0, t.qty, t.price};
            ++trades_;
        }
        std::sort(ev_.touched.begin(), ev_.touched.end(), [](auto& a, auto& b) {
            return a.side != b.side ? a.side < b.side : a.price < b.price; });
        for (size_t i = 0; i < ev_.touched.size() && n < 256; ++i) {
            if (i > 0 && ev_.touched[i].side == ev_.touched[i - 1].side && ev_.touched[i].price == ev_.touched[i - 1].price) continue;
            const auto& t = ev_.touched[i];
            msgs[n++] = MdMsg{'L', static_cast<uint8_t>(t.side), 0, book_.qty_at(t.side, t.price), t.price};
        }
        for (size_t off = 0; off < n; off += kMaxMdMsgs) send_md(msgs + off, std::min(kMaxMdMsgs, n - off), now);
    }

    void publish_snapshot(uint64_t now) {
        MdMsg msgs[kMaxMdMsgs];
        size_t n = 0;
        msgs[n++] = MdMsg{'C', 0, 0, 0, 0};
        book_.for_levels(Side::Buy, 10, [&](Price p, Qty q) { msgs[n++] = MdMsg{'L', 0, 0, q, p}; });
        book_.for_levels(Side::Sell, 10, [&](Price p, Qty q) { msgs[n++] = MdMsg{'L', 1, 0, q, p}; });
        send_md(msgs, n, now);
    }

    void send_md(const MdMsg* msgs, size_t n, uint64_t now) {
        Delayed d;
        MdHeader h{seq_++, static_cast<uint8_t>(idx_), static_cast<uint8_t>(n), 0, now};
        std::memcpy(d.buf, &h, sizeof(h));
        std::memcpy(d.buf + sizeof(h), msgs, n * sizeof(MdMsg));
        d.len = static_cast<uint16_t>(sizeof(h) + n * sizeof(MdMsg));
        d.addr = md_addr_;
        enqueue_out(d, now);
    }

    // ---------------- background market ----------------
    Price mid_or_v() const {
        Price b = book_.best_bid(), a = book_.best_ask();
        if (b != kNoPrice && a != kNoPrice) return (a + b) / 2;
        return static_cast<Price>(std::lround(mkt_.V));
    }

    void background_event(uint64_t now) {
        ++bg_events_;
        ev_.clear();
        const double u = uni_(rng_);
        const Price bb = book_.best_bid(), ba = book_.best_ask();
        const double mid = (bb != kNoPrice && ba != kNoPrice) ? 0.5 * (bb + ba) : mkt_.V;
        auto lots = [&](int maxl) { return static_cast<Qty>(100 * (1 + rng_() % maxl)); };

        if (u < 0.45) {                                            // noise limit order
            Side s = (rng_() & 1) ? Side::Buy : Side::Sell;
            int k = 0;
            while (k < 8 && uni_(rng_) > 0.35) ++k;                // geometric distance from touch
            Price ref = s == Side::Buy ? (bb != kNoPrice ? bb : mid_or_v() - 1) : (ba != kNoPrice ? ba : mid_or_v() + 1);
            Price px = s == Side::Buy ? ref - k : ref + k;
            if (k == 0 && uni_(rng_) < 0.15 && bb != kNoPrice && ba != kNoPrice && ba - bb > 1)
                px = s == Side::Buy ? bb + 1 : ba - 1;             // occasionally improve the spread
            auto r = book_.submit(s, px, lots(5), exch::BACKGROUND, 0, false, ev_);
            if (r.rested) bg_ids_.push_back(r.id);
        } else if (u < 0.75) {                                     // cancel a random background order
            for (int tries = 0; tries < 4 && !bg_ids_.empty(); ++tries) {
                size_t i = rng_() % bg_ids_.size();
                OrderId id = bg_ids_[i];
                bg_ids_[i] = bg_ids_.back(); bg_ids_.pop_back();
                if (book_.cancel(id, ev_)) break;
            }
        } else if (u < 0.90) {                                     // informed market order
            const double p_buy = std::clamp(0.5 + alpha_ * (mkt_.V - mid), 0.05, 0.95);
            Side s = uni_(rng_) < p_buy ? Side::Buy : Side::Sell;
            book_.submit(s, s == Side::Buy ? INT64_MAX / 4 : 1, lots(4), exch::BACKGROUND, 0, true, ev_);
        } else {                                                   // noise market order
            Side s = (rng_() & 1) ? Side::Buy : Side::Sell;
            book_.submit(s, s == Side::Buy ? INT64_MAX / 4 : 1, lots(3), exch::BACKGROUND, 0, true, ev_);
        }
        if (bg_ids_.size() > 4000) bg_ids_.erase(bg_ids_.begin(), bg_ids_.begin() + 1000);
        report_fills(now);   // background flow can hit our resting orders
        publish(now);
    }

    void refresh_market_maker(uint64_t now) {
        ev_.clear();
        for (OrderId id : mm_ids_) book_.cancel(id, ev_);
        mm_ids_.clear();
        const Price c = static_cast<Price>(std::lround(mkt_.V));   // MM sees V only when it re-quotes
        const Qty sizes[2] = {500, 900};
        for (int i = 0; i < 2; ++i) {
            auto rb = book_.submit(Side::Buy,  c - 1 - i, sizes[i], exch::BACKGROUND, 0, false, ev_);
            auto ra = book_.submit(Side::Sell, c + 1 + i, sizes[i], exch::BACKGROUND, 0, false, ev_);
            if (rb.rested) mm_ids_.push_back(rb.id);
            if (ra.rested) mm_ids_.push_back(ra.id);
        }
        report_fills(now);
        publish(now);
    }

    int idx_;
    VenueSpec spec_;
    uint64_t latency_ns_;
    double rate_;
    uint64_t mm_refresh_ns_;
    double alpha_;
    Market& mkt_;
    std::mt19937_64 rng_;
    std::uniform_real_distribution<double> uni_{0.0, 1.0};
    std::exponential_distribution<double> exp_{1.0};

    exch::OrderBook book_;
    exch::Events ev_;
    int md_fd_ = -1, ord_fd_ = -1;
    sockaddr_in md_addr_{}, client_{};
    uint32_t seq_ = 1;
    std::deque<Delayed> inbound_, outbound_;
    std::unordered_map<uint64_t, OrderId> cl_to_id_;
    std::vector<OrderId> bg_ids_, mm_ids_;
    uint64_t next_event_ns_ = 0, next_mm_ns_ = 0, next_snap_ns_ = 0;
    uint64_t bg_events_ = 0, trades_ = 0, p_orders_ = 0, p_fills_ = 0, p_rejects_ = 0;
};

int main(int argc, char** argv) {
    Args a(argc, argv);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    const std::string iface = a.str("iface", "127.0.0.1");

    Market mkt;
    mkt.sigma = a.dbl("sigma", 0.15);
    mkt.rng.seed(static_cast<uint64_t>(a.num("seed", 42)));

    Venue venues[2] = {
        Venue(0, iface, a.num("latency-a-us", 5) * 1000, a.dbl("rate-a", 3000), a.num("mm-refresh-a-ms", 20) * 1'000'000,
              a.dbl("alpha", 0.25), mkt, a.num("seed", 42) + 1),
        Venue(1, iface, a.num("latency-b-us", 150) * 1000, a.dbl("rate-b", 1500), a.num("mm-refresh-b-ms", 60) * 1'000'000,
              a.dbl("alpha", 0.25), mkt, a.num("seed", 42) + 2),
    };

    pin_thread(static_cast<int>(a.num("core", -1)), "exchange");
    Backoff backoff;
    backoff.spin = a.flag("spin");
    const uint64_t run_ns = static_cast<uint64_t>(a.num("seconds", 0)) * 1'000'000'000ULL;
    const uint64_t start = now_ns();
    uint64_t next_stats = start + 5'000'000'000ULL;
    std::printf("exchange up: %s %s:%u (orders :%u) | %s %s:%u (orders :%u)\n",
                kVenues[0].name, kVenues[0].mcast_group, kVenues[0].mcast_port, kVenues[0].order_port,
                kVenues[1].name, kVenues[1].mcast_group, kVenues[1].mcast_port, kVenues[1].order_port);
    std::fflush(stdout);

    while (g_running) {
        const uint64_t now = now_ns();
        mkt.advance(now);
        bool busy = false;
        for (auto& v : venues) busy |= v.poll(now);
        if (busy) backoff.reset(); else backoff.idle_wait();
        if (now >= next_stats) {
            for (auto& v : venues) v.print_stats();
            std::fflush(stdout);
            next_stats = now + 5'000'000'000ULL;
        }
        if (run_ns && now - start > run_ns) break;
    }
    for (auto& v : venues) v.print_stats();
    return 0;
}
