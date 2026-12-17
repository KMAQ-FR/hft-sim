// OMS logger: a separate process that drains the engine's shared-memory log ring to disk.
// Keeping file I/O out of the trading process means a slow disk can never stall an order.
#include <csignal>
#include <cstdio>
#include <string>
#include <thread>
#include <sys/stat.h>
#include "hft/config.hpp"
#include "hft/oms_log.hpp"
#include "hft/sys.hpp"

using namespace hft;

static volatile std::sig_atomic_t g_running = 1;
static void on_signal(int) { g_running = 0; }

int main(int argc, char** argv) {
    Args a(argc, argv);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    const std::string dir = a.str("dir", "logs");
    ::mkdir(dir.c_str(), 0755);

    LogShm* shm = shm_attach<LogRing>(kLogShmName);
    std::FILE* orders = std::fopen((dir + "/orders.csv").c_str(), "w");
    std::FILE* signals = std::fopen((dir + "/signals.csv").c_str(), "w");
    if (!orders || !signals) { std::perror("fopen"); return 1; }
    std::fprintf(orders, "ts_ns,event,venue,side,cl_ord_id,price,qty,position,pnl,mid,latency_ns,risk_reason\n");
    std::fprintf(signals, "ts_ns,mid,f_microprice,f_imbalance,f_ofi,f_tradeflow,forecast,position,pnl\n");
    std::printf("oms_logger attached to /dev/shm%s, writing %s/orders.csv and %s/signals.csv\n", kLogShmName, dir.c_str(), dir.c_str());
    std::fflush(stdout);

    static const char* venue_names[] = {kVenues[0].name, kVenues[1].name};
    uint64_t n_orders = 0, n_signals = 0;
    LogRecord r;
    for (;;) {
        bool got = false;
        while (shm->ring.try_pop(r)) {
            got = true;
            if (r.type == LOG_SIGNAL) {
                ++n_signals;
                std::fprintf(signals, "%llu,%.2f,%.5f,%.5f,%.5f,%.5f,%.5f,%lld,%.2f\n", (unsigned long long)r.ts_ns, r.mid,
                             r.f[0], r.f[1], r.f[2], r.f[3], r.forecast, (long long)r.position, r.pnl);
            } else {
                ++n_orders;
                std::fprintf(orders, "%llu,%c,%s,%s,%llu,%.2f,%d,%lld,%.2f,%.2f,%llu,%u\n", (unsigned long long)r.ts_ns, r.type,
                             r.venue < kNumVenues ? venue_names[r.venue] : "-", r.side == 0 ? "BUY" : "SELL",
                             (unsigned long long)r.cl_ord_id, r.price * kTickSize, r.qty, (long long)r.position, r.pnl,
                             r.mid * kTickSize, (unsigned long long)r.latency_ns, r.reason);
            }
        }
        if (!got) {
            if (!g_running || shm->producer_done.load(std::memory_order_acquire)) {
                while (shm->ring.try_pop(r)) {}  // nothing left in practice; producer is done
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    std::fclose(orders);
    std::fclose(signals);
    std::printf("oms_logger: wrote %llu order events, %llu signal samples (engine dropped %llu)\n",
                (unsigned long long)n_orders, (unsigned long long)n_signals, (unsigned long long)shm->dropped.load());
    return 0;
}
