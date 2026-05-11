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
// Run:   ./build/lobster_run --msg <path>/AAPL_..._message_10.csv
//                            --book <path>/AAPL_..._orderbook_10.csv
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

namespace {
struct FillRec {
    double  ts_sec;
    int8_t  side;                      // +1 buy fill, -1 sell fill
    std::int64_t qty;
    std::int64_t fill_px_ticks;        // LOBSTER price (10000ths of a dollar)
    std::int64_t mid_at_fill_ticks;
};
}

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

// Aggregate per-(side, price) qty so we can apply LOBSTER L3 messages to an L2 book.
// Returning the new aggregate qty (or 0 = delete) lets us call OrderBook::apply directly.
struct Aggregator {
    std::map<std::int64_t, std::int64_t> bid_qty;
    std::map<std::int64_t, std::int64_t> ask_qty;

    void seed_from_snapshot(const std::vector<std::int64_t>& v, std::size_t levels) {
        bid_qty.clear(); ask_qty.clear();
        for (std::size_t i = 0; i < levels; ++i) {
            const auto ask_px = v[4*i + 0]; const auto ask_sz = v[4*i + 1];
            const auto bid_px = v[4*i + 2]; const auto bid_sz = v[4*i + 3];
            if (ask_sz > 0 && ask_px > 0  && ask_px != 9999999999LL) ask_qty[ask_px] = ask_sz;
            if (bid_sz > 0 && bid_px > 0  && bid_px != 9999999999LL) bid_qty[bid_px] = bid_sz;
        }
    }

    // Apply a LOBSTER message and write the resulting (side, price, new_total_qty) into book.
    // Returns true if the message touched the book.
    bool apply_msg(OrderBook& book, int evt, std::int64_t size, std::int64_t px, int direction) {
        // direction: +1 = order on BUY (bid) side, -1 = order on SELL (ask) side.
        // event_type: 1=submit, 2=cancel-partial, 3=delete, 4=exec-visible, 5=exec-hidden, 7=halt.
        if (evt == 5 || evt == 6 || evt == 7) return false;
        const Side s = (direction == 1) ? Side::Bid : Side::Ask;
        auto& qmap = (s == Side::Bid) ? bid_qty : ask_qty;

        std::int64_t delta = 0;
        if      (evt == 1) delta = +size;
        else if (evt == 2) delta = -size;
        else if (evt == 3) delta = -size;
        else if (evt == 4) delta = -size;
        else               return false;

        auto it = qmap.find(px);
        std::int64_t cur = (it == qmap.end()) ? 0 : it->second;
        std::int64_t newq = cur + delta;
        if (newq < 0) newq = 0;
        if (newq == 0) qmap.erase(px); else qmap[px] = newq;
        book.apply(s, px, newq);
        return true;
    }
};

struct Args {
    std::string msg_path;
    std::string book_path;
    std::size_t max_rows{0};         // 0 = all
    std::size_t levels{10};
    bool        verbose{false};
    bool        diff_mode{true};     // diff-apply L3 messages (fast path)
    std::size_t resync_every{256};   // periodic snapshot resync to bound divergence
    bool        queue_model{true};   // L3-style queue-position fill model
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
        else if (s == "--snapshot")              a.diff_mode = false;
        else if (s == "--diff")                  a.diff_mode = true;
        else if (s == "--resync-every" && i+1 < argc) a.resync_every = std::stoul(argv[++i]);
        else if (s == "--queue-on")              a.queue_model = true;
        else if (s == "--queue-off")             a.queue_model = false;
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

    Aggregator agg;
    bool seeded = false;

    // ---- P&L state ----
    // Cash in dollars; inventory in shares; standing quotes from PREVIOUS event.
    double cash_dollars = 0.0;
    std::int64_t inv_shares = 0;
    constexpr double fee_bp        = 0.3;     // NASDAQ taker tier
    constexpr double rebate_bp     = 0.2;
    constexpr std::int64_t max_inv = 50;
    constexpr std::int64_t qsize   = 100;
    constexpr double as_window_sec = 30.0;

    std::int64_t prev_bid_ticks = 0, prev_ask_ticks = 0;
    bool         prev_post_bid  = false, prev_post_ask = false;
    // Queue position: how many shares ahead of us at our quoted level.
    // When same-side prints clear at our level, decrement; on level change
    // we move to the back of the new level's FIFO (= visible qty there).
    std::int64_t q_ahead_bid = 0, q_ahead_ask = 0;

    std::vector<FillRec>      fills;
    std::vector<double>       ts_list;
    std::vector<std::int64_t> mid_ticks_list;
    fills.reserve(8192);
    ts_list.reserve(1u << 20);
    mid_ticks_list.reserve(1u << 20);

    std::uint64_t n_buy_fills = 0, n_sell_fills = 0;
    double fee_total = 0.0, rebate_total = 0.0;

    auto t_clock0 = std::chrono::steady_clock::now();

    while (std::getline(msg_f, mline) && std::getline(book_f, bline)) {
        MsgRow m{};
        if (!parse_msg_line(mline, m)) continue;
        if (!parse_book_line(bline, book_vals, cols)) continue;

        if (t0_sec < 0) t0_sec = m.t_sec;
        const auto ts_ns = static_cast<std::uint64_t>((m.t_sec - t0_sec) * 1e9);

        const auto t1 = std::chrono::steady_clock::now();
        if (a.diff_mode) {
            const bool need_resync = !seeded || (a.resync_every > 0 && row % a.resync_every == 0);
            if (need_resync) {
                // Periodic resync bounds divergence from levels >10 we never see.
                agg.seed_from_snapshot(book_vals, a.levels);
                book = OrderBook{};
                for (const auto& [px, q] : agg.bid_qty) book.apply(Side::Bid, px, q);
                for (const auto& [px, q] : agg.ask_qty) book.apply(Side::Ask, px, q);
                seeded = true;
            } else {
                agg.apply_msg(book, m.event_type, m.size, m.price_ten_thousandths, m.direction);
            }
        } else {
            replace_book(book, book_vals, a.levels);
        }
        const auto t2 = std::chrono::steady_clock::now();
        const auto snap = feat.on_book_update(book, ts_ns);
        if (snap.valid) mid_last = snap.mid;
        if (snap.valid && mid_open == 0.0) mid_open = snap.mid;

        // Track time series of mid (in ticks) for forward-mid AS lookup.
        if (snap.valid) {
            ts_list.push_back(m.t_sec);
            mid_ticks_list.push_back(static_cast<std::int64_t>(snap.mid));
        }

        // Fill check on visible executions using the PREVIOUS event's quotes.
        if (m.event_type == 4 || m.event_type == 5) {
            // direction: +1 = order on BUY side  → aggressor was a SELLER (hits bid)
            //            -1 = order on SELL side → aggressor was a BUYER  (hits ask)
            const bool aggressor_buy = (m.direction == -1);

            // Queue model: prints at our exact level on the same side decrement
            // queue_ahead.  We can only fill when queue_ahead reaches 0.
            if (a.queue_model) {
                if (m.price_ten_thousandths == prev_bid_ticks && !aggressor_buy) {
                    q_ahead_bid -= m.size;
                }
                if (m.price_ten_thousandths == prev_ask_ticks && aggressor_buy) {
                    q_ahead_ask -= m.size;
                }
            }

            const bool can_fill_ask = !a.queue_model || q_ahead_ask <= 0;
            const bool can_fill_bid = !a.queue_model || q_ahead_bid <= 0;

            if (aggressor_buy && m.price_ten_thousandths >= prev_ask_ticks &&
                inv_shares > -max_inv && prev_post_ask && can_fill_ask) {
                const std::int64_t fill_qty = std::min<std::int64_t>(
                    qsize, std::min<std::int64_t>(m.size, max_inv + inv_shares));
                if (fill_qty > 0) {
                    const double px      = prev_ask_ticks * 1e-4;
                    const double notional= fill_qty * px;
                    const double fee     = notional * fee_bp    * 1e-4;
                    const double rebate  = notional * rebate_bp * 1e-4;
                    cash_dollars += notional - fee + rebate;
                    inv_shares   -= fill_qty;
                    fee_total    += fee;
                    rebate_total += rebate;
                    fills.push_back({m.t_sec, -1, fill_qty, prev_ask_ticks,
                                     static_cast<std::int64_t>(snap.mid)});
                    ++n_sell_fills;
                    quoter.set_inventory(static_cast<double>(inv_shares));
                }
            } else if (!aggressor_buy && m.price_ten_thousandths <= prev_bid_ticks &&
                       inv_shares < max_inv && prev_post_bid && can_fill_bid) {
                const std::int64_t fill_qty = std::min<std::int64_t>(
                    qsize, std::min<std::int64_t>(m.size, max_inv - inv_shares));
                if (fill_qty > 0) {
                    const double px      = prev_bid_ticks * 1e-4;
                    const double notional= fill_qty * px;
                    const double fee     = notional * fee_bp    * 1e-4;
                    const double rebate  = notional * rebate_bp * 1e-4;
                    cash_dollars -= notional + fee - rebate;
                    inv_shares   += fill_qty;
                    fee_total    += fee;
                    rebate_total += rebate;
                    fills.push_back({m.t_sec, +1, fill_qty, prev_bid_ticks,
                                     static_cast<std::int64_t>(snap.mid)});
                    ++n_buy_fills;
                    quoter.set_inventory(static_cast<double>(inv_shares));
                }
            }
        }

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

        // Update standing quotes for NEXT event from current top of book.
        // Per-side gating matches backtest_lobster.py: each side is gated
        // independently on its own inventory wall.  qte.active still feeds
        // the quote-pulled counter for the latency report, but we don't
        // let it veto both sides in the fill model (that double-counts the
        // inventory wall and chokes fill rate).
        PriceLevel bb{}, ba{};
        const bool have_bb = book.best_bid(bb);
        const bool have_ba = book.best_ask(ba);
        const std::int64_t new_bid_ticks = have_bb ? bb.price_ticks : 0;
        const std::int64_t new_ask_ticks = have_ba ? ba.price_ticks : 0;
        // Queue model: when our quoted level changes, go to the back of the
        // new level's FIFO (= visible total qty there).  Stay if level same.
        if (a.queue_model) {
            if (have_bb && new_bid_ticks != prev_bid_ticks) q_ahead_bid = bb.total_qty;
            if (have_ba && new_ask_ticks != prev_ask_ticks) q_ahead_ask = ba.total_qty;
        }
        prev_bid_ticks = new_bid_ticks;
        prev_ask_ticks = new_ask_ticks;
        prev_post_bid  = have_bb && (inv_shares <  max_inv);
        prev_post_ask  = have_ba && (inv_shares > -max_inv);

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
    book_lat.dump(a.diff_mode ? "book_apply_ns" : "book_replace_ns");
    feat_lat.dump("features_ns");
    quote_lat.dump("quote_calc_ns");

    // ---- P&L decomposition ----
    double gross_edge = 0.0;
    double as_cost    = 0.0;
    for (const auto& f : fills) {
        const double signed_qty = static_cast<double>(f.side) * static_cast<double>(f.qty);
        const double fill_px    = f.fill_px_ticks      * 1e-4;
        const double mid_at     = f.mid_at_fill_ticks  * 1e-4;
        if (f.side == +1)  gross_edge += f.qty * (mid_at - fill_px);
        else               gross_edge += f.qty * (fill_px - mid_at);

        // Forward-mid drift over as_window_sec — bisect into ts_list.
        const double target_ts = f.ts_sec + as_window_sec;
        auto it = std::lower_bound(ts_list.begin(), ts_list.end(), target_ts);
        const std::int64_t future_mid_ticks =
            (it == ts_list.end()) ? mid_ticks_list.back()
                                  : mid_ticks_list[static_cast<std::size_t>(it - ts_list.begin())];
        const double drift = (future_mid_ticks - f.mid_at_fill_ticks) * 1e-4;
        as_cost += -signed_qty * drift;
    }
    const double mid_last_dollars = mid_last * 1e-4;
    const double final_eq = cash_dollars + static_cast<double>(inv_shares) * mid_last_dollars;

    std::printf("\n--- P&L (queue-%s, at-the-touch) ---\n",
                a.queue_model ? "ON" : "OFF");
    std::printf("  fills           buy=%lu  sell=%lu  total=%zu\n",
                (unsigned long)n_buy_fills, (unsigned long)n_sell_fills, fills.size());
    std::printf("  inventory       %+ld shares  (MTM at $%.4f)\n",
                static_cast<long>(inv_shares), mid_last_dollars);
    std::printf("  cash            $%+12.2f\n", cash_dollars);
    std::printf("  final equity    $%+12.2f\n", final_eq);
    std::printf("  ────  decomposition  ────\n");
    std::printf("  gross edge      $%+12.2f\n", gross_edge);
    std::printf("  AS cost         $%+12.2f   (negative = cost)\n", -as_cost);
    std::printf("  fees            $%+12.2f\n", -fee_total);
    std::printf("  rebates         $%+12.2f\n", rebate_total);
    std::printf("  decomposition Σ $%+12.2f   (residual = inventory MTM)\n",
                gross_edge - as_cost - fee_total + rebate_total);
    return 0;
}
