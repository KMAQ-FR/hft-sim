// Minimal self-contained tests (no framework needed): ring buffer, matching engine,
// feed handler gap recovery, risk checks, router, and forecaster convergence.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include "hft/spsc_ring.hpp"
#include "hft/protocol.hpp"
#include "order_book.hpp"
#include "feed_handler.hpp"
#include "forecaster.hpp"
#include "risk.hpp"
#include "sor.hpp"

using namespace hft;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static void test_ring_threaded() {
    auto* r = new SpscRing<uint64_t, 1024>();
    constexpr uint64_t N = 5'000'000;
    std::thread prod([&] { for (uint64_t i = 1; i <= N; ++i) while (!r->try_push(i)) {} });
    uint64_t expect = 1, v;
    while (expect <= N) if (r->try_pop(v)) { if (v != expect) { CHECK(v == expect); break; } ++expect; }
    prod.join();
    CHECK(expect == N + 1);
    delete r;
    std::printf("ok  spsc ring: 5M items in order across threads\n");
}

static void test_matching() {
    exch::OrderBook b; exch::Events ev;
    b.submit(Side::Sell, 101, 100, exch::BACKGROUND, 0, false, ev);
    b.submit(Side::Sell, 101, 50, exch::PARTICIPANT, 7, false, ev);   // behind in time priority
    b.submit(Side::Sell, 102, 200, exch::BACKGROUND, 0, false, ev);
    ev.clear();
    auto r = b.submit(Side::Buy, 101, 120, exch::BACKGROUND, 0, false, ev);
    CHECK(r.filled == 120);
    CHECK(b.qty_at(Side::Sell, 101) == 30);              // first order fully hit, second partly
    bool participant_filled_20 = false;
    for (auto& f : ev.fills) if (f.owner == exch::PARTICIPANT && f.qty == 20 && f.leaves == 30) participant_filled_20 = true;
    CHECK(participant_filled_20);
    ev.clear();
    auto ioc = b.submit(Side::Buy, 102, 500, exch::BACKGROUND, 0, true, ev);
    CHECK(ioc.filled == 230 && ioc.rested == 0);           // IOC sweeps two levels, remainder dies
    CHECK(b.best_ask() == kNoPrice);
    std::printf("ok  matching: price-time priority, partial fills, IOC sweep\n");
}

static size_t packet(uint8_t* buf, uint32_t seq, std::initializer_list<wire::MdMsg> msgs) {
    wire::MdHeader h{seq, 0, static_cast<uint8_t>(msgs.size()), 0, 0};
    std::memcpy(buf, &h, sizeof(h));
    size_t off = sizeof(h);
    for (auto& m : msgs) { std::memcpy(buf + off, &m, sizeof(m)); off += sizeof(m); }
    return off;
}

static void test_feed_gap() {
    engine::FeedHandler fh(0); engine::Event e; uint8_t buf[1024];
    size_t n = packet(buf, 1, {{'C',0,0,0,0}, {'L',0,0,100,9999}, {'L',1,0,200,10001}});
    CHECK(fh.on_packet(buf, n, 1, e) && e.bid_px == 9999 && e.ask_px == 10001 && !e.stale);
    n = packet(buf, 2, {{'L',0,0,300,10000}});
    CHECK(fh.on_packet(buf, n, 2, e) && e.bid_px == 10000 && e.bid_qty == 300);
    n = packet(buf, 5, {{'L',0,0,0,10000}});              // seq 3,4 lost
    CHECK(fh.on_packet(buf, n, 3, e) && e.stale);
    CHECK(fh.gaps() == 2);
    n = packet(buf, 6, {{'C',0,0,0,0}, {'L',0,0,100,9998}, {'L',1,0,100,10002}});
    CHECK(fh.on_packet(buf, n, 4, e) && !e.stale && e.bid_px == 9998);
    std::printf("ok  feed handler: sequence gap -> stale -> snapshot recovery\n");
}

static void test_risk() {
    engine::RiskLimits l; l.max_position = 500; l.collar_ticks = 5; l.burst = 2; l.max_orders_per_s = 1;
    engine::RiskManager r(l);
    CHECK(r.check(Side::Buy, 100, 10000, 0, 0, 0, 0, 10000, 0, 0, 1) == engine::RISK_OK);
    CHECK(r.check(Side::Buy, 100, 10010, 0, 0, 0, 0, 10000, 0, 0, 2) == engine::RISK_PRICE_COLLAR);
    CHECK(r.check(Side::Buy, 100, 10000, 450, 0, 0, 0, 10000, 0, 0, 3) == engine::RISK_MAX_POSITION);
    CHECK(r.check(Side::Buy, 9999, 10000, 0, 0, 0, 0, 10000, 0, 0, 4) == engine::RISK_MAX_ORDER_QTY);
    CHECK(r.check(Side::Buy, 100, 10000, 0, 0, 0, 0, 10000, 0, 0, 5) == engine::RISK_OK);
    CHECK(r.check(Side::Buy, 100, 10000, 0, 0, 0, 0, 10000, 0, 0, 6) == engine::RISK_RATE_LIMIT);  // bucket empty
    r.engage_kill_switch();
    CHECK(r.check(Side::Buy, 100, 10000, 0, 0, 0, 0, 10000, 0, 0, 3'000'000'000ULL) == engine::RISK_KILL_SWITCH);
    CHECK(r.check(Side::Sell, 100, 10000, 200, 0, 0, 0, 10000, 0, 0, 4'000'000'000ULL) == engine::RISK_OK);  // reduce-only allowed
    std::printf("ok  risk: collar, position, size, rate limit, kill switch (reduce-only)\n");
}

static void test_sor() {
    engine::SmartOrderRouter sor(0.002);
    engine::VenueQuote q[kNumVenues];
    q[0] = {true, 10001, 100, 0.10, 5};     // co-located
    q[1] = {true, 10001, 300, 0.05, 150};   // remote: cheaper fee, but 150us * 0.002 = 0.3 ticks latency cost
    engine::ChildOrder out[kNumVenues];
    int n = sor.route(Side::Buy, 250, 10001, q, out);
    CHECK(n == 2 && out[0].venue == 0 && out[0].qty == 100 && out[1].venue == 1 && out[1].qty == 150);
    q[1].px = 10000;                         // remote now a full tick better: goes first
    n = sor.route(Side::Buy, 250, 10001, q, out);
    CHECK(n >= 1 && out[0].venue == 1 && out[0].qty == 250);
    std::printf("ok  smart order router: price, fee and latency-aware split\n");
}

static void test_forecaster() {
    engine::Forecaster fc(10, 1);            // horizon 10 ns, sample every 1 ns (synthetic clock)
    std::mt19937 rng(1); std::normal_distribution<double> g(0, 1);
    double mid = 0; uint64_t t = 0;
    engine::Features f;
    for (int i = 0; i < 60000; ++i) {
        // true process: future move = 0.8 * f2 + noise
        f.f[0] = g(rng) * 0.1; f.f[1] = g(rng) * 0.3; f.f[2] = g(rng); f.f[3] = g(rng) * 0.5;
        for (int k = 0; k < 10; ++k) { fc.observe(f, mid, t); t += 1; }
        mid += 0.8 * f.f[2] + 0.5 * g(rng);
    }
    CHECK(std::fabs(fc.weights()[3] - 0.8) < 0.15);
    CHECK(fc.ic() > 0.5);
    std::printf("ok  forecaster: RLS recovers true OFI weight (%.2f vs 0.80), out-of-sample IC %.2f\n", fc.weights()[3], fc.ic());
}

int main() {
    test_ring_threaded();
    test_matching();
    test_feed_gap();
    test_risk();
    test_sor();
    test_forecaster();
    std::printf(g_fail ? "\n%d CHECK(S) FAILED\n" : "\nall tests passed\n", g_fail);
    return g_fail ? 1 : 0;
}
