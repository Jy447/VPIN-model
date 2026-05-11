#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

// Multi-producer / single-consumer lock-free bounded queue.
// Vyukov-style sequence-numbered cells; works as MPMC too but we lock the
// dequeue side for SC since the production use is fan-in (N feed sockets
// pushing into one strategy thread).
//
// Capacity must be a power of two so the index wrap is a mask, not a mod.
//
// Each cell carries an atomic sequence:
//   seq == pos               → cell is free, producer can claim
//   seq == pos + 1           → cell holds a value, consumer can dequeue
//   seq == pos + Capacity    → cell has been consumed, ready for next round
//
// Memory ordering: producer claims via CAS on enqueue_pos_ with relaxed,
// publishes data with release on cell.seq.  Consumer reads cell.seq with
// acquire to synchronize with the producer's release.

namespace vpin {

#ifdef __cpp_lib_hardware_interference_size
inline constexpr std::size_t kMpscCacheLine = std::hardware_destructive_interference_size;
#else
inline constexpr std::size_t kMpscCacheLine = 64;
#endif

template <class T, std::size_t Capacity>
class MpscQueue {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of two");
    static_assert(Capacity > 2, "Capacity must be >= 2");

    struct alignas(kMpscCacheLine) Cell
    {
        std::atomic<std::size_t> seq;
        T value;
    };

public:
    MpscQueue() {
        for(std::size_t i = 0; i < Capacity; ++i) {
            cells_[i].seq.store(i, std::memory_order_relaxed);
        }
    }

    MpscQueue(const MpscQueue&)            = delete;
    MpscQueue& operator=(const MpscQueue&) = delete;
    
    bool try_push(const T& v) noexcept {
        Cell* cell;
        std::size_t pos = enqueue_ps_.load(std::memory_order_relaxed);
        for(;;) {
            cell = &cells_[pos & (Capacity - 1)];
            const std::size_t seq = cell->seq.load(std::memory_order_acquire);
            const std::intptr_t diff = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);
            if (diff == 0) {
                if(enqueue_ps_.compare_exchange_weak(
                    pos, pos + 1,
                    std::memory_order_relaxed, std::memory_order_relaxed
                )) {
                    break;
                }
            } else if (diff < 0) {
                return false;
            } else {
                pos = enqueue_ps_.load(std::memory_order_relaxed);
            }
        }
        cell->value = v;
        cell->seq.store(pos + 1, std::memory_order_release);
        return true;

    }

    bool try_pop(T& out) noexcept {
        Cell* cell = &cells_[dequeue_ps_ & (Capacity - 1)];
        const std::size_t seq = cell->seq.load(std::memory_order_acquire);
        const std::intptr_t diff = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t> (dequeue_ps_ + 1);
        if (diff < 0) return false;
        out = cell->value;
        const std::size_t old_pos = dequeue_ps_;
        ++dequeue_ps_;
        cell->seq.store(old_pos + Capacity, std::memory_order_release);
        return true;
    }

    std::size_t approx_size() const noexcept {
        const auto e = enqueue_ps_.load(std::memory_order_acquire);
        return e - dequeue_ps_;
    }
   

private:
    alignas(kMpscCacheLine) std::array<Cell, Capacity> cells_{};
    alignas(kMpscCacheLine) std::atomic<std::size_t>   enqueue_ps_{0};
    alignas(kMpscCacheLine) std::size_t                dequeue_ps_{0};
};

} // namespace vpin
