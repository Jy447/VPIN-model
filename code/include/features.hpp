#pragma once
#include "order_book.hpp"
#include <cmath>
#include <cstdint>

// Compile in the offline-built Stoikov 2018 microprice table only if it has
// been generated.  Run `python3 microprice_offline.py ... --out-header
// include/microprice_table.hpp` to produce it; absence falls back to the
// first-order weighted-mid form.
#if __has_include("microprice_table.hpp")
#  include "microprice_table.hpp"
#  define VPIN_HAVE_STOIKOV_TABLE 1
#else
#  define VPIN_HAVE_STOIKOV_TABLE 0
#endif

// Feature engine — recomputed on every book event in the hot path.
//   - microprice (Stoikov 2018: martingale Markov-chain table when available,
//                 else first-order weighted-mid fallback)
//   - OBI top-of-book (Cont-Stoikov-Talreja 2010)
//   - OFI running sum (Cont-Kukanov-Stoikov 2014)
//   - EWMA trade rate (event-clock proxy, Ane-Geman 2000)
//   - rolling spread variance (spread-vol indicator)

namespace vpin {

#if VPIN_HAVE_STOIKOV_TABLE
// Pure-function lookup of the offline Stoikov adjustment.  Returns the
// expected drift of the mid (in price units) until the next absorbing move,
// conditional on the current (spread, imbalance) state.  Add to mid to get
// the microprice.
inline double stoikov_microprice_adjust(std::int64_t spread_ticks,
                                        double bid_q, double ask_q) noexcept {
    const auto sp = static_cast<std::size_t>(
        std::min<std::int64_t>(static_cast<std::int64_t>(kMicropriceSpreadStates) - 1,
                               std::max<std::int64_t>(0, spread_ticks - 1)));
    const double total = bid_q + ask_q;
    std::size_t imb = kMicropriceImbBuckets / 2;
    if (total > 0.0) {
        const double frac = bid_q / total;
        imb = std::min<std::size_t>(kMicropriceImbBuckets - 1,
                                    static_cast<std::size_t>(frac * kMicropriceImbBuckets));
    }
    return kMicropriceAdjust[sp * kMicropriceImbBuckets + imb];
}
#endif

struct Snapshot {
    double mid{0.0};
    double microprice{0.0};
    double obi{0.0};            // [-1, +1]
    double spread_ticks{0.0};
    double ofi{0.0};            // running, can be reset
    double trade_rate_hz{0.0};  // EWMA trades/sec
    double spread_vol{0.0};     // EWMSD of spread
    bool   valid{false};
};

class FeatureEngine {
public:
    explicit FeatureEngine(double tick_size,
                           double spread_ewma_alpha = 0.02,
                           double rate_ewma_alpha = 0.02)
        : tick_size_(tick_size),
          spread_alpha_(spread_ewma_alpha),
          rate_alpha_(rate_ewma_alpha) {}

    Snapshot on_book_update(const OrderBook& book, std::uint64_t now_ns) {
        Snapshot s{};
        PriceLevel b{}, a{};
        if (!book.best_bid(b) || !book.best_ask(a)) return s;
        if (a.price_ticks <= b.price_ticks) return s;  // crossed/locked

        const double bid_p = b.price_ticks * tick_size_;
        const double ask_p = a.price_ticks * tick_size_;
        const double bid_q = static_cast<double>(b.total_qty);
        const double ask_q = static_cast<double>(a.total_qty);
        const double total = bid_q + ask_q;

        s.mid          = 0.5 * (bid_p + ask_p);
        s.spread_ticks = static_cast<double>(a.price_ticks - b.price_ticks);
#if VPIN_HAVE_STOIKOV_TABLE
        s.microprice   = s.mid + stoikov_microprice_adjust(
            static_cast<std::int64_t>(s.spread_ticks), bid_q, ask_q) * tick_size_;
#else
        s.microprice   = (bid_p * ask_q + ask_p * bid_q) / total;
#endif
        s.obi          = (bid_q - ask_q) / total;

        // Cont-Kukanov-Stoikov OFI: signed change at top.
        if (have_last_top_) {
            double e = 0.0;
            if (b.price_ticks > last_bid_px_)        e += bid_q;
            else if (b.price_ticks < last_bid_px_)   e -= last_bid_q_;
            else                                     e += (bid_q - last_bid_q_);

            if (a.price_ticks < last_ask_px_)        e -= ask_q;
            else if (a.price_ticks > last_ask_px_)   e += last_ask_q_;
            else                                     e -= (ask_q - last_ask_q_);

            ofi_acc_ += e;
        }
        s.ofi = ofi_acc_;

        // Spread vol via EWMSD.
        const double spread = s.spread_ticks;
        if (have_last_top_) {
            const double d = spread - spread_mu_;
            spread_mu_  += spread_alpha_ * d;
            spread_var_ = (1.0 - spread_alpha_) * (spread_var_ + spread_alpha_ * d * d);
        } else {
            spread_mu_ = spread;
        }
        s.spread_vol = std::sqrt(spread_var_);

        // Trade rate held constant on book updates; advanced by on_trade().
        s.trade_rate_hz = trade_rate_;

        last_bid_px_ = b.price_ticks; last_bid_q_ = b.total_qty;
        last_ask_px_ = a.price_ticks; last_ask_q_ = a.total_qty;
        have_last_top_ = true;
        last_ts_ns_    = now_ns;
        s.valid = true;
        return s;
    }

    // EWMA inter-arrival → instantaneous rate; the event-clock proxy.
    void on_trade(std::uint64_t now_ns) {
        if (last_trade_ns_ != 0) {
            const double dt = static_cast<double>(now_ns - last_trade_ns_) * 1e-9;
            if (dt > 0) {
                const double inst_rate = 1.0 / dt;
                trade_rate_ = (1.0 - rate_alpha_) * trade_rate_ + rate_alpha_ * inst_rate;
            }
        }
        last_trade_ns_ = now_ns;
    }

    void reset_ofi() noexcept { ofi_acc_ = 0.0; }

private:
    double tick_size_;
    double spread_alpha_;
    double rate_alpha_;

    bool have_last_top_{false};
    std::int64_t last_bid_px_{0}, last_ask_px_{0};
    std::int64_t last_bid_q_{0},  last_ask_q_{0};
    std::uint64_t last_ts_ns_{0};

    double ofi_acc_{0.0};
    double spread_mu_{0.0}, spread_var_{0.0};

    std::uint64_t last_trade_ns_{0};
    double trade_rate_{0.0};
};

} // namespace vpin
