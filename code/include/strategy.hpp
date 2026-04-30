#pragma once
#include "features.hpp"
#include <algorithm>
#include <cmath>

// Avellaneda-Stoikov (2008) market-making quoter.
//   reservation price r = anchor - q * gamma * sigma^2 * (T - t)
//   half-spread       δ = (gamma * sigma^2 * (T - t) + (2/gamma) * ln(1 + gamma/k)) / 2
// We use microprice (not mid) as the anchor — see README §5.

namespace vpin {

struct AS2008Params {
    double gamma{0.5};        // inventory aversion
    double sigma{0.0};        // short-horizon vol of the anchor (price units / sec^0.5)
    double k{1.5};            // order arrival intensity decay (Poisson kernel)
    double horizon_sec{60.0}; // T (rolling horizon)
    double tick_size{0.01};
    double max_inventory{50.0};
};

struct Quote {
    double bid_price{0.0};
    double ask_price{0.0};
    double bid_size{0.0};
    double ask_size{0.0};
    bool   active{true};
};

class AS2008Quoter {
public:
    explicit AS2008Quoter(AS2008Params p) : p_(p) {}

    void set_inventory(double q) noexcept { q_ = q; }
    double inventory() const noexcept { return q_; }

    // Caller advances "time within horizon" externally; we just consume a fraction.
    Quote quote(const Snapshot& s, double horizon_remaining_sec, double vpin_kill_threshold,
                double current_vpin) const {
        Quote out{};
        if (!s.valid) { out.active = false; return out; }

        // VPIN kill switch — Easley/LdP/O'Hara prescription, qualified by Andersen-Bondarenko.
        if (current_vpin >= vpin_kill_threshold) { out.active = false; return out; }

        // Pull quotes if inventory is at the wall.
        if (std::abs(q_) >= p_.max_inventory) { out.active = false; return out; }

        const double tau   = std::max(0.0, horizon_remaining_sec) / p_.horizon_sec;
        const double sig2  = p_.sigma * p_.sigma;
        const double anchor = s.microprice;

        const double r = anchor - q_ * p_.gamma * sig2 * tau;
        const double half_spread =
            0.5 * (p_.gamma * sig2 * tau
                   + (2.0 / p_.gamma) * std::log(1.0 + p_.gamma / p_.k));

        out.bid_price = round_to_tick(r - half_spread);
        out.ask_price = round_to_tick(r + half_spread);

        // Skew sizes against inventory. Crude but effective.
        const double base = 1.0;
        const double skew = std::clamp(q_ / p_.max_inventory, -1.0, 1.0);
        out.bid_size = base * (1.0 - 0.5 * skew);
        out.ask_size = base * (1.0 + 0.5 * skew);

        return out;
    }

private:
    double round_to_tick(double p) const {
        return std::round(p / p_.tick_size) * p_.tick_size;
    }

    AS2008Params p_;
    double q_{0.0};
};

} // namespace vpin
