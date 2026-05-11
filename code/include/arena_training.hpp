#pragma once
// arena_training.hpp — minimal examples that break down the C++ concepts used
// in arena.hpp. Don't include this from production code.

#include <cstddef>
#include <cstdint>
#include <new>
#include <cassert>
#include <utility>

namespace vpin::training {

// ============================================================================
// 1. BumpAllocator — the simplest arena
//    Concepts: ::operator new[] / placement-new / std::byte* / alignof / alignment math
//    Behavior: allocate-only; no per-object free; reset() drops everything at once
//    Use case: per-frame / per-request scratch storage (game frame, HTTP request)
// ============================================================================
template <std::size_t Bytes>
class BumpAllocator {
public:
    // BumpAllocator() {
    //     storage_ = static_cast<std::byte*>(
    //         ::operator new[](Bytes, std::align_val_t{alignof(std::max_align_t)}));
    // }
    BumpAllocator()
        : storage_(static_cast<std::byte*>(
            ::operator new[](Bytes, std::align_val_t{alignof(std::max_align_t)}))) 
    {}

    BumpAllocator(const BumpAllocator&) = delete;
    BumpAllocator& operator=(const BumpAllocator&) = delete;
    ~BumpAllocator() {
        ::operator delete[](storage_, std::align_val_t(alignof(std::max_align_t)));
    }

    BumpAllocator(BumpAllocator&& other) noexcept
        : storage_(other.storage_), offset_(other.offset_) {
            other.storage_ = nullptr;
            other.offset_ = 0;
        }
    
    BumpAllocator& operator=(BumpAllocator&& other) noexcept {
        if (this != &other) {
            :: operator delete[](storage_, std::aligned_val_t(alignof(std::max_align_t)));
            storage_ = other.storage_;
            offset_ = other.offset_;
            other.storage_ = nullptr;
            other.offset_ = 0;
        }
        return *this;
    }

    template <class T, class... Args>
    T* allocate(Args&&... args) {
        std::size_t aligned_offset = (offset_ + alignof(T) - 1) & ~(alignof(T) - 1);
        assert(aligned_offset + sizeof(T) <= Bytes && "bump allocator out of memory");
        T* p  = reinterpret_cast<T*>(storage_ + aligned_offset);
        offset_ = aligned_offset + sizeof(T);
        return ::new (p) T(std::forward<Args>(args)...);
    }

    void reset() noexcept {offset_ = 0;}
    std::size_t used() const noexcept {return offset_; }
    static constexpr std::size_t capacity() noexcept {return Bytes; }


private:
    std::byte* storage_{nullptr};
    std::size_t offset_{0};
};

template <std::size_t Bytes>
class Arena_Test {
public:
    char buffer[Bytes];
};

// ============================================================================
// 2. StackArena — arena on the stack, zero heap allocation
//    Concepts: alignas + std::byte array (raw aligned storage on the stack)
//    Behavior: lifetime tied to enclosing scope; everything dies on return
//    Use case: small per-function scratch pools
// ============================================================================
template <class T, std::size_t N>
class StackArena {
public:
    StackArena() = default;
    StackArena(const StackArena&) = delete;
    StackArena& operator=(const StackArena&) = delete;

    template <class... Args>
    T* allocate(Args&&... args) {
        assert(used_ < N && "stack arena exhausted - increase N");
        T* p = reinterpret_cast<T*>(&storage_[used_ * sizeof(T)]);
        ++used_;
        return ::new (p) T(std::forward<Args>(args)...);
    }

    ~StackArena() {
        for(std::size_t i = used_; i-- > 0;) {
            reinterpret_cast<T*>(&storage_[i * sizeof(T)])->~T();
        }
    }

    std::size_t used() const noexcept {return used_; }
    static constexpr std::size_t capacity() noexcept {return N; }

private:
    alignas(T) std::byte storage_[sizeof(T) * N];
    std::size_t used_{0};
};


// ============================================================================
// 3. ManualLifetime — fully decouple memory lifetime from object lifetime
//    Concepts: placement-new + p->~T() in their cleanest form
//    Use case: same trick std::optional / std::variant use internally
// ============================================================================
template <class T>
class ManualLifetime {
public:
    ManualLifetime() = default;
    ManualLifetime(const ManualLifetime&) = delete;
    ManualLifetime& operator=(const ManualLifetime&) = delete;

    template <class... Args>
    void construct(Args&&... args) {
        assert(!alive_);
        ::new (storage_) T(std::forward<Args>(args)...);
        alive_ = true;
    }

    void destroy() noexcept {
        assert(alive_);
        get()->~T();
        alive_ = false;
    }

    T* get() noexcept { return reinterpret_cast<T*>(storage_); }
    bool alive() const noexcept { return alive_; }

    ~ManualLifetime() { if (alive_) destroy(); }

private:
    alignas(T) std::byte storage_[sizeof(T)];
    bool alive_{false};
};


// ============================================================================
// 4. ForwardTracker — make perfect forwarding observable
//    Concepts: lvalue vs rvalue, copy vs move, std::forward
//    Counters tick on each copy/move so a test can assert which path ran.
// ============================================================================
struct ForwardTracker {
    int copies = 0;
    int moves  = 0;

    ForwardTracker() = default;
    ForwardTracker(const ForwardTracker& o) noexcept
        : copies(o.copies + 1), moves(o.moves) {}
    ForwardTracker(ForwardTracker&& o) noexcept
        : copies(o.copies), moves(o.moves + 1) {}
};

// Wrong: x is a named lvalue inside the body — caller's rvalue is downgraded.
template <class T>
T make_bad(T&& x) {
    return T(x);
}

// Right: std::forward restores the original value category.
template <class T>
T make_good(T&& x) {
    return T(std::forward<T>(x));
}


// ============================================================================
// 5. reverse_for — wrap the i-- > 0 idiom into a reusable helper
//    Concepts: constexpr function / forwarding reference + callable (lambda OK)
// ============================================================================
template <class F>
constexpr void reverse_for(std::size_t n, F&& f) {
    for (std::size_t i = n; i-- > 0; ) {
        f(i);
    }
}

} // namespace vpin::training
