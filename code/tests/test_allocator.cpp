#include "../include/arena.hpp"
#include "../include/spsc_ring.hpp"
#include <cassert>
#include <cstdio>
#include <thread>

using namespace vpin;

static int passed = 0, failed = 0;
#define EXPECT(cond) do { \
    if (cond) { ++passed; } \
    else { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++failed; } \
} while (0)

struct Tag { int v; explicit Tag(int x) : v(x) {} };

static void test_pool_alloc() {
    PoolAllocator<Tag, 8> pool;
    EXPECT(pool.available() == 8);

    Tag* a = pool.allocate(42);
    EXPECT(a->v == 42);
    EXPECT(pool.available() == 7);

    Tag* b = pool.allocate(7);
    EXPECT(b->v == 7);

    pool.deallocate(a);
    EXPECT(pool.available() == 7);
    pool.deallocate(b);
    EXPECT(pool.available() == 8);
}

static void test_spsc_basic() {
    SpscRing<int, 8> r;
    EXPECT(r.size() == 0);
    for (int i = 0; i < 7; ++i) EXPECT(r.try_push(i));
    EXPECT(r.try_push(100));            // capacity reached at 8
    EXPECT(!r.try_push(999));           // full

    int v;
    for (int i = 0; i < 8; ++i) {
        EXPECT(r.try_pop(v));
        EXPECT(v == (i < 7 ? i : 100));
    }
    EXPECT(!r.try_pop(v));
}

static void test_spsc_threaded() {
    SpscRing<int, 1024> r;
    constexpr int N = 100'000;
    std::thread prod([&]{
        for (int i = 0; i < N; ++i) {
            while (!r.try_push(i)) std::this_thread::yield();
        }
    });
    int last = -1, count = 0, v;
    while (count < N) {
        if (r.try_pop(v)) {
            EXPECT(v == last + 1);
            last = v;
            ++count;
        } else {
            std::this_thread::yield();
        }
    }
    prod.join();
    EXPECT(count == N);
}

void run_alloc_tests() {
    test_pool_alloc();
    test_spsc_basic();
    test_spsc_threaded();
    std::printf("[alloc/spsc] passed=%d failed=%d\n", passed, failed);
}

extern void run_book_tests();
extern void run_feature_tests();

int main() {
    run_alloc_tests();
    run_book_tests();
    run_feature_tests();
    return 0;
}
