// Trading engine entry point.
//
// Thread layout (each pinned to its own core with --io-core / --strat-core):
//
//   [network thread]  multicast sockets (venue A, venue B) + order-entry socket
//        |  feed handler: seq-gap detection, L2 book, top-of-book events; exec reports
//        v
//   SPSC lock-free ring (64-byte events, 64K slots)
//        |
//   [strategy thread] signals -> forecaster -> decision -> SOR -> pre-trade risk -> send -> OMS
//        |
//   shared-memory SPSC ring  ->  [oms_logger process] -> logs/*.csv
#include <csignal>
#include <cstdio>
#include <thread>
#include <unistd.h>
#include "hft/config.hpp"
#include "hft/net/udp.hpp"
#include "hft/oms_log.hpp"
#include "hft/spsc_ring.hpp"
#include "hft/sys.hpp"
#include "feed_handler.hpp"
#include "strategy.hpp"

using namespace hft;
using namespace hft::engine;

static std::atomic<bool> g_running{true};
static void on_signal(int) { g_running.store(false); }

using EventRing = SpscRing<Event, 1 << 16>;

int main(int argc, char** argv) {
    Args a(argc, argv);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    const std::string iface = a.str("iface", "127.0.0.1");
    const std::string exch_ip = a.str("exchange-ip", "127.0.0.1");
    const bool spin = a.flag("spin");
    const std::string kill_file = a.str("kill-file", "/tmp/hft_kill");
    ::unlink(kill_file.c_str());
    if (a.flag("mlock")) try_mlockall();

    StrategyParams sp;
    sp.trade = !a.flag("no-trade");
    sp.entry_ticks = a.dbl("entry-ticks", sp.entry_ticks);
    sp.clip = static_cast<Qty>(a.num("clip", sp.clip));
    sp.horizon_ns = a.num("horizon-ms", 50) * 1'000'000ULL;
    sp.max_hold_ns = a.num("max-hold-ms", 300) * 1'000'000ULL;
    sp.latency_cost = a.dbl("latency-cost", sp.latency_cost);
    sp.maker = a.str("mode", "maker") != "taker";
    sp.pull_ticks = a.dbl("pull-ticks", sp.pull_ticks);
    sp.skew_ticks = a.dbl("skew-ticks", sp.skew_ticks);
    sp.stop_ticks = a.dbl("stop-ticks", sp.stop_ticks);
    sp.maker_venue = static_cast<int>(a.num("maker-venue", -1));

    RiskLimits rl;
    rl.max_position = a.num("max-position", rl.max_position);
    rl.max_order_qty = static_cast<Qty>(a.num("max-order-qty", rl.max_order_qty));
    rl.max_loss = a.dbl("max-loss", rl.max_loss);
    rl.max_orders_per_s = a.dbl("max-orders-per-s", rl.max_orders_per_s);

    LogShm* log = nullptr;
    if (!a.flag("no-log")) {
        log = shm_create<LogRing>(kLogShmName);
        std::printf("OMS log ring in shared memory: /dev/shm%s (%zu MB)\n", kLogShmName, sizeof(LogShm) >> 20);
    }

    // --- sockets ---
    int md_fd[kNumVenues];
    FeedHandler feeds[kNumVenues] = {FeedHandler(0), FeedHandler(1)};
    for (int v = 0; v < kNumVenues; ++v) md_fd[v] = net::mcast_receiver(kVenues[v].mcast_group, kVenues[v].mcast_port, iface);
    OrderSender tx;
    tx.fd = net::udp_bound(iface, 0);
    for (int v = 0; v < kNumVenues; ++v) tx.venue_addr[v] = net::make_addr(exch_ip, kVenues[v].order_port);

    auto* ring = new EventRing();     // heap: 4 MB, cache-line aligned slots
    RiskManager risk(rl);
    Oms oms(log);
    Strategy strat(sp, risk, oms, tx);
    std::atomic<uint64_t> ring_full{0};

    // --- network thread ---
    std::thread io([&] {
        pin_thread(static_cast<int>(a.num("io-core", -1)), "net-io");
        Backoff bo; bo.spin = spin;
        alignas(64) uint8_t buf[2048];
        uint64_t next_kill_check = 0;
        while (g_running.load(std::memory_order_relaxed)) {
            bool busy = false;
            for (int v = 0; v < kNumVenues; ++v) {
                for (;;) {
                    ssize_t n = ::recv(md_fd[v], buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    const uint64_t rx = now_ns();              // tick-to-trade clock starts here
                    busy = true;
                    Event ev;
                    if (feeds[v].on_packet(buf, static_cast<size_t>(n), rx, ev) && !ring->try_push(ev))
                        ring_full.fetch_add(1, std::memory_order_relaxed);
                }
            }
            for (;;) {
                ssize_t n = ::recv(tx.fd, buf, sizeof(buf), 0);
                if (n != static_cast<ssize_t>(sizeof(wire::ExecReport))) break;
                busy = true;
                wire::ExecReport er;
                std::memcpy(&er, buf, sizeof(er));
                Event ev{};
                ev.kind = EV_EXEC; ev.venue = er.venue; ev.exec_type = er.type; ev.side = er.side;
                ev.bid_qty = er.qty; ev.ask_qty = er.leaves; ev.bid_px = er.price; ev.id = er.cl_ord_id; ev.rx_ns = now_ns();
                while (!ring->try_push(ev)) cpu_relax();       // never drop an execution report
            }
            const uint64_t now = now_ns();
            if (now >= next_kill_check) {                      // manual kill switch: touch /tmp/hft_kill
                if (::access(kill_file.c_str(), F_OK) == 0 && !risk.killed()) {
                    risk.engage_kill_switch();
                    std::printf("[engine] KILL SWITCH engaged via %s - reduce-only from now on\n", kill_file.c_str());
                }
                next_kill_check = now + 1'000'000'000ULL;
            }
            if (busy) bo.reset(); else bo.idle_wait();
        }
    });

    // --- strategy thread (this thread) ---
    pin_thread(static_cast<int>(a.num("strat-core", -1)), "strategy");
    if (a.flag("realtime")) try_realtime("strategy");
    Backoff bo; bo.spin = spin;
    const uint64_t start = now_ns();
    const uint64_t run_ns = static_cast<uint64_t>(a.num("seconds", 0)) * 1'000'000'000ULL;
    uint64_t next_status = start + 5'000'000'000ULL;
    std::printf("engine up: mode=%s trading=%s horizon=%.0fms entry=%.2f ticks clip=%d max_pos=%lld (Ctrl-C to stop)\n",
                sp.maker ? "maker" : "taker", sp.trade ? "on" : "off (observe only)", sp.horizon_ns / 1e6, sp.entry_ticks, sp.clip, (long long)rl.max_position);
    std::fflush(stdout);

    Event ev;
    while (g_running.load(std::memory_order_relaxed)) {
        if (ring->try_pop(ev)) { strat.on_event(ev, now_ns()); bo.reset(); continue; }
        bo.idle_wait();
        const uint64_t now = now_ns();
        if (now >= next_status) { strat.print_status(now); next_status = now + 5'000'000'000ULL; }
        if (run_ns && now - start > run_ns) g_running.store(false);
    }
    io.join();

    std::printf("\n================ RUN REPORT (%.1fs) ================\n", (now_ns() - start) / 1e9);
    std::printf("\nMARKET DATA\n");
    for (int v = 0; v < kNumVenues; ++v) {
        std::printf("  %-8s packets=%-8llu seq gaps=%-5llu snapshots=%llu\n", kVenues[v].name,
                    (unsigned long long)feeds[v].packets(), (unsigned long long)feeds[v].gaps(),
                    (unsigned long long)feeds[v].snapshots());
        feeds[v].wire_latency().print((std::string("  exch->engine ") + kVenues[v].name).c_str());
    }
    std::printf("  ring full drops=%llu\n", (unsigned long long)ring_full.load());
    strat.print_report();
    if (log) log->producer_done.store(1, std::memory_order_release);
    delete ring;
    return 0;
}
