#pragma once
#include "arena.hpp"
#include <cstdint>
#include <map>
#include <cassert>

// L2 order book for a single instrument.
// PriceLevel keeps aggregate qty per price; intrusive list of Order would be
// added for L3 — kept L2 here because Binance public depth is L2.

namespace vpin {

// enum class Side : std::uint8_t { Bid = 0, Ask = 1};
enum struct Side : std::uint8_t { Bid = 0, Ask = 1};
struct PriceLevel
{
    std::int64_t price_ticks{0};
    std::int64_t total_qty{0};
};


class OrderBook {
public:
    using PriceMap = std::map<std::int64_t, std::int64_t>;
    void apply(Side s, std::int64_t price_ticks, std::int64_t qty) {
        auto& book = (s == Side::Bid) ? bids_ : asks_;
        if (qty == 0) {
            book.erase(price_ticks);
        } else {
            book[price_ticks] = qty;
        }
        ++seq_;
    }

    bool best_bid(PriceLevel& out) const {
        if (bids_.empty()) return false;
        auto it = bids_.rbegin();
        out = {it->first, it->second};
        return true;
    }

    bool best_ask(PriceLevel& out) const {
        if (asks_.empty()) return false;
        auto it = asks_.begin();
        out = {it->first, it->second};
        return true;
    }

    template <class F>
    void top_bids(std::size_t n, F&& f) const {
        std::size_t i = 0;
        //rbegin -> max key, the highest bid price
        for (auto it = bids_.rbegin(); it != bids_.rend() && i < n; ++it, ++i) {
            f(PriceLevel{it->first, it->second});
        }
    }

    template<class F>
    void top_asks(std::size_t n, F&& f) const {
        std::size_t i = 0;
        //begin -> min key, the lowest ask price
        for (auto it = asks_.begin(); it != asks_.end() && i < n; ++it, ++i) {
            f(PriceLevel{it->first, it->second});
        }
    }

    std::uint64_t seq() const noexcept { return seq_; }
    std::size_t bid_levels() const noexcept { return bids_.size(); }
    std::size_t ask_levels() const noexcept { return asks_.size(); }

private:
    PriceMap bids_;
    PriceMap asks_;
    std::uint64_t seq_{0};

};

} // namespace vpin
