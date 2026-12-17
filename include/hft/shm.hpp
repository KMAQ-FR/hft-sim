// POSIX shared memory holding an SpscRing, so a separate logger process can drain OMS events
// without the trading thread ever touching a file descriptor or blocking on disk I/O.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <chrono>
#include "hft/spsc_ring.hpp"

namespace hft {

template <typename Ring>
struct ShmBlock {
    static constexpr uint64_t kMagic = 0x48465453494D3031ULL; // "HFTSIM01"
    alignas(kCacheLine) std::atomic<uint64_t> magic{0};
    std::atomic<uint64_t> dropped{0};          // records lost because the ring was full
    std::atomic<uint32_t> producer_done{0};
    Ring ring;
};

// Creates a fresh segment (unlinking any stale one). Used by the producer (engine).
template <typename Ring>
ShmBlock<Ring>* shm_create(const std::string& name) {
    ::shm_unlink(name.c_str());
    int fd = ::shm_open(name.c_str(), O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd < 0) throw std::runtime_error("shm_open create failed: " + name);
    if (::ftruncate(fd, sizeof(ShmBlock<Ring>)) != 0) { ::close(fd); throw std::runtime_error("ftruncate"); }
    void* p = ::mmap(nullptr, sizeof(ShmBlock<Ring>), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) throw std::runtime_error("mmap failed");
    auto* blk = new (p) ShmBlock<Ring>();            // placement-construct the ring
    blk->magic.store(ShmBlock<Ring>::kMagic, std::memory_order_release);
    return blk;
}

// Attaches to an existing segment, waiting for the producer to create it. Used by the logger.
template <typename Ring>
ShmBlock<Ring>* shm_attach(const std::string& name, int timeout_ms = 30000) {
    for (int waited = 0; waited < timeout_ms; waited += 50) {
        int fd = ::shm_open(name.c_str(), O_RDWR, 0600);
        if (fd >= 0) {
            void* p = ::mmap(nullptr, sizeof(ShmBlock<Ring>), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            ::close(fd);
            if (p == MAP_FAILED) throw std::runtime_error("mmap failed");
            auto* blk = static_cast<ShmBlock<Ring>*>(p);
            if (blk->magic.load(std::memory_order_acquire) == ShmBlock<Ring>::kMagic) return blk;
            ::munmap(p, sizeof(ShmBlock<Ring>));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    throw std::runtime_error("timed out waiting for shared memory segment " + name);
}

} // namespace hft
