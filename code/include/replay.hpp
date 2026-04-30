#pragma once
#include "order_book.hpp"
#include <cstdint>
#include <random>
#include <variant>
#include <vector>

// Synthetic Binance-style L2 depth-diff + trade tape generator.
// Avoids a WebSocket dependency so this builds and runs anywhere with g++.
// Replace by a real WS feed handler when you go live.

namespace vpin {

struct DepthEvent {
    std::uint64_t ts_ns;
    Side          side;
    std::int64_t  price_ticks;
    std::int64_t  qty;            // 0 = delete
};

struct TradeEvent {
    std::uint64_t ts_ns;
    std::int64_t  price_ticks;
    std::int64_t  qty;
    Side          aggressor;      // exchange-provided buy/sell flag
};

using Event = std::variant<DepthEvent, TradeEvent>;

class SyntheticFeed {
public:
    SyntheticFeed(std::int64_t mid_ticks, std::int64_t initial_qty_per_level,
                  std::size_t depth_each_side, std::uint32_t seed = 42)
        : mid_(mid_ticks),
          rng_(seed),
          depth_(depth_each_side) {
        for (std::size_t i = 0; i < depth_each_side; ++i) {
            seed_levels_.push_back(initial_qty_per_level);
        }
    }

    Event next() {
        // Wall-clock simulated: ~10 events/ms baseline, jittered.
        std::uniform_int_distribution<std::uint64_t> dt(50'000, 200'000);
        ts_ns_ += dt(rng_);

        // 80% depth update, 20% trade — typical equity tape ratio.
        std::uniform_real_distribution<double> u(0.0, 1.0);
        if (u(rng_) < 0.80) return gen_depth();
        return gen_trade();
    }

    std::int64_t mid_ticks() const noexcept { return mid_; }

private:
    DepthEvent gen_depth() {
        std::uniform_int_distribution<int> side_d(0, 1);
        const Side s = static_cast<Side>(side_d(rng_));
        std::uniform_int_distribution<std::int64_t> off(0, static_cast<std::int64_t>(depth_) - 1);
        const std::int64_t lv = off(rng_);
        const std::int64_t px = (s == Side::Bid) ? mid_ - 1 - lv : mid_ + 1 + lv;

        // Random walk on the level qty; occasional cancel-to-zero.
        std::int64_t& q = seed_levels_[static_cast<std::size_t>(lv)];
        std::uniform_real_distribution<double> u(0.0, 1.0);
        const double r = u(rng_);
        if (r < 0.05) q = 0;
        else {
            std::normal_distribution<double> nd(0.0, 20.0);
            q = std::max<std::int64_t>(0, q + static_cast<std::int64_t>(nd(rng_)));
        }
        return DepthEvent{ts_ns_, s, px, q};
    }

    TradeEvent gen_trade() {
        std::uniform_real_distribution<double> u(0.0, 1.0);
        // Toxic regime: occasional one-sided burst (drift mid) — what VPIN should catch.
        if (u(rng_) < toxic_prob_) {
            toxic_remaining_ = 50;
            toxic_dir_ = (u(rng_) < 0.5) ? Side::Bid : Side::Ask;
        }
        Side aggr;
        if (toxic_remaining_ > 0) {
            aggr = toxic_dir_;
            --toxic_remaining_;
            if (aggr == Side::Bid) ++mid_;
            else                   --mid_;
        } else {
            aggr = (u(rng_) < 0.5) ? Side::Bid : Side::Ask;
        }
        std::uniform_int_distribution<std::int64_t> qty_d(1, 25);
        const std::int64_t px = (aggr == Side::Bid) ? mid_ + 1 : mid_ - 1;
        return TradeEvent{ts_ns_, px, qty_d(rng_), aggr};
    }

    std::int64_t mid_;
    std::uint64_t ts_ns_{1};
    std::mt19937_64 rng_;
    std::size_t depth_;
    std::vector<std::int64_t> seed_levels_;
    int toxic_remaining_{0};
    Side toxic_dir_{Side::Bid};
    double toxic_prob_{0.0005};
};

} // namespace vpin
