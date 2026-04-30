// End-to-end live-trading skeleton.
//   feed (synthetic) → SPSC ring → strategy thread → quoter
//
// Build: make
// Run:   ./build/mm                                 (no VPIN sidecar)
//        python3 python/vpin_sidecar.py &           (in another terminal)
//        ./build/mm --vpin-shm /vpin_shm

#include "arena.hpp"
#include "features.hpp"
#include "hdr_lite.hpp"
#include "order_book.hpp"
#include "replay.hpp"
#include "spsc_ring.hpp"
#include "strategy.hpp"
#include "vpin_shmem.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

using namespace vpin;

namespace {

inline std::uint64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Args {
    std::size_t n_events{200'000};
    std::string vpin_shm{};        // empty = no VPIN
    double vpin_kill{0.40};
    double tick_size{0.01};
    bool   verbose{false};
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        if (s == "--n" && i + 1 < argc)             a.n_events = std::stoul(argv[++i]);
        else if (s == "--vpin-shm" && i + 1 < argc) a.vpin_shm = argv[++i];
        else if (s == "--kill" && i + 1 < argc)     a.vpin_kill = std::stod(argv[++i]);
        else if (s == "--tick" && i + 1 < argc)     a.tick_size = std::stod(argv[++i]);
        else if (s == "--verbose")                  a.verbose = true;
    }
    return a;
}

} // namespace

int main(int argc, char** argv) {
    const auto args = parse(argc, argv);

    // ---- shared state ----
    using EventQ = SpscRing<Event, 1u << 16>;
    auto q = std::make_unique<EventQ>();
    std::atomic<bool> stop{false};

    HdrLite<> book_lat;
    HdrLite<> feat_lat;
    HdrLite<> quote_lat;

    // ---- producer thread: synthetic feed ----
    std::thread producer([&]{
        SyntheticFeed feed{/*mid_ticks=*/30'000'00, /*qty=*/500, /*depth=*/10};
        for (std::size_t i = 0; i < args.n_events && !stop.load(std::memory_order_relaxed); ++i) {
            Event e = feed.next();
            while (!q->try_push(e)) std::this_thread::yield();
        }
        stop.store(true, std::memory_order_release);
    });

    // ---- consumer thread: book + features + strategy ----
    std::thread strategy([&]{
        OrderBook            book;
        FeatureEngine        feat{args.tick_size};
        AS2008Quoter         quoter{AS2008Params{
            .gamma = 0.5,
            .sigma = 0.02,            // tune from realized vol of microprice
            .k     = 1.5,
            .horizon_sec = 60.0,
            .tick_size = args.tick_size,
            .max_inventory = 50.0,
        }};

        std::unique_ptr<VpinReader> vpin_reader;
        if (!args.vpin_shm.empty()) {
            try { vpin_reader = std::make_unique<VpinReader>(args.vpin_shm); }
            catch (const std::exception& ex) {
                std::fprintf(stderr, "VPIN shm disabled: %s\n", ex.what());
            }
        }

        std::uint64_t processed = 0;
        std::uint64_t quotes_active = 0, quotes_pulled = 0;
        const auto start_ns = now_ns();

        Event ev;
        while (!(stop.load(std::memory_order_acquire) && q->size() == 0)) {
            if (!q->try_pop(ev)) { std::this_thread::yield(); continue; }

            std::visit([&](auto&& e) {
                using T = std::decay_t<decltype(e)>;
                const auto t0 = now_ns();
                if constexpr (std::is_same_v<T, DepthEvent>) {
                    book.apply(e.side, e.price_ticks, e.qty);
                    const auto t1 = now_ns();
                    book_lat.record(t1 - t0);

                    const auto snap = feat.on_book_update(book, e.ts_ns);
                    const auto t2 = now_ns();
                    feat_lat.record(t2 - t1);

                    double current_vpin = 0.0;
                    if (vpin_reader) {
                        const double v = vpin_reader->read();
                        if (!std::isnan(v)) current_vpin = v;
                    }
                    const double horizon_remaining = 60.0;  // wire up actual session clock for prod
                    const auto qte = quoter.quote(snap, horizon_remaining,
                                                  args.vpin_kill, current_vpin);
                    const auto t3 = now_ns();
                    quote_lat.record(t3 - t2);

                    if (qte.active) ++quotes_active; else ++quotes_pulled;

                    if (args.verbose && (processed % 5000 == 0) && snap.valid) {
                        std::printf(
                            "[%8lu] mid=%.4f mp=%.4f obi=%+.3f spr=%.0f ofi=%+8.1f "
                            "rate=%6.1f vpin=%.3f q=%+.1f -> %s bid=%.4f ask=%.4f\n",
                            (unsigned long)processed, snap.mid, snap.microprice, snap.obi,
                            snap.spread_ticks, snap.ofi, snap.trade_rate_hz,
                            current_vpin, quoter.inventory(),
                            qte.active ? "ACTIVE" : "PULLED",
                            qte.bid_price, qte.ask_price);
                    }
                } else { // TradeEvent
                    feat.on_trade(e.ts_ns);
                    // Pretend our resting orders sometimes fill; toy inventory dynamics.
                    PriceLevel b{}, a{};
                    if (book.best_bid(b) && book.best_ask(a)) {
                        if (e.aggressor == Side::Bid && e.price_ticks <= a.price_ticks) {
                            quoter.set_inventory(quoter.inventory() - 0.01);  // we sold at ask
                        } else if (e.aggressor == Side::Ask && e.price_ticks >= b.price_ticks) {
                            quoter.set_inventory(quoter.inventory() + 0.01);  // we bought at bid
                        }
                    }
                }
            }, ev);
            ++processed;
        }

        const auto end_ns = now_ns();
        const double secs = (end_ns - start_ns) * 1e-9;
        std::printf("\n--- summary ---\n");
        std::printf("events processed: %lu in %.2fs (%.0f evt/s)\n",
                    (unsigned long)processed, secs, processed / std::max(secs, 1e-9));
        std::printf("quotes: active=%lu pulled=%lu (%.1f%% pulled)\n",
                    (unsigned long)quotes_active, (unsigned long)quotes_pulled,
                    100.0 * quotes_pulled / std::max<std::uint64_t>(1, quotes_active + quotes_pulled));
        std::printf("inventory final: %+.2f\n", quoter.inventory());
        book_lat.dump("book_apply_ns");
        feat_lat.dump("features_ns");
        quote_lat.dump("quote_calc_ns");
    });

    producer.join();
    strategy.join();
    return 0;
}
