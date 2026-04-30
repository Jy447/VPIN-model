#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include <new>
#include <cassert>

// Arena/pool allocator — Project A's primitive.
// Pre-allocates Capacity slots at construction; allocate() pops the freelist,
// deallocate() pushes onto it. O(1), no syscalls, no heap ops at runtime.

namespace vpin {

template <class T, std::size_t Capacity>
class PoolAllocator {
public:
    PoolAllocator() {
        storage_ = static_cast<std::byte*>(
            ::operator new[](sizeof(T) * Capacity, std::align_val_t{alignof(T)}));
        free_.reserve(Capacity);
        for (std::size_t i = Capacity; i-- > 0; ) {
            free_.push_back(reinterpret_cast<T*>(storage_ + i * sizeof(T)));
        }
    }
    PoolAllocator(const PoolAllocator&) = delete;
    PoolAllocator& operator=(const PoolAllocator&) = delete;
    ~PoolAllocator() {
        ::operator delete[](storage_, std::align_val_t{alignof(T)});
    }

    template <class... Args>
    T* allocate(Args&&... args) {
        assert(!free_.empty() && "pool exhausted — increase Capacity");
        T* p = free_.back();
        free_.pop_back();
        return ::new (p) T(std::forward<Args>(args)...);
    }

    void deallocate(T* p) {
        if (!p) return;
        p->~T();
        free_.push_back(p);
    }

    std::size_t available() const noexcept { return free_.size(); }
    static constexpr std::size_t capacity() noexcept { return Capacity; }

private:
    std::byte* storage_{nullptr};
    std::vector<T*> free_;
};

} // namespace vpin
