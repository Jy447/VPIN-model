#pragma once
//
// Live Binance WebSocket feed handler — depth + trades.
//
// Build dependency: this header gates on `<boost/beast.hpp>`.  If boost
// isn't available the rest of the project still builds; the feed handler
// just isn't compiled.
//
// Stream URL (combined):
//   wss://stream.binance.com:9443/stream?streams=btcusdt@depth@100ms/btcusdt@aggTrade
//
// Message shapes:
//   depth   {"e":"depthUpdate","E":<ts>,"s":"BTCUSDT","U":<seq_first>,
//            "u":<seq_last>,"b":[[px,qty],...],"a":[[px,qty],...]}
//   trade   {"e":"aggTrade","E":<ts>,"s":"BTCUSDT","p":<px>,"q":<qty>,
//            "T":<trade_ts_ms>,"m":<is_buyer_maker>}
//
// Sequence-gap recovery (skipped here for brevity; production needs):
//   1. Connect to WS, buffer events.
//   2. Pull REST snapshot.
//   3. Drop buffered events whose `u` < snapshot.lastUpdateId.
//   4. Apply remaining events; require contiguity (event.U == prev.u + 1).
//
// Time skew:
//   `E` is exchange-side; subtract from local steady_clock to derive lag.
//   On gap > 5 seconds, force a snapshot resync.
//
#if __has_include(<boost/beast.hpp>)
#  include "order_book.hpp"
#  include "replay.hpp"
#  include "spsc_ring.hpp"

#  include <boost/asio/connect.hpp>
#  include <boost/asio/io_context.hpp>
#  include <boost/asio/ip/tcp.hpp>
#  include <boost/asio/ssl.hpp>
#  include <boost/beast/core.hpp>
#  include <boost/beast/ssl.hpp>
#  include <boost/beast/websocket.hpp>
#  include <boost/beast/websocket/ssl.hpp>

#  include <atomic>
#  include <cstdint>
#  include <cstring>
#  include <string>
#  include <thread>

namespace vpin {

namespace beast       = boost::beast;
namespace ssl         = boost::asio::ssl;
using     tcp_t       = boost::asio::ip::tcp;
using     ws_stream_t = beast::websocket::stream<beast::ssl_stream<beast::tcp_stream>>;

// Tiny zero-allocation JSON-ish extractor for Binance's flat schema.
// We don't parse general JSON; we look for the specific keys we need.
// This avoids a rapidjson/simdjson dep on the hot path.
class JsonScrubber {
public:
    explicit JsonScrubber(const char* s, std::size_t n) : s_(s), n_(n) {}

    // Returns position after the value of the named key, or nullptr.
    const char* find_key(const char* key) const noexcept {
        const std::size_t klen = std::strlen(key);
        for (std::size_t i = 0; i + klen + 3 < n_; ++i) {
            if (s_[i] == '"' && std::memcmp(&s_[i + 1], key, klen) == 0
                && s_[i + 1 + klen] == '"' && s_[i + 2 + klen] == ':') {
                return &s_[i + 3 + klen];
            }
        }
        return nullptr;
    }

    // Reads a quoted-string number "123.45" → double, or a bare number.
    static double read_num(const char* p, const char* end) noexcept {
        if (!p || p >= end) return 0.0;
        if (*p == '"') ++p;
        return std::strtod(p, nullptr);
    }

    static std::int64_t read_int(const char* p, const char* end) noexcept {
        if (!p || p >= end) return 0;
        if (*p == '"') ++p;
        return std::strtoll(p, nullptr, 10);
    }

private:
    const char* s_;
    std::size_t n_;
};

// Producer-side view: writes Events into a SpscRing the strategy reads.
struct FeedHandlerCfg {
    std::string host          = "stream.binance.com";
    std::string port          = "9443";
    std::string streams_path  = "/stream?streams=btcusdt@depth@100ms/btcusdt@aggTrade";
    double      tick_size     = 0.01;
};

template <std::size_t QueueCap = (1u << 16)>
class BinanceFeedHandler {
public:
    using EventQ = SpscRing<Event, QueueCap>;

    explicit BinanceFeedHandler(EventQ& q, FeedHandlerCfg cfg = {})
        : q_(q), cfg_(std::move(cfg)) {}

    void start() {
        if (running_.exchange(true)) return;
        worker_ = std::thread([this]{ this->run(); });
    }
    void stop() {
        running_.store(false);
        if (worker_.joinable()) worker_.join();
    }
    ~BinanceFeedHandler() { stop(); }

    std::uint64_t messages_received() const noexcept { return msgs_.load(); }
    std::uint64_t events_emitted() const noexcept { return events_.load(); }

private:
    void run() {
        try {
            boost::asio::io_context     ioc;
            ssl::context                ctx{ssl::context::tlsv12_client};
            ctx.set_default_verify_paths();
            tcp_t::resolver             resolver{ioc};
            ws_stream_t                 ws{ioc, ctx};

            auto const results = resolver.resolve(cfg_.host, cfg_.port);
            beast::get_lowest_layer(ws).connect(results);
            if (!SSL_set_tlsext_host_name(ws.next_layer().native_handle(),
                                          cfg_.host.c_str())) {
                throw beast::system_error{
                    beast::error_code{static_cast<int>(::ERR_get_error()),
                                      boost::asio::error::get_ssl_category()}};
            }
            ws.next_layer().handshake(ssl::stream_base::client);
            ws.handshake(cfg_.host + ":" + cfg_.port, cfg_.streams_path);

            beast::flat_buffer buf;
            while (running_.load()) {
                buf.clear();
                ws.read(buf);
                msgs_.fetch_add(1, std::memory_order_relaxed);
                handle_message(reinterpret_cast<const char*>(buf.data().data()),
                               buf.size());
            }
            ws.close(beast::websocket::close_code::normal);
        } catch (const std::exception&) {
            running_.store(false);
        }
    }

    void handle_message(const char* data, std::size_t n) {
        // Combined-stream payload wraps each tick in {"stream":"...","data":{...}}.
        // We just look for "depthUpdate" or "aggTrade" inside the whole blob
        // and dispatch.
        if (std::memmem(data, n, "depthUpdate", 11)) {
            handle_depth(data, n);
        } else if (std::memmem(data, n, "aggTrade", 8)) {
            handle_trade(data, n);
        }
    }

    void handle_depth(const char* data, std::size_t n) {
        JsonScrubber js{data, n};
        const char* end = data + n;

        // Bids array: "b":[[px,qty],...]
        emit_levels_(js.find_key("b"), end, Side::Bid);
        emit_levels_(js.find_key("a"), end, Side::Ask);
    }

    void emit_levels_(const char* p, const char* end, Side s) {
        if (!p) return;
        // p points just past the colon; skip whitespace and '['.
        while (p < end && (*p == ' ' || *p == '[')) ++p;
        const auto now_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        while (p < end && *p != ']') {
            // each pair: "px","qty"
            while (p < end && (*p == ',' || *p == ' ' || *p == '[')) ++p;
            const double px = JsonScrubber::read_num(p, end);
            // skip past px's closing quote and comma
            while (p < end && *p != ',') ++p; ++p;
            while (p < end && (*p == ' ' || *p == '"')) ++p;
            const double qty = std::strtod(p, nullptr);
            while (p < end && *p != ']') ++p; ++p; // close pair
            const auto px_ticks = static_cast<std::int64_t>(px / cfg_.tick_size + 0.5);
            const auto q        = static_cast<std::int64_t>(qty * 1e8 + 0.5); // 1e-8 lot
            DepthEvent ev{now_ns, s, px_ticks, q};
            while (!q_.try_push(Event{ev}) && running_.load()) {
                std::this_thread::yield();
            }
            events_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void handle_trade(const char* data, std::size_t n) {
        JsonScrubber js{data, n};
        const char* end = data + n;
        const double  px  = JsonScrubber::read_num(js.find_key("p"), end);
        const double  qty = JsonScrubber::read_num(js.find_key("q"), end);
        const char* mp = js.find_key("m");
        const bool buyer_maker = mp && (*mp == 't' || (*mp == '"' && mp[1] == 't'));
        const Side aggressor = buyer_maker ? Side::Ask : Side::Bid;
        const auto px_ticks = static_cast<std::int64_t>(px / cfg_.tick_size + 0.5);
        const auto q        = static_cast<std::int64_t>(qty * 1e8 + 0.5);
        const auto now_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        TradeEvent ev{now_ns, px_ticks, q, aggressor};
        while (!q_.try_push(Event{ev}) && running_.load()) {
            std::this_thread::yield();
        }
        events_.fetch_add(1, std::memory_order_relaxed);
    }

    EventQ&                       q_;
    FeedHandlerCfg                cfg_;
    std::thread                   worker_;
    std::atomic<bool>             running_{false};
    std::atomic<std::uint64_t>    msgs_{0};
    std::atomic<std::uint64_t>    events_{0};
};

} // namespace vpin

#endif  // boost/beast.hpp present
