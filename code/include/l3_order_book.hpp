#pragma once
#include "arena.hpp"
#include "lf_hashmap.hpp"
#include <cstddef>
#include <cstdint>
#include <map>

// L3 order book.
//
// L2 (the existing OrderBook) only carries aggregate (price, qty) per level.
// L3 carries every individual order with its own ID, size, and queue
// position.  Required by:
//   - NASDAQ ITCH replay
//   - exact queue-position simulation
//   - cancel/modify by order_id (not by price)
//
// Layout
// ------
//
//   PriceLevel { price, total_qty, head, tail }
//        ↓
//        Order ⇄ Order ⇄ Order ⇄ ...           ← intrusive doubly-linked FIFO
//        (front = oldest, back = newest)
//
//   bid map: price → PriceLevel*
//   ask map: price → PriceLevel*
//   id  map: order_id → Order*                  ← lock-free hash, O(1) cancel
//
// Memory model
// ------------
// Order and PriceLevel are arena-allocated; no heap traffic in steady state.
// Order is 64-byte cache-line aligned for false-sharing protection.

namespace vpin {

struct PriceLevelL3;

struct alignas(64) Order {
    Order*       prev{nullptr};
    Order*       next{nullptr};
    PriceLevelL3* level{nullptr};
    std::uint64_t order_id{0};
    std::int64_t  qty{0};
    std::int64_t  price_ticks{0};
    std::uint8_t  side{0};   // 0 = Bid, 1 = Ask
    char          _pad[7]{};
};

struct PriceLevelL3 {
    std::int64_t price_ticks{0};
    std::int64_t total_qty{0};
    Order*       head{nullptr};   // front of FIFO  (oldest)
    Order*       tail{nullptr};   // back of FIFO   (newest)
    std::uint32_t order_count{0};
};

// ----------------------------------------------------------------------------
// L3OrderBook<Capacity>
//
// Capacity = max simultaneously-live orders.  PriceLevels are allocated
// from a separate small pool sized at Capacity / 8 (typical fan-out).
// ----------------------------------------------------------------------------
template <std::size_t MaxOrders, std::size_t MaxPriceLevels = (MaxOrders / 8 + 256)>
class L3OrderBook {
public:
    L3OrderBook() = default;

    L3OrderBook(const L3OrderBook&)            = delete;
    L3OrderBook& operator=(const L3OrderBook&) = delete;

    // ---- mutating ops ----

    // Insert a new order.  Returns nullptr if pools or id-map are full.
    Order* add_order(std::uint64_t order_id, std::uint8_t side,
                     std::int64_t price_ticks, std::int64_t qty) {
        if (qty <= 0) return nullptr;

        PriceLevelL3* lvl = ensure_level(side, price_ticks);
        if (!lvl) return nullptr;

        Order* o = order_pool_.allocate();
        o->order_id    = order_id;
        o->qty         = qty;
        o->price_ticks = price_ticks;
        o->side        = side;
        o->level       = lvl;
        o->prev        = lvl->tail;
        o->next        = nullptr;

        if (lvl->tail) lvl->tail->next = o;
        else           lvl->head       = o;
        lvl->tail        = o;
        lvl->total_qty  += qty;
        lvl->order_count += 1;

        if (!id_map_.insert(order_id, o)) {
            // Roll back on hash-map insert failure.
            unlink_(o);
            order_pool_.deallocate(o);
            return nullptr;
        }
        ++seq_;
        return o;
    }

    // Cancel an order by id.
    bool cancel_order(std::uint64_t order_id) {
        Order* o = nullptr;
        if (!id_map_.find(order_id, o) || !o) return false;
        unlink_(o);
        id_map_.erase(order_id);
        order_pool_.deallocate(o);
        ++seq_;
        return true;
    }

    // Modify an order's qty in place.  If new_qty == 0 we cancel.
    // Reduce-only modifies preserve queue position; increases push to back.
    bool modify_order(std::uint64_t order_id, std::int64_t new_qty,
                      bool keep_priority = true) {
        if (new_qty <= 0) return cancel_order(order_id);
        Order* o = nullptr;
        if (!id_map_.find(order_id, o) || !o) return false;
        const std::int64_t delta = new_qty - o->qty;
        if (delta == 0) return true;
        if (delta < 0 || keep_priority) {
            o->qty             = new_qty;
            o->level->total_qty += delta;
        } else {
            // Increase + lose priority: cancel + re-add at the back.
            const std::uint8_t  side  = o->side;
            const std::int64_t  px    = o->price_ticks;
            cancel_order(order_id);
            add_order(order_id, side, px, new_qty);
        }
        ++seq_;
        return true;
    }

    // Decrement queue head on an execution at the front of the FIFO.
    // Returns the order_id that filled (0 if no order was at the front).
    std::uint64_t exec_at(std::uint8_t side, std::int64_t price_ticks,
                          std::int64_t exec_qty) {
        PriceLevelL3* lvl = find_level(side, price_ticks);
        if (!lvl || !lvl->head || exec_qty <= 0) return 0;
        Order* head = lvl->head;
        const std::uint64_t id = head->order_id;
        if (head->qty > exec_qty) {
            head->qty       -= exec_qty;
            lvl->total_qty  -= exec_qty;
        } else {
            // Full fill of the head order.
            cancel_order(head->order_id);
        }
        ++seq_;
        return id;
    }

    // ---- queries ----

    bool best_bid(std::int64_t& price_out, std::int64_t& qty_out) const {
        if (bids_.empty()) return false;
        auto it = bids_.rbegin();
        price_out = it->first;
        qty_out   = it->second->total_qty;
        return true;
    }
    bool best_ask(std::int64_t& price_out, std::int64_t& qty_out) const {
        if (asks_.empty()) return false;
        auto it = asks_.begin();
        price_out = it->first;
        qty_out   = it->second->total_qty;
        return true;
    }

    // Compute exact queue position (qty ahead) for an order_id.
    // Returns -1 if id not found.
    std::int64_t queue_ahead(std::uint64_t order_id) const {
        Order* o = nullptr;
        if (!const_cast<IdMap&>(id_map_).find(order_id, o) || !o) return -1;
        std::int64_t ahead = 0;
        for (Order* p = o->level->head; p && p != o; p = p->next) ahead += p->qty;
        return ahead;
    }

    std::uint64_t seq()         const noexcept { return seq_; }
    std::size_t   bid_levels()  const noexcept { return bids_.size(); }
    std::size_t   ask_levels()  const noexcept { return asks_.size(); }
    std::size_t   live_orders() const noexcept { return id_map_.size(); }

private:
    using IdMap     = LfHashMap<std::uint64_t, Order*, 1u << 16>;
    using LevelMap  = std::map<std::int64_t, PriceLevelL3*>;

    PriceLevelL3* ensure_level(std::uint8_t side, std::int64_t px) {
        LevelMap& m = (side == 0) ? bids_ : asks_;
        auto it = m.find(px);
        if (it != m.end()) return it->second;
        PriceLevelL3* lvl = level_pool_.allocate();
        lvl->price_ticks = px;
        lvl->total_qty   = 0;
        lvl->head = lvl->tail = nullptr;
        lvl->order_count = 0;
        m.emplace(px, lvl);
        return lvl;
    }

    PriceLevelL3* find_level(std::uint8_t side, std::int64_t px) const {
        const LevelMap& m = (side == 0) ? bids_ : asks_;
        auto it = m.find(px);
        return it == m.end() ? nullptr : it->second;
    }

    void unlink_(Order* o) {
        PriceLevelL3* lvl = o->level;
        if (o->prev) o->prev->next = o->next;
        else         lvl->head     = o->next;
        if (o->next) o->next->prev = o->prev;
        else         lvl->tail     = o->prev;
        lvl->total_qty   -= o->qty;
        lvl->order_count -= 1;

        // Drop empty level from the map and return to pool.
        if (lvl->head == nullptr) {
            LevelMap& m = (o->side == 0) ? bids_ : asks_;
            m.erase(lvl->price_ticks);
            level_pool_.deallocate(lvl);
        }
    }

    PoolAllocator<Order, MaxOrders>           order_pool_;
    PoolAllocator<PriceLevelL3, MaxPriceLevels> level_pool_;
    IdMap         id_map_;
    LevelMap      bids_;
    LevelMap      asks_;
    std::uint64_t seq_{0};
};

} // namespace vpin
