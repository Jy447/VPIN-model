#pragma once
#include "spsc_ring.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

// Risk daemon — the "kill switch beyond the strategy."
//
// Sits on its own thread, on its own SpscRing fed by:
//   - the strategy (every fill / quote-out / heartbeat)
//   - the feed handler (every inbound msg, optional)
//
// It monitors three families of limits:
//   1. **PnL**            : if equity drawdown ≥ kMaxDD, set kill-flag.
//   2. **Position**       : if |inventory| > kMaxAbsInv, set kill-flag.
//   3. **Message rate**   : if outbound order rate > kMaxOrderRate, set kill-flag.
//
// The kill-flag is a single atomic<bool> the strategy reads on every quote.
// A "soft kill" widens spreads first; a "hard kill" pulls all quotes and
// blocks future ones.
//
// Why a separate thread:
//   - The strategy is on a pinned core hot-spinning; it cannot do timer-
//     based bookkeeping.  The risk daemon ticks at 1 ms or 10 ms granularity
//     using its own clock and is allowed to use OS sleep.
//   - A bug in the strategy that wedges the loop *cannot* prevent the
//     risk daemon from killing quotes — it's on a different core with its
//     own copy of state.

namespace vpin {

// Events the strategy publishes to risk.
struct RiskEvent {
    enum Kind : std::uint8_t { kFill = 0, kQuoteOut = 1, kHeartbeat = 2 };
    std::uint64_t ts_ns{0};
    Kind          kind{kHeartbeat};
    double        signed_qty{0.0};   // +qty buy fill, -qty sell fill
    double        fill_px{0.0};
    double        equity{0.0};       // strategy's MTM as of this event
};

struct RiskLimits {
    double max_drawdown_dollars{1'000.0};
    double max_abs_inventory_units{50.0};
    double max_orders_per_sec{50.0};
    bool   hard_kill_on_breach{true};
};

class RiskDaemon {
public:
    using EventQ = SpscRing<RiskEvent, 1u << 14>;

    explicit RiskDaemon(RiskLimits limits) : limits_(limits) {}

    // Strategy/quoter reads this every tick.
    bool kill_active() const noexcept { return kill_.load(std::memory_order_acquire); }

    // Strategy publishes events into queue() from its thread.
    EventQ& queue() noexcept { return q_; }

    // Owner thread starts/stops the monitor.  start() spawns the daemon thread.
    void start() {
        if (running_.exchange(true, std::memory_order_acq_rel)) return;
        worker_ = std::thread([this]{ this->loop(); });
    }
    void stop() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) return;
        if (worker_.joinable()) worker_.join();
    }
    ~RiskDaemon() { stop(); }

    // Telemetry — read-only snapshot.
    struct Snapshot {
        double        equity_high{0.0};
        double        cur_equity{0.0};
        double        cur_inventory{0.0};
        std::uint64_t orders_in_window{0};
        std::uint64_t breaches_total{0};
    };
    Snapshot snapshot() const noexcept {
        return Snapshot{equity_high_, cur_equity_, cur_inv_, orders_in_window_, breaches_};
    }

private:
    void loop() {
        using namespace std::chrono;
        auto last_window_start = steady_clock::now();
        std::uint64_t orders_this_window = 0;

        while (running_.load(std::memory_order_acquire)) {
            RiskEvent ev;
            while (q_.try_pop(ev)) {
                if (ev.kind == RiskEvent::kFill) {
                    cur_inv_    += ev.signed_qty;
                    cur_equity_ = ev.equity;
                    if (cur_equity_ > equity_high_) equity_high_ = cur_equity_;
                } else if (ev.kind == RiskEvent::kQuoteOut) {
                    ++orders_this_window;
                } else { // heartbeat
                    cur_equity_ = ev.equity;
                    if (cur_equity_ > equity_high_) equity_high_ = cur_equity_;
                }
                check_limits_();
            }

            // Window-based message-rate check.
            auto now = steady_clock::now();
            const double secs = duration<double>(now - last_window_start).count();
            if (secs >= 1.0) {
                const double rate = orders_this_window / secs;
                if (rate > limits_.max_orders_per_sec) trip_("order-rate");
                orders_in_window_     = orders_this_window;
                orders_this_window    = 0;
                last_window_start     = now;
            }
            std::this_thread::sleep_for(microseconds(500));
        }
    }

    void check_limits_() {
        const double dd = equity_high_ - cur_equity_;
        if (dd > limits_.max_drawdown_dollars) trip_("max-DD");
        if (std::abs(cur_inv_) > limits_.max_abs_inventory_units) trip_("max-inv");
    }

    void trip_(const char* /*reason*/) {
        ++breaches_;
        if (limits_.hard_kill_on_breach) kill_.store(true, std::memory_order_release);
    }

    RiskLimits           limits_;
    EventQ               q_;
    std::thread          worker_;
    std::atomic<bool>    running_{false};
    std::atomic<bool>    kill_{false};

    // Daemon-thread-local state (safe to read from snapshot via approx).
    double        equity_high_{0.0};
    double        cur_equity_{0.0};
    double        cur_inv_{0.0};
    std::uint64_t orders_in_window_{0};
    std::uint64_t breaches_{0};
};

} // namespace vpin
