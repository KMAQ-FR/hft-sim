// Low-level system helpers: clocks, CPU pinning, real-time priority, memory locking, polling backoff.
#pragma once
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cerrno>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace hft {

// CLOCK_MONOTONIC via the vDSO costs ~20 ns and is comparable across processes on one host,
// which lets the engine measure exchange->engine wire latency. Production systems often use
// calibrated RDTSC (see rdtsc() below) or NIC hardware timestamps instead.
inline uint64_t now_ns() noexcept {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

inline uint64_t rdtsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return now_ns();
#endif
}

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

// Pin the calling thread to one core. Pair with `isolcpus=`/`nohz_full=` kernel args on a real box
// so the scheduler never puts anything else on that core.
inline bool pin_thread(int core, const char* name) {
    if (core < 0) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    if (rc != 0) { std::fprintf(stderr, "[%s] pin to core %d failed: %s\n", name, core, std::strerror(rc)); return false; }
    pthread_setname_np(pthread_self(), name);
    std::fprintf(stderr, "[%s] pinned to core %d\n", name, core);
    return true;
}

inline void try_realtime(const char* name, int prio = 80) {
    sched_param sp{};
    sp.sched_priority = prio;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0)
        std::fprintf(stderr, "[%s] SCHED_FIFO unavailable (needs root/CAP_SYS_NICE) - continuing\n", name);
}

inline void try_mlockall() {
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        std::fprintf(stderr, "[mem] mlockall failed (%s) - page faults possible\n", std::strerror(errno));
}

// Polling strategy. `spin` = pure busy-poll (lowest latency, burns a core: use on an isolated core).
// Otherwise: spin briefly, then sleep, so the demo is usable on a 2-4 core laptop.
struct Backoff {
    bool spin = false;
    uint32_t idle = 0;
    bool slack_set = false;
    void reset() noexcept { idle = 0; }
    void idle_wait() noexcept {
        if (spin) { cpu_relax(); return; }
        if (!slack_set) { prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0); slack_set = true; }  // default 50us slack would dominate
        if (++idle < 2000) { cpu_relax(); return; }
        timespec ts{0, 20'000}; // 20 us
        nanosleep(&ts, nullptr);
    }
};

} // namespace hft
