#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/MarketEvent.hpp"
#include "QuantXCore/data/MarketTick.hpp"

namespace QuantXCore::data {

// Backward-compatible name for existing streamer callers.
using BinanceMarket = config::MarketType;

enum class BinanceStreamKind {
    AggTrade,
    BookTicker,
    Depth
};

struct StreamSubscription {
    std::string symbol;       ///< e.g. "BTCUSDT" (case-insensitive, normalized internally)
    BinanceStreamKind kind;
};

struct BinanceStreamerConfig {
    config::MarketType market{config::MarketType::Spot};
    config::Environment environment{config::Environment::SpotTestnet};
    std::vector<StreamSubscription> subscriptions;

    std::chrono::milliseconds initial_backoff{std::chrono::milliseconds(500)};
    std::chrono::milliseconds max_backoff{std::chrono::milliseconds(30'000)};
    std::chrono::seconds read_timeout{std::chrono::seconds(20)};

    std::size_t queue_capacity{1u << 16};

    [[nodiscard]] constexpr config::TradingConfig trading_config() const noexcept {
        return config::TradingConfig{market, environment};
    }
};

/**
 * @brief Bounded, thread-safe queue used to hand MarketTick objects from the
 *        network I/O thread to consumer thread(s) without forcing callback
 *        execution on the hot I/O path.
 *
 * Overflow policy: drops the oldest element to bound memory and keep the
 * producer (network thread) non-blocking. A zero-capacity queue safely
 * discards every pushed tick. Always populated (when capacity is non-zero)
 * regardless of whether a callback is also registered on BinanceStreamer.
 */
class MarketTickQueue {
public:
    explicit MarketTickQueue(std::size_t capacity);

    void push(MarketTick tick);
    bool try_pop(MarketTick& out);
    bool wait_pop(MarketTick& out, std::chrono::milliseconds timeout);

    [[nodiscard]] std::size_t size() const noexcept;

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<MarketTick> buffer_;
    std::size_t capacity_;
};

/**
 * @brief Bounded, thread-safe queue for typed market events.
 * Overflow drops the oldest event. A zero-capacity queue safely discards
 * every pushed event.
 */
class MarketEventQueue {
public:
    explicit MarketEventQueue(std::size_t capacity);

    void push(MarketEvent event);
    bool try_pop(MarketEvent& out);
    bool wait_pop(MarketEvent& out, std::chrono::milliseconds timeout);

    [[nodiscard]] std::size_t size() const noexcept;

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<MarketEvent> buffer_;
    std::size_t capacity_;
};

class BinanceStreamer;

namespace detail {

// Internal connection override for deterministic offline TLS/WebSocket tests.
// Leaves TLS peer verification and hostname verification unconditionally enabled.
struct StreamerConnectionOverride {
    std::string connect_host;
    std::string connect_port;
    std::optional<std::string> tls_server_host = std::nullopt;
    std::optional<std::filesystem::path> ca_bundle_path = std::nullopt;
    bool use_system_ca{false};
};

std::unique_ptr<BinanceStreamer> make_binance_streamer_for_test(
    BinanceStreamerConfig config,
    StreamerConnectionOverride override_opts);

} // namespace detail

/**
 * @brief Asynchronous, auto-reconnecting Binance WebSocket market data
 *        streamer. Converts aggTrade / bookTicker / depth payloads into
 *        QuantXCore::data::MarketTick objects.
 *
 * All networking (TLS + WebSocket handshake, read loop, reconnect with
 * exponential backoff) runs on a single internal background thread. The
 * public API is safe to call from any thread. Boost/Beast/Asio types are
 * confined to the .cpp via pimpl to keep this header lightweight for
 * downstream consumers.
 */
class BinanceStreamer {
public:
    using TickCallback = std::function<void(const MarketTick&)>;
    using EventCallback = std::function<void(const MarketEvent&)>;

    explicit BinanceStreamer(BinanceStreamerConfig config);
    ~BinanceStreamer();

    BinanceStreamer(const BinanceStreamer&) = delete;
    BinanceStreamer& operator=(const BinanceStreamer&) = delete;
    BinanceStreamer(BinanceStreamer&&) = delete;
    BinanceStreamer& operator=(BinanceStreamer&&) = delete;

    /// Invoked on the I/O thread for every parsed tick. Keep fast and
    /// non-blocking; callbacks must not call stop() on their own streamer.
    void set_tick_callback(TickCallback callback);

    /// Registers the typed event callback. For each parsed event, it executes
    /// synchronously on the streamer's I/O thread, before the legacy
    /// MarketTick callback and queue delivery. Keep it fast and non-blocking:
    /// a slow callback delays stream processing. It is invoked after the
    /// callback-registration mutex is released. Replacing or clearing this
    /// callback does not cancel a copy already taken for invocation. Do not
    /// call stop() on this streamer from its callback; that can self-join the
    /// I/O thread.
    void set_event_callback(EventCallback callback);

    /// Pull-based alternative (or complement) to the callback.
    MarketTickQueue& queue() noexcept;

    /// Pull-based typed event delivery.
    MarketEventQueue& event_queue() noexcept;

    void start();
    void stop();

    [[nodiscard]] bool is_connected() const noexcept;
    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] config::TradingConfig trading_config() const noexcept;
    [[nodiscard]] config::Endpoint resolved_endpoint() const noexcept;

private:
    struct Impl;
    struct TestConstructorTag {};
    std::unique_ptr<Impl> impl_;

    friend std::unique_ptr<BinanceStreamer> detail::make_binance_streamer_for_test(
        BinanceStreamerConfig config,
        detail::StreamerConnectionOverride override_opts);

public:
    BinanceStreamer(TestConstructorTag, std::unique_ptr<Impl> impl);
};

namespace detail {

// Internal message-delivery seam shared by the production WebSocket handler
// and deterministic unit tests. Callback suppliers must return a snapshot;
// production suppliers copy under their respective callback mutexes.
void process_market_message(
    std::string_view stream_name,
    const nlohmann::json& data,
    std::int64_t received_time_ms,
    MarketEventQueue& event_queue,
    MarketTickQueue& tick_queue,
    const std::function<BinanceStreamer::EventCallback()>& event_callback_snapshot,
    const std::function<BinanceStreamer::TickCallback()>& tick_callback_snapshot);

} // namespace detail

} // namespace QuantXCore::data
