// Tests for the new concurrent primitives:
//   mpsc_queue, lf_hashmap, l3_order_book.
//
// Linked into the existing test_runner via run_concurrent_tests().
#include "../include/lf_hashmap.hpp"
#include "../include/l3_order_book.hpp"
#include "../include/mpsc_queue.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <set>
#include <thread>
#include <vector>

using namespace vpin;

static int passed = 0, failed = 0;
#define EXPECT(cond) do { \
    if (cond) { ++passed; } \
    else { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++failed; } \
} while (0)

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr int kIters = 5'000;
#else
constexpr int kIters = 50'000;
#endif

// ---------- MPSC ----------
static void test_mpsc_basic() {
    auto q = std::make_unique<MpscQueue<int, 16>>();
    EXPECT(q->approx_size() == 0);
    for (int i = 0; i < 16; ++i) EXPECT(q->try_push(i));
    EXPECT(!q->try_push(999));            // full
    int v = -1;
    for (int i = 0; i < 16; ++i) {
        EXPECT(q->try_pop(v));
        EXPECT(v == i);
    }
    EXPECT(!q->try_pop(v));
}

static void test_mpsc_n_producers() {
    constexpr int N_PROD = 4;
    auto q = std::make_unique<MpscQueue<int, 1024>>();
    std::atomic<int> next_value{0};
    std::vector<std::thread> producers;
    for (int p = 0; p < N_PROD; ++p) {
        producers.emplace_back([&]{
            int v;
            while ((v = next_value.fetch_add(1, std::memory_order_relaxed)) < kIters) {
                while (!q->try_push(v)) std::this_thread::yield();
            }
        });
    }
    std::set<int> seen;
    int got;
    while (static_cast<int>(seen.size()) < kIters) {
        if (q->try_pop(got)) seen.insert(got);
        else                 std::this_thread::yield();
    }
    for (auto& t : producers) t.join();
    EXPECT(static_cast<int>(seen.size()) == kIters);
    EXPECT(*seen.begin() == 0);
    EXPECT(*seen.rbegin() == kIters - 1);
}

// ---------- LfHashMap ----------
static void test_lf_hashmap_basic() {
    auto m = std::make_unique<LfHashMap<std::uint64_t, int, 64>>();
    int v;
    EXPECT(!m->find(42, v));
    EXPECT(m->insert(42, 100));
    EXPECT(m->find(42, v) && v == 100);
    EXPECT(m->insert(42, 200));         // update
    EXPECT(m->find(42, v) && v == 200);
    EXPECT(m->erase(42));
    EXPECT(!m->find(42, v));
    EXPECT(!m->erase(42));              // already gone
    EXPECT(m->size() == 0);
}

static void test_lf_hashmap_collisions() {
    // Force collisions by inserting many keys into a small table.
    auto m = std::make_unique<LfHashMap<std::uint64_t, int, 64>>();
    for (int i = 1; i <= 40; ++i) EXPECT(m->insert(i, i * 10));
    int v;
    for (int i = 1; i <= 40; ++i) EXPECT(m->find(i, v) && v == i * 10);
    EXPECT(m->size() == 40);
    // Erase even keys; odd keys should still be findable.
    for (int i = 2; i <= 40; i += 2) EXPECT(m->erase(i));
    for (int i = 1; i <= 40; ++i) {
        const bool present = m->find(i, v);
        if (i % 2 == 1) EXPECT(present);
        else            EXPECT(!present);
    }
}

static void test_lf_hashmap_concurrent() {
    // Capacity sized for ≤ 70% load with the chosen kIters total inserts.
    auto m = std::make_unique<LfHashMap<std::uint64_t, int, 1u << 17>>();
    constexpr int N_THREADS = 4;
    const int per_thread = kIters / N_THREADS;
    std::vector<std::thread> ts;
    for (int t = 0; t < N_THREADS; ++t) {
        ts.emplace_back([&, t]{
            for (int i = 0; i < per_thread; ++i) {
                const std::uint64_t k = static_cast<std::uint64_t>(t) * per_thread + i + 1;
                m->insert(k, static_cast<int>(k));
            }
        });
    }
    for (auto& th : ts) th.join();
    int v;
    int found = 0;
    for (int t = 0; t < N_THREADS; ++t) {
        for (int i = 0; i < per_thread; ++i) {
            const std::uint64_t k = static_cast<std::uint64_t>(t) * per_thread + i + 1;
            if (m->find(k, v) && v == static_cast<int>(k)) ++found;
        }
    }
    EXPECT(found == N_THREADS * per_thread);
}

// ---------- L3 OrderBook ----------
static void test_l3_basic() {
    auto book = std::make_unique<L3OrderBook<1024>>();
    Order* o1 = book->add_order(/*id=*/1, /*side=*/0, /*px=*/10000, /*qty=*/100);
    Order* o2 = book->add_order(2, 0, 10000, 50);
    Order* o3 = book->add_order(3, 0,  9999, 200);
    EXPECT(o1 && o2 && o3);

    std::int64_t bb_px = 0, bb_qty = 0;
    EXPECT(book->best_bid(bb_px, bb_qty));
    EXPECT(bb_px == 10000);
    EXPECT(bb_qty == 150);   // 100 + 50

    // o1 is at front of FIFO at 10000.
    EXPECT(book->queue_ahead(1) == 0);
    EXPECT(book->queue_ahead(2) == 100);    // 100 ahead of o2
    EXPECT(book->queue_ahead(3) == 0);      // alone at 9999

    // Cancel o1; o2 becomes the head.
    EXPECT(book->cancel_order(1));
    EXPECT(book->queue_ahead(2) == 0);

    // exec_at consumes the head (o2).
    EXPECT(book->exec_at(0, 10000, 50) == 2);
    EXPECT(book->bid_levels() == 1);   // 10000 level gone, 9999 remains

    // Modify down preserves queue position.
    EXPECT(book->modify_order(3, 100));
    EXPECT(book->best_bid(bb_px, bb_qty));
    EXPECT(bb_qty == 100);

    EXPECT(book->live_orders() == 1);
}

void run_concurrent_tests() {
    test_mpsc_basic();
    test_mpsc_n_producers();
    test_lf_hashmap_basic();
    test_lf_hashmap_collisions();
    test_lf_hashmap_concurrent();
    test_l3_basic();
    std::printf("[concurrent] passed=%d failed=%d\n", passed, failed);
}

int main() {
    run_concurrent_tests();
    return 0;
}