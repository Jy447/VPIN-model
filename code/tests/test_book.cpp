#include "../include/order_book.hpp"
#include <cassert>
#include <cstdio>

using namespace vpin;

static int passed = 0, failed = 0;
#define EXPECT(cond) do { \
    if (cond) { ++passed; } \
    else { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++failed; } \
} while (0)

static void test_book_basic() {
    OrderBook b;
    PriceLevel x{};
    // EXPECT(!b.best_bid(x));
    EXPECT(b.best_bid(x) == false);
    EXPECT(!b.best_ask(x));

    b.apply(Side::Bid, 100, 50);
    b.apply(Side::Bid, 99,  100);
    b.apply(Side::Ask, 102, 30);
    b.apply(Side::Ask, 103, 80);

    EXPECT(b.best_bid(x) && x.price_ticks == 100 && x.total_qty == 50);
    EXPECT(b.best_ask(x) && x.price_ticks == 102 && x.total_qty == 30);

    b.apply(Side::Bid, 100, 0);  // delete top bid
    EXPECT(b.best_bid(x) && x.price_ticks == 99 && x.total_qty == 100);

    b.apply(Side::Ask, 102, 60); // update top ask qty
    EXPECT(b.best_ask(x) && x.price_ticks == 102 && x.total_qty == 60);
}

static void test_top_n() {
    OrderBook b;
    for (int i = 0; i < 5; ++i) b.apply(Side::Bid, 100 - i, 10 + i);
    for (int i = 0; i < 5; ++i) b.apply(Side::Ask, 110 + i, 20 + i);

    int seen = 0;
    b.top_bids(3, [&](PriceLevel l) {
        EXPECT(l.price_ticks == 100 - seen);
        ++seen;
    });
    EXPECT(seen == 3);

    seen = 0;
    b.top_asks(3, [&](PriceLevel l) {
        EXPECT(l.price_ticks == 110 + seen);
        ++seen;
    });
    EXPECT(seen == 3);
}

void run_book_tests() {
    test_book_basic();
    test_top_n();
    std::printf("[order_book] passed=%d failed=%d\n", passed, failed);
}

int main() {
    run_book_tests();
    return 0;
}
