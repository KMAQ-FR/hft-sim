// Measures one-way latency of the SPSC ring between two threads (producer stamps, consumer measures).
// Run with cores pinned for meaningful numbers:  ./build/bench_ring 2 3
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "hft/latency.hpp"
#include "hft/spsc_ring.hpp"
#include "hft/sys.hpp"

using namespace hft;

struct alignas(64) Msg { uint64_t ts; uint64_t seq; uint8_t pad[48]; };

int main(int argc, char** argv) {
    const int pc = argc > 1 ? std::atoi(argv[1]) : -1, cc = argc > 2 ? std::atoi(argv[2]) : -1;
    auto* ring = new SpscRing<Msg, 4096>();
    constexpr uint64_t N = 2'000'000;
    LatencyHistogram h;
    std::thread consumer([&] {
        pin_thread(cc, "consumer");
        Msg m; uint64_t got = 0;
        while (got < N) if (ring->try_pop(m)) { h.record(now_ns() - m.ts); ++got; }
    });
    pin_thread(pc, "producer");
    const uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < N; ++i) {
        Msg m{now_ns(), i, {}};
        while (!ring->try_push(m)) cpu_relax();
        const uint64_t t = now_ns(); while (now_ns() - t < 300) cpu_relax();   // pace below consumer speed: measure hand-off, not queueing
    }
    consumer.join();
    const double secs = (now_ns() - t0) / 1e9;
    std::printf("SPSC ring: %llu msgs in %.2fs (%.1f M msg/s incl. pacing)\n", (unsigned long long)N, secs, N / secs / 1e6);
    h.print("producer->consumer latency");
    delete ring;
}
