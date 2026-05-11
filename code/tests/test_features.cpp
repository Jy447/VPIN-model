#include "../include/features.hpp"
#include "../include/order_book.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace vpin;

static int passed = 0, failed = 0;
#define EXPECT(cond) do { \
    if (cond) { ++passed; } \
    else { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++failed; } \
} while (0)
#define EXPECT_NEAR(a, b, eps) EXPECT(std::fabs((a) - (b)) < (eps))

static void test_microprice_obi() {
    OrderBook book;
    FeatureEngine f{0.01};

    // Heavy bid → microprice should lean toward ask (Stoikov 2018 logic).
    book.apply(Side::Bid, 10000, 10000);
    book.apply(Side::Ask, 10002, 100);
    auto s = f.on_book_update(book, 1);
    EXPECT(s.valid);
    EXPECT_NEAR(s.mid, 100.01, 1e-9);
    EXPECT(s.microprice > s.mid);   // tilts toward ask
    EXPECT(s.obi > 0.9);            // strong bid pressure

    // Symmetric book.
    //   first-order microprice: == mid exactly (size weights cancel)
    //   Stoikov table:          ~mid; the offline-fit adjustment is tiny
    //                           but data-dependent, so allow up to a few ticks
    OrderBook book2;
    FeatureEngine f2{0.01};
    book2.apply(Side::Bid, 10000, 500);
    book2.apply(Side::Ask, 10002, 500);
    auto s2 = f2.on_book_update(book2, 1);
#if VPIN_HAVE_STOIKOV_TABLE
    EXPECT_NEAR(s2.microprice, s2.mid, 0.05);   // ≤ ~5 ticks for AAPL-fit table
#else
    EXPECT_NEAR(s2.microprice, s2.mid, 1e-9);
#endif
    EXPECT_NEAR(s2.obi, 0.0, 1e-9);
}

static void test_ofi_sign() {
    OrderBook book;
    FeatureEngine f{0.01};

    book.apply(Side::Bid, 10000, 100);
    book.apply(Side::Ask, 10002, 100);
    f.on_book_update(book, 1);

    // Bid size grows → OFI should rise.
    book.apply(Side::Bid, 10000, 200);
    auto s = f.on_book_update(book, 2);
    EXPECT(s.ofi > 0.0);

    // Ask size grows → OFI should fall.
    book.apply(Side::Ask, 10002, 300);
    auto s2 = f.on_book_update(book, 3);
    EXPECT(s2.ofi < s.ofi);
}

static void test_trade_rate() {
    OrderBook book;
    FeatureEngine f{0.01};
    book.apply(Side::Bid, 10000, 100);
    book.apply(Side::Ask, 10002, 100);

    // 1 trade per millisecond → ~1000 Hz steady state.
    for (std::uint64_t t = 1; t < 5000; ++t) {
        f.on_trade(t * 1'000'000);  // ns
    }
    auto s = f.on_book_update(book, 5'000'000'000);
    EXPECT(s.trade_rate_hz > 800.0 && s.trade_rate_hz < 1200.0);
}

void run_feature_tests() {
    test_microprice_obi();
    test_ofi_sign();
    test_trade_rate();
    std::printf("[features]   passed=%d failed=%d\n", passed, failed);
}
