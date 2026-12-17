// Lock-free single-producer / single-consumer ring buffer.
//
// - Capacity is a power of two, so index wrap is a mask, not a modulo.
// - Head and tail live on separate cache lines (no false sharing between the two cores).
// - Each side keeps a cached copy of the other side's index and only re-reads the shared
//   atomic when the cache says the ring looks full/empty. This cuts cross-core cache traffic.
// - Only acquire/release ordering is used: no locks, no CAS, no syscalls.
// - The object is trivially placeable in shared memory (std::atomic<uint64_t> is lock-free
//   and address-free), which is how the OMS log ring crosses process boundaries.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include "hft/types.hpp"

namespace hft {

template <typename T, size_t Capacity>
class SpscRing {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");
    static_assert(std::atomic<uint64_t>::is_always_lock_free);

public:
    SpscRing() = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    // Producer side ------------------------------------------------------------
    bool try_push(const T& v) noexcept {
        const uint64_t head = head_.load(std::memory_order_relaxed);
        if (head - tail_cache_ >= Capacity) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head - tail_cache_ >= Capacity) return false;   // full
        }
        slots_[head & kMask] = v;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Consumer side ------------------------------------------------------------
    bool try_pop(T& out) noexcept {
        const uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_cache_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail == head_cache_) return false;              // empty
        }
        out = slots_[tail & kMask];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    size_t size_approx() const noexcept {
        return static_cast<size_t>(head_.load(std::memory_order_acquire) -
                                   tail_.load(std::memory_order_acquire));
    }
    static constexpr size_t capacity() { return Capacity; }

private:
    static constexpr uint64_t kMask = Capacity - 1;

    alignas(kCacheLine) std::atomic<uint64_t> head_{0};   // written by producer
    uint64_t tail_cache_{0};                              // producer's view of tail
    alignas(kCacheLine) std::atomic<uint64_t> tail_{0};   // written by consumer
    uint64_t head_cache_{0};                              // consumer's view of head
    alignas(kCacheLine) T slots_[Capacity];
};

} // namespace hft
