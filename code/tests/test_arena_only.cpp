// /tmp/test_arena_only.cpp
#include "arena.hpp"
#include "arena_training.hpp"
#include <cassert>
#include <cstdio>
#include <string>
using namespace vpin;
struct Tag
{
    /* data */
    int v;
    // explicit block the int to Tag
    explicit Tag(int x) : v(x) {}
};

struct Orders
{
    /* data */
    int id;
    double price;
    int qty;
    Orders(int i, double p, int q) : id(i), price(p), qty(q) {}
};

struct Trade
{
    /* data */
    long ts;
    double px;
    Trade(long t, double p) : ts(t), px(p) {}
};



int main() {
    PoolAllocator<Tag, 8> pool;
    PoolAllocator<Orders, 1024> orders_pool;
    PoolAllocator<Trade, 1024> trade_pool;

    Orders* ol = orders_pool.allocate(1, 100.5, 10);
    assert(ol->id == 1);
    assert(ol->price == 100.5);
    assert(ol->qty == 10);
    assert(orders_pool.available() == 1023);
    orders_pool.deallocate(ol);
    assert(orders_pool.available() == 1024);

    Trade* t = trade_pool.allocate(1234567890, 444.5);
    assert(t->ts == 1234567890);
    assert(t->px == 444.5);
    assert(trade_pool.available() == 1023);
    assert(trade_pool.capacity() == 1024);
    trade_pool.deallocate(t);
    assert(trade_pool.available() == 1024);


    assert(pool.available() == 8);

    Tag* a = pool.allocate(33);
    assert(a->v == 33);
    assert(pool.available() == 7);

    Tag* b = pool.allocate(7);
    assert(b->v == 7);
    assert(pool.available() == 6);

    pool.deallocate(a);
    assert(pool.available() == 7);
    pool.deallocate(b);
    assert(pool.available() == 8);

    // ========================================================================
    // Training section — practice each C++ concept used in arena.hpp
    // ========================================================================
    using namespace vpin::training;

    // -------- 1. BumpAllocator: per-frame arena ------------------------------
    // One pool can hold any type; no per-object free, only bulk reset().
    {
        BumpAllocator<1024> bump;
        int*    n = bump.allocate<int>(42);
        double* d = bump.allocate<double>(3.14);
        Tag*    t = bump.allocate<Tag>(7);

        assert(*n == 42);
        assert(*d == 3.14);
        assert(t->v == 7);

        // d must be 8-byte aligned because allocate() rounded up to alignof(double).
        assert(reinterpret_cast<std::uintptr_t>(d) % alignof(double) == 0);

        std::printf("[bump] used=%zu cap=%zu\n", bump.used(), bump.capacity());
        bump.reset();
        assert(bump.used() == 0);
    }

    // -------- 2. StackArena: arena on the stack, zero heap -------------------
    // Whole arena lives in the enclosing stack frame; cleaned up on scope exit.
    {
        StackArena<Tag, 4> stack;
        Tag* x = stack.allocate(100);
        Tag* y = stack.allocate(200);
        assert(x->v == 100 && y->v == 200);
        assert(stack.used() == 2);
        std::printf("[stack] used=%zu cap=%zu\n", stack.used(), stack.capacity());
    } // stack destructor runs here — y, x destroyed in reverse order

    // -------- 3. ManualLifetime: placement-new + ~T() in isolation -----------
    // Same byte buffer, multiple object lifetimes back-to-back.
    {
        ManualLifetime<std::string> slot;
        assert(!slot.alive());

        slot.construct("hello");
        assert(slot.alive());
        assert(*slot.get() == "hello");
        slot.destroy();
        assert(!slot.alive());

        // Reuse the same memory — the core mechanic of any pool.
        slot.construct("world!");
        assert(*slot.get() == "world!");
        // Skipping destroy() is fine here — the dtor will clean up on scope exit.
    }

    // -------- 4. Perfect forwarding: watch copies / moves --------------------
    {
        ForwardTracker src;

        // lvalue -> copy
        ForwardTracker a = make_good(src);
        assert(a.copies == 1 && a.moves == 0);

        // rvalue (after std::move) -> move
        ForwardTracker b = make_good(std::move(src));
        assert(b.copies == 0 && b.moves == 1);

        // make_bad downgrades rvalue to lvalue inside its body -> forces copy
        ForwardTracker c = make_bad(ForwardTracker{});
        assert(c.copies == 1 && c.moves == 0);

        std::printf("[forward] good(rvalue): copies=%d moves=%d (expect 0,1)\n",
                    b.copies, b.moves);
        std::printf("[forward] bad (rvalue): copies=%d moves=%d (expect 1,0)\n",
                    c.copies, c.moves);
    }

    // -------- 5. reverse_for: i-- > 0 idiom packaged -------------------------
    {
        int sum = 0;
        reverse_for(5, [&](std::size_t i) { sum = sum * 10 + (int)i; });
        // i visits 4, 3, 2, 1, 0 -> sum = 43210
        assert(sum == 43210);
        std::printf("[reverse_for] sum=%d (expect 43210)\n", sum);
    }

    // -------- 6. sizeof / alignof: type size and alignment -------------------
    {
        std::printf("[sizeof]  int=%zu  double=%zu  Tag=%zu  Orders=%zu\n",
                    sizeof(int), sizeof(double), sizeof(Tag), sizeof(Orders));
        std::printf("[alignof] int=%zu  double=%zu  Tag=%zu  Orders=%zu\n",
                    alignof(int), alignof(double), alignof(Tag), alignof(Orders));
        // Orders aligns to 8 because of its double field; sizeof reflects padding.
    }

    // -------- 7. constexpr: compile-time evaluation --------------------------
    {
        // capacity() is constexpr — usable as a template / array-size argument.
        constexpr std::size_t N = StackArena<Tag, 16>::capacity();
        static_assert(N == 16, "capacity must be 16 at compile time");

        int arr[N];   // legal: N is a compile-time constant
        (void)arr;
    }

    std::printf("ok - all training sections passed\n");
}

