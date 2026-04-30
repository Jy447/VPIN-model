// LOBSTER replay — runs the same OrderBook/FeatureEngine/AS2008 pipeline on
// real NASDAQ data from a LOBSTER sample (data.lobsterdata.com).
//
// LOBSTER files (one trading day per zip, here 2012-06-21):
//   - *_message_10.csv:    time, event_type, order_id, size, price, direction
//                          event_type: 1=submit, 2=cancel-partial, 3=delete,
//                                      4=exec-visible, 5=exec-hidden,
//                                      6=cross-trade, 7=halt
//                          direction: 1=buy, -1=sell
//                          price is in 1/10000 dollars (so 5853300 = $585.33)
//   - *_orderbook_10.csv:  ask1_px, ask1_sz, bid1_px, bid1_sz, ask2..., bid2... (10 levels)
//
// Time is seconds-since-midnight; we rebase to ns-since-epoch-equivalent.
//
// Build: make lobster
// Run:   ./build/lobster_run --msg <path>/AAPL_..._message_10.csv \\
//                            --book <path>/AAPL_..._orderbook_10.csv \\
//                            --max-rows 400000

#include "features.hpp"
#include "hdr_lite.hpp"
#include "order_book.hpp"
#include "strategy.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace vpin;

namespace {

struct MsgRow {
    double      t_sec;
    int         event_type;
    std::int64_t order_id;
    std::int64_t size;
    std::int64_t price_ten_thousandths;  // LOBSTER native
    int         direction;
};

bool parse_msg_line(const std::string& line, MsgRow& out) {
    char* p = const_cast<char*>(line.c_str());
    char* end = nullptr;
    out.t_sec = std::strtod(p, &end); if (*end != ',') return false; p = end + 1;
    out.event_type = std::strtol(p, &end, 10); if (*end != ',') return false; p = end + 1;
    out.order_id   = std::strtoll(p, &end, 10); if (*end != ',') return false; p = end + 1;
    out.size       = std::strtoll(p, &end, 10); if (*end != ',') return false; p = end + 1;
    out.price_ten_thousandths = std::strtoll(p, &end, 10); if (*end != ',') return false; p = end + 1;
    out.direction  = std::strtol(p, &end, 10);
    return true;
}

// LOBSTER orderbook columns: ask1_px, ask1_sz, bid1_px, bid1_sz, ask2..., bid2... (10 levels)
bool parse_book_line(const std::string& line, std::vector<std::int64_t>& vals, std::size_t expected) {
    vals.clear();
    const char* p = line.c_str();
    char* end = nullptr;
    while (true) {
        long long v = std::strtoll(p, &end, 10);
        vals.push_back(v);
        if (*end == 0 || *end == '\n' || *end == '\r') break;
        if (*end != ',') return false;
        p = end + 1;
    }
    return vals.size() == expected;
}

void replace_book(OrderBook& b, const std::vector<std::int64_t>& v, std::size_t levels) {
    // wipe and rebuild — LOBSTER snapshots are absolute, not diffs.
    b = OrderBook{};
    for (std::size_t i = 0; i < levels; ++i) {
        const std::int64_t ask_px = v[4*i + 0];
        const std::int64_t ask_sz = v[4*i + 1];
        const std::int64_t bid_px = v[4*i + 2];
        const std::int64_t bid_sz = v[4*i + 3];
        if (ask_sz > 0 && ask_px != 9999999999LL && ask_px != -9999999999LL)
            b.apply(Side::Ask, ask_px, ask_sz);
        if (bid_sz > 0 && bid_px != -9999999999LL && bid_px !=  9999999999LL)
            b.apply(Side::Bid, bid_px, bid_sz);
    }
}

struct Args {
    std::string msg_path;
    std::string book_path;
    std::size_t max_rows{0};         // 0 = all
    std::size_t levels{10};
    bool        verbose{false};
};

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        if      (s == "--msg"     && i+1 < argc) a.msg_path  = argv[++i];
        else if (s == "--book"    && i+1 < argc) a.book_path = argv[++i];
        else if (s == "--max-rows"&& i+1 < argc) a.max_rows  = std::stoul(argv[++i]);
        else if (s == "--levels"  && i+1 < argc) a.levels    = std::stoul(argv[++i]);
        else if (s == "--verbose")               a.verbose   = true;
    }
    return a;
}

} // namespace

int main(int argc, char** argv) {
    auto a = parse(argc, argv);
    if (a.msg_path.empty() || a.book_path.empty()) {
        std::fprintf(stderr,
            "usage: lobster_run --msg <path>_message_10.csv --book <path>_orderbook_10.csv "
            "[--max-rows N] [--levels 10] [--verbose]\n");
        return 1;
    }

    std::ifstream msg_f(a.msg_path);
    std::ifstream book_f(a.book_path);
    if (!msg_f || !book_f) {
        std::fprintf(stderr, "failed to open input files\n"); return 2;
    }

    OrderBook book;
    // tick = $0.0001 since LOBSTER prices are in 10000ths.
    FeatureEngine feat{1.0};   // we'll work in tick units (price-ten-thousandths)
    AS2008Quoter  quoter{AS2008Params{
        .gamma = 0.5,
        .sigma = 50.0,           // ~5 cents intraday vol — tune from RV
        .k     = 1.5,
        .horizon_sec = 23400.0,  // a US trading session (6.5h)
        .tick_size = 1.0,
        .max_inventory = 50.0,
    }};

    HdrLite<> book_lat, feat_lat, quote_lat;

    const std::size_t cols = a.levels * 4;
    std::vector<std::int64_t> book_vals;
    book_vals.reserve(cols);

    std::string mline, bline;
    std::size_t row = 0, trades = 0, submits = 0, cancels = 0, deletes = 0;
    std::size_t quotes_active = 0, quotes_pulled = 0;

    double t0_sec = -1.0;
    double mid_open = 0.0, mid_last = 0.0;

    auto t_clock0 = std::chrono::steady_clock::now();

    while (std::getline(msg_f, mline) && std::getline(book_f, bline)) {
        MsgRow m{};
        if (!parse_msg_line(mline, m)) continue;
        if (!parse_book_line(bline, book_vals, cols)) continue;

        if (t0_sec < 0) t0_sec = m.t_sec;
        const auto ts_ns = static_cast<std::uint64_t>((m.t_sec - t0_sec) * 1e9);

        const auto t1 = std::chrono::steady_clock::now();
        replace_book(book, book_vals, a.levels);
        const auto t2 = std::chrono::steady_clock::now();
        const auto snap = feat.on_book_update(book, ts_ns);
        if (snap.valid) mid_last = snap.mid;
        if (snap.valid && mid_open == 0.0) mid_open = snap.mid;

        // Trades (event_type 4 or 5 = execution).
        if (m.event_type == 4 || m.event_type == 5) {
            feat.on_trade(ts_ns);
            ++trades;
        } else if (m.event_type == 1) ++submits;
        else if (m.event_type == 2)  ++cancels;
        else if (m.event_type == 3)  ++deletes;

        const auto t3 = std::chrono::steady_clock::now();

        const double rem = std::max(0.0, 23400.0 - (m.t_sec - t0_sec));
        const auto qte = quoter.quote(snap, rem, /*kill=*/0.99, /*current_vpin=*/0.0);
        const auto t4 = std::chrono::steady_clock::now();
        if (qte.active) ++quotes_active; else ++quotes_pulled;

        book_lat.record(std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count());
        feat_lat.record(std::chrono::duration_cast<std::chrono::nanoseconds>(t3 - t2).count());
        quote_lat.record(std::chrono::duration_cast<std::chrono::nanoseconds>(t4 - t3).count());

        ++row;
        if (a.verbose && row % 50000 == 0 && snap.valid) {
            std::printf("[%7lu] t=%.2fs mid=%.4f mp=%.4f obi=%+.3f spr=%.0f ofi=%+9.1f rate=%5.1f q=%+.1f -> %s\n",
                        (unsigned long)row, m.t_sec - t0_sec,
                        snap.mid * 1e-4, snap.microprice * 1e-4, snap.obi,
                        snap.spread_ticks, snap.ofi, snap.trade_rate_hz,
                        quoter.inventory(),
                        qte.active ? "ACTIVE" : "PULLED");
        }
        if (a.max_rows && row >= a.max_rows) break;
    }

    const auto t_clock1 = std::chrono::steady_clock::now();
    const double wall = std::chrono::duration<double>(t_clock1 - t_clock0).count();

    std::printf("\n--- LOBSTER replay summary ---\n");
    std::printf("file:       %s\n", a.msg_path.c_str());
    std::printf("rows:       %lu  (wall %.2fs, %.0f rows/s)\n",
                (unsigned long)row, wall, row / std::max(1e-9, wall));
    std::printf("msg mix:    submits=%lu cancels=%lu deletes=%lu trades=%lu\n",
                (unsigned long)submits, (unsigned long)cancels,
                (unsigned long)deletes, (unsigned long)trades);
    std::printf("mid:        open=$%.4f  last=$%.4f  intraday=%+.2f%%\n",
                mid_open * 1e-4, mid_last * 1e-4,
                (mid_last / std::max(1.0, mid_open) - 1.0) * 100.0);
    std::printf("quotes:     active=%lu pulled=%lu  (%.1f%% pulled)\n",
                (unsigned long)quotes_active, (unsigned long)quotes_pulled,
                100.0 * quotes_pulled / std::max<std::uint64_t>(1, quotes_active + quotes_pulled));
    std::printf("inventory:  %+.2f\n", quoter.inventory());
    book_lat.dump("book_replace_ns");
    feat_lat.dump("features_ns");
    quote_lat.dump("quote_calc_ns");
    return 0;
}
