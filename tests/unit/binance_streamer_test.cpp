// tests/unit/binance_streamer_test.cpp

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <gtest/gtest.h>

#include "QuantXCore/data/BinanceStreamer.hpp"
#include "QuantXCore/data/MarketTick.hpp"

using namespace QuantXCore::data;
using namespace std::chrono_literals;

namespace {

bool live_net_tests_enabled() {
    const char* flag = std::getenv("QUANTXCORE_RUN_LIVE_NET_TESTS");
    return flag != nullptr && std::string(flag) == "1";
}

bool is_known_symbol(const std::string& symbol) {
    return symbol == "BTCUSDT" || symbol == "ETHUSDT";
}

using nlohmann::json;

json agg_trade_payload() {
    return {{"e", "aggTrade"}, {"E", 1700000000100LL}, {"T", 1700000000101LL},
            {"s", "BTCUSDT"}, {"a", 7001}, {"f", 6999}, {"l", 7000},
            {"p", "43123.45"}, {"q", "0.125"}, {"m", true}};
}

json book_ticker_payload() {
    return {{"e", "bookTicker"}, {"E", 1700000000200LL}, {"s", "ETHUSDT"},
            {"u", 801}, {"b", "2200.10"}, {"B", "1.25"},
            {"a", "2200.20"}, {"A", "2.50"}};
}

json depth_payload() {
    return {{"e", "depthUpdate"}, {"E", 1700000000300LL}, {"s", "BTCUSDT"},
            {"U", 900}, {"u", 905}, {"pu", 899},
            {"b", json::array({json::array({"43000.00", "0.5"}),
                               json::array({"42999.50", "1.25"})})},
            {"a", json::array({json::array({"43000.50", "0.75"}),
                               json::array({"43001.00", "2.0"})})}};
}

void dispatch_test_message(
    std::string_view stream, const json& payload, std::int64_t received_time,
    MarketEventQueue& events, MarketTickQueue& ticks,
    const BinanceStreamer::EventCallback& event_callback,
    const BinanceStreamer::TickCallback& tick_callback) {
    QuantXCore::data::detail::process_market_message(
        stream, payload, received_time, events, ticks,
        [&] { return event_callback; }, [&] { return tick_callback; });
}

MarketTick make_tick(std::uint64_t id) {
    MarketTick tick;
    tick.timestamp = 1'700'000'000'000ULL + id;
    tick.symbol = (id % 2u == 0u) ? "BTCUSDT" : "ETHUSDT";
    tick.price = 50'000.0 + static_cast<double>(id) * 0.25;
    tick.volume = 0.1 + static_cast<double>(id) * 0.01;
    tick.isBuyerMaker = (id % 3u == 0u);
    tick.trade_id = id;
    return tick;
}

void expect_tick_eq(const MarketTick& actual, const MarketTick& expected) {
    EXPECT_EQ(actual.timestamp, expected.timestamp);
    EXPECT_EQ(actual.symbol, expected.symbol);
    EXPECT_DOUBLE_EQ(actual.price, expected.price);
    EXPECT_DOUBLE_EQ(actual.volume, expected.volume);
    EXPECT_EQ(actual.isBuyerMaker, expected.isBuyerMaker);
    EXPECT_EQ(actual.trade_id, expected.trade_id);
}

} // namespace

TEST(BinanceStreamerTypedDispatchTest, AggTradePreservesAllTypedParserFields) {
    constexpr std::int64_t received_time = 1700000000999LL;
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    dispatch_test_message("btcusdt@aggTrade", agg_trade_payload(), received_time,
                          events, ticks, {}, {});

    MarketEvent actual;
    ASSERT_TRUE(events.try_pop(actual));
    ASSERT_TRUE(std::holds_alternative<TradeEvent>(actual));
    const auto& trade = std::get<TradeEvent>(actual);
    EXPECT_EQ(trade.symbol, "BTCUSDT");
    EXPECT_EQ(trade.event_time_ms, 1700000000100LL);
    EXPECT_EQ(trade.trade_time_ms, 1700000000101LL);
    EXPECT_EQ(trade.received_time_ms, received_time);
    EXPECT_DOUBLE_EQ(trade.price, 43123.45);
    EXPECT_DOUBLE_EQ(trade.quantity, 0.125);
    EXPECT_TRUE(trade.is_buyer_maker);
    EXPECT_EQ(trade.aggregate_trade_id, 7001u);
    EXPECT_EQ(trade.first_trade_id, 6999u);
    EXPECT_EQ(trade.last_trade_id, 7000u);
}

TEST(BinanceStreamerTypedDispatchTest, BookTickerPreservesTypedFields) {
    constexpr std::int64_t received_time = 1700000000999LL;
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    dispatch_test_message("ethusdt@bookTicker", book_ticker_payload(), received_time,
                          events, ticks, {}, {});

    MarketEvent actual;
    ASSERT_TRUE(events.try_pop(actual));
    ASSERT_TRUE(std::holds_alternative<BookTickerEvent>(actual));
    const auto& ticker = std::get<BookTickerEvent>(actual);
    EXPECT_EQ(ticker.symbol, "ETHUSDT");
    EXPECT_EQ(ticker.event_time_ms, 1700000000200LL);
    EXPECT_EQ(ticker.received_time_ms, received_time);
    EXPECT_DOUBLE_EQ(ticker.bid_price, 2200.10);
    EXPECT_DOUBLE_EQ(ticker.bid_quantity, 1.25);
    EXPECT_DOUBLE_EQ(ticker.ask_price, 2200.20);
    EXPECT_DOUBLE_EQ(ticker.ask_quantity, 2.50);
    EXPECT_EQ(ticker.update_id, 801u);
}

TEST(BinanceStreamerTypedDispatchTest, DepthPreservesIdsAndAllLevels) {
    constexpr std::int64_t received_time = 1700000000999LL;
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    dispatch_test_message("btcusdt@depth@100ms", depth_payload(), received_time,
                          events, ticks, {}, {});

    MarketEvent actual;
    ASSERT_TRUE(events.try_pop(actual));
    ASSERT_TRUE(std::holds_alternative<DepthEvent>(actual));
    const auto& depth = std::get<DepthEvent>(actual);
    EXPECT_EQ(depth.event_type, "depthUpdate");
    EXPECT_EQ(depth.event_time_ms, 1700000000300LL);
    EXPECT_EQ(depth.received_time_ms, received_time);
    EXPECT_EQ(depth.symbol, "BTCUSDT");
    EXPECT_EQ(depth.first_update_id, 900u);
    EXPECT_EQ(depth.final_update_id, 905u);
    EXPECT_EQ(depth.pu_update_id, 899u);
    ASSERT_EQ(depth.bids.size(), 2u);
    EXPECT_DOUBLE_EQ(depth.bids[0].price, 43000.00);
    EXPECT_DOUBLE_EQ(depth.bids[0].quantity, 0.5);
    EXPECT_DOUBLE_EQ(depth.bids[1].price, 42999.50);
    EXPECT_DOUBLE_EQ(depth.bids[1].quantity, 1.25);
    ASSERT_EQ(depth.asks.size(), 2u);
    EXPECT_DOUBLE_EQ(depth.asks[0].price, 43000.50);
    EXPECT_DOUBLE_EQ(depth.asks[0].quantity, 0.75);
    EXPECT_DOUBLE_EQ(depth.asks[1].price, 43001.00);
    EXPECT_DOUBLE_EQ(depth.asks[1].quantity, 2.0);
}

TEST(BinanceStreamerTypedDispatchTest, CallbackReceivesEventAndReplacementGetsLaterEvents) {
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    std::vector<std::uint64_t> first_ids;
    std::vector<std::uint64_t> replacement_ids;
    BinanceStreamer::EventCallback active_callback = [&](const MarketEvent& event) {
        first_ids.push_back(*std::get<TradeEvent>(event).aggregate_trade_id);
    };
    dispatch_test_message("btcusdt@aggTrade", agg_trade_payload(), 1700000000999LL,
                          events, ticks, active_callback, {});

    active_callback = [&](const MarketEvent& event) {
        replacement_ids.push_back(*std::get<TradeEvent>(event).aggregate_trade_id);
    };
    auto next = agg_trade_payload();
    next["a"] = 7002;
    dispatch_test_message("btcusdt@aggTrade", next, 1700000001000LL,
                          events, ticks, active_callback, {});
    EXPECT_EQ(first_ids, (std::vector<std::uint64_t>{7001}));
    EXPECT_EQ(replacement_ids, (std::vector<std::uint64_t>{7002}));
}

TEST(BinanceStreamerTypedDispatchTest, PublicRegistrationCanReplaceAndClearCallback) {
    BinanceStreamerConfig config;
    config.queue_capacity = 4;
    BinanceStreamer streamer(config);

    auto first_lifetime = std::make_shared<int>(1);
    std::weak_ptr<int> first_weak = first_lifetime;
    streamer.set_event_callback([first_lifetime](const MarketEvent&) {});
    first_lifetime.reset();
    EXPECT_FALSE(first_weak.expired());

    auto replacement_lifetime = std::make_shared<int>(2);
    std::weak_ptr<int> replacement_weak = replacement_lifetime;
    streamer.set_event_callback([replacement_lifetime](const MarketEvent&) {});
    replacement_lifetime.reset();
    EXPECT_TRUE(first_weak.expired());
    EXPECT_FALSE(replacement_weak.expired());

    streamer.set_event_callback({});
    EXPECT_TRUE(replacement_weak.expired());
}

TEST(BinanceStreamerTypedDispatchTest, CallbackRunsAfterSnapshotSupplierReleasesMutex) {
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    std::mutex registration_mutex;
    bool callback_acquired_mutex = false;
    BinanceStreamer::EventCallback callback = [&](const MarketEvent&) {
        if (registration_mutex.try_lock()) {
            callback_acquired_mutex = true;
            registration_mutex.unlock();
        }
    };

    QuantXCore::data::detail::process_market_message(
        "btcusdt@aggTrade", agg_trade_payload(), 1700000000999LL, events, ticks,
        [&] {
            std::lock_guard<std::mutex> lock(registration_mutex);
            return callback;
        },
        [] { return BinanceStreamer::TickCallback{}; });
    EXPECT_TRUE(callback_acquired_mutex);
}

TEST(BinanceStreamerTypedDispatchTest, InvalidTypedPayloadStillDeliversLegacyTick) {
    auto payload = agg_trade_payload();
    payload.erase("f");
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    int legacy_callbacks = 0;
    dispatch_test_message("btcusdt@aggTrade", payload, 1700000000999LL,
                          events, ticks, {}, [&](const MarketTick& tick) {
                              ++legacy_callbacks;
                              EXPECT_EQ(tick.symbol, "BTCUSDT");
                              EXPECT_DOUBLE_EQ(tick.price, 43123.45);
                              EXPECT_DOUBLE_EQ(tick.volume, 0.125);
                              EXPECT_EQ(tick.timestamp, 1700000000101ULL);
                              EXPECT_EQ(tick.trade_id, 7001u);
                              EXPECT_TRUE(tick.isBuyerMaker);
                          });

    EXPECT_EQ(events.size(), 0u);
    EXPECT_EQ(legacy_callbacks, 1);
    MarketTick tick;
    ASSERT_TRUE(ticks.try_pop(tick));
    EXPECT_EQ(tick.symbol, "BTCUSDT");
}

TEST(BinanceStreamerTypedDispatchTest, TypedCallbackExceptionDoesNotBlockLegacyDelivery) {
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    int legacy_callbacks = 0;
    dispatch_test_message("btcusdt@aggTrade", agg_trade_payload(), 1700000000999LL,
                          events, ticks,
                          [](const MarketEvent&) { throw std::runtime_error("test failure"); },
                          [&](const MarketTick&) { ++legacy_callbacks; });
    EXPECT_EQ(events.size(), 1u);
    EXPECT_EQ(legacy_callbacks, 1);
    EXPECT_EQ(ticks.size(), 1u);
}

TEST(BinanceStreamerTypedDispatchTest, CallbackSnapshotExceptionDoesNotBlockLegacyDelivery) {
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    int legacy_callbacks = 0;
    QuantXCore::data::detail::process_market_message(
        "btcusdt@aggTrade", agg_trade_payload(), 1700000000999LL, events, ticks,
        []() -> BinanceStreamer::EventCallback { throw std::runtime_error("snapshot failure"); },
        [&] {
            return BinanceStreamer::TickCallback([&](const MarketTick&) { ++legacy_callbacks; });
        });
    EXPECT_EQ(events.size(), 1u);
    EXPECT_EQ(legacy_callbacks, 1);
    EXPECT_EQ(ticks.size(), 1u);
}

TEST(BinanceStreamerTypedDispatchTest, LegacyCallbackExceptionPropagatesBeforeQueuePush) {
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    EXPECT_THROW(
        dispatch_test_message("btcusdt@aggTrade", agg_trade_payload(), 1700000000999LL,
                              events, ticks, {},
                              [](const MarketTick&) { throw std::runtime_error("legacy failure"); }),
        std::runtime_error);
    EXPECT_EQ(events.size(), 1u);
    EXPECT_EQ(ticks.size(), 0u);
}

TEST(BinanceStreamerTypedDispatchTest, UnknownStreamDoesNotProduceTypedOrLegacyEvents) {
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    int event_callbacks = 0;
    dispatch_test_message("btcusdt@unknown", agg_trade_payload(), 1700000000999LL,
                          events, ticks, [&](const MarketEvent&) { ++event_callbacks; }, {});
    EXPECT_EQ(events.size(), 0u);
    EXPECT_EQ(event_callbacks, 0);
    EXPECT_EQ(ticks.size(), 0u);
}

TEST(BinanceStreamerTypedDispatchTest, LegacyCallbackAndQueueDeliveryRemainCompatible) {
    MarketEventQueue events(4);
    MarketTickQueue ticks(4);
    int callback_count = 0;
    dispatch_test_message("btcusdt@aggTrade", agg_trade_payload(), 1700000000999LL,
                          events, ticks, {}, [&](const MarketTick& tick) {
                              ++callback_count;
                              EXPECT_EQ(ticks.size(), 0u);
                              EXPECT_EQ(tick.timestamp, 1700000000101ULL);
                          });
    EXPECT_EQ(callback_count, 1);
    EXPECT_EQ(ticks.size(), 1u);
    MarketTick tick;
    ASSERT_TRUE(ticks.try_pop(tick));
    EXPECT_EQ(tick.trade_id, 7001u);
}

class BinanceStreamerLiveTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!live_net_tests_enabled()) {
            GTEST_SKIP() << "Set QUANTXCORE_RUN_LIVE_NET_TESTS=1 to run live "
                            "Binance WebSocket integration tests.";
        }
    }
};

TEST(MarketEventQueueTest, PreservesFifoAndSupportsTryPopAndTimedWait) {
    MarketEventQueue queue(3);
    TradeEvent first;
    first.symbol = "BTCUSDT";
    first.aggregate_trade_id = 10;
    BookTickerEvent second;
    second.symbol = "ETHUSDT";
    second.update_id = 20;
    queue.push(first);
    queue.push(second);

    MarketEvent event;
    ASSERT_TRUE(queue.try_pop(event));
    ASSERT_TRUE(std::holds_alternative<TradeEvent>(event));
    EXPECT_EQ(std::get<TradeEvent>(event).aggregate_trade_id, 10u);
    ASSERT_TRUE(queue.wait_pop(event, 10ms));
    ASSERT_TRUE(std::holds_alternative<BookTickerEvent>(event));
    EXPECT_EQ(std::get<BookTickerEvent>(event).update_id, 20u);
    EXPECT_FALSE(queue.try_pop(event));
    EXPECT_FALSE(queue.wait_pop(event, 1ms));
}

TEST(MarketEventQueueTest, DropsOldestWhenAtCapacity) {
    MarketEventQueue queue(2);
    TradeEvent first;
    first.symbol = "first";
    TradeEvent second;
    second.symbol = "second";
    TradeEvent third;
    third.symbol = "third";
    queue.push(first);
    queue.push(second);
    queue.push(third);

    MarketEvent event;
    ASSERT_TRUE(queue.try_pop(event));
    EXPECT_EQ(std::get<TradeEvent>(event).symbol, "second");
    ASSERT_TRUE(queue.try_pop(event));
    EXPECT_EQ(std::get<TradeEvent>(event).symbol, "third");
    EXPECT_FALSE(queue.try_pop(event));
}

TEST(MarketEventQueueTest, ZeroCapacitySafelyDiscardsEvents) {
    MarketEventQueue queue(0);
    queue.push(TradeEvent{});
    EXPECT_EQ(queue.size(), 0u);
    MarketEvent event;
    EXPECT_FALSE(queue.try_pop(event));
    EXPECT_FALSE(queue.wait_pop(event, 1ms));
}

TEST(MarketTickQueueTest, ZeroCapacitySafelyDiscardsTicks) {
    MarketTickQueue queue(0);
    EXPECT_EQ(queue.size(), 0u);

    queue.push(make_tick(1));
    queue.push(make_tick(2));
    queue.push(make_tick(3));
    EXPECT_EQ(queue.size(), 0u);

    const MarketTick sentinel = make_tick(999);
    MarketTick tick = sentinel;
    EXPECT_FALSE(queue.try_pop(tick));
    expect_tick_eq(tick, sentinel);

    EXPECT_FALSE(queue.wait_pop(tick, 1ms));
    expect_tick_eq(tick, sentinel);
    EXPECT_EQ(queue.size(), 0u);
}

TEST(MarketTickQueueTest, PreservesFifoAndSupportsTryPopAndTimedWait) {
    MarketTickQueue queue(3);
    const MarketTick first = make_tick(10);
    const MarketTick second = make_tick(20);
    const MarketTick third = make_tick(30);

    queue.push(first);
    queue.push(second);
    queue.push(third);
    EXPECT_EQ(queue.size(), 3u);

    MarketTick tick;
    ASSERT_TRUE(queue.try_pop(tick));
    expect_tick_eq(tick, first);
    EXPECT_EQ(queue.size(), 2u);

    ASSERT_TRUE(queue.wait_pop(tick, 10ms));
    expect_tick_eq(tick, second);
    EXPECT_EQ(queue.size(), 1u);

    ASSERT_TRUE(queue.try_pop(tick));
    expect_tick_eq(tick, third);
    EXPECT_EQ(queue.size(), 0u);

    const MarketTick sentinel = make_tick(999);
    tick = sentinel;
    EXPECT_FALSE(queue.try_pop(tick));
    expect_tick_eq(tick, sentinel);
    EXPECT_FALSE(queue.wait_pop(tick, 1ms));
    expect_tick_eq(tick, sentinel);
}

TEST(MarketTickQueueTest, DropsOldestWhenAtCapacity) {
    MarketTickQueue queue(2);
    queue.push(make_tick(1));
    queue.push(make_tick(2));
    queue.push(make_tick(3));
    queue.push(make_tick(4));
    EXPECT_EQ(queue.size(), 2u);

    MarketTick tick;
    ASSERT_TRUE(queue.try_pop(tick));
    expect_tick_eq(tick, make_tick(3));
    ASSERT_TRUE(queue.try_pop(tick));
    expect_tick_eq(tick, make_tick(4));
    EXPECT_EQ(queue.size(), 0u);
    EXPECT_FALSE(queue.try_pop(tick));

    MarketTickQueue single(1);
    single.push(make_tick(100));
    EXPECT_EQ(single.size(), 1u);
    single.push(make_tick(101));
    single.push(make_tick(102));
    EXPECT_EQ(single.size(), 1u);

    ASSERT_TRUE(single.try_pop(tick));
    expect_tick_eq(tick, make_tick(102));
    EXPECT_EQ(single.size(), 0u);
    EXPECT_FALSE(single.try_pop(tick));
}

TEST(MarketTickQueueTest, WaitPopUnblocksWhenProducerPushesTick) {
    MarketTickQueue queue(2);
    const MarketTick expected = make_tick(42);

    std::thread producer([&] {
        std::this_thread::sleep_for(10ms);
        queue.push(expected);
    });

    MarketTick actual;
    const bool popped = queue.wait_pop(actual, 500ms);
    producer.join();

    ASSERT_TRUE(popped);
    expect_tick_eq(actual, expected);
    EXPECT_EQ(queue.size(), 0u);
}

TEST(MarketTickQueueTest, RandomizedOperationsMatchBoundedFifoOracle) {
    const std::vector<std::size_t> capacities{0u, 1u, 2u, 3u, 5u, 16u};
    const MarketTick sentinel = make_tick(999'999u);

    for (const std::size_t capacity : capacities) {
        for (std::uint32_t seed = 1u; seed <= 4u; ++seed) {
            SCOPED_TRACE(::testing::Message()
                         << "capacity=" << capacity << " seed=" << seed);
            MarketTickQueue queue(capacity);
            std::deque<MarketTick> model;
            std::mt19937 rng(seed * 1009u + static_cast<std::uint32_t>(capacity));
            std::uniform_int_distribution<int> op_dist(0, 9);
            std::uint64_t next_id = 1u;

            for (int step = 0; step < 200; ++step) {
                const int op = op_dist(rng);
                if (op < 5) {
                    const MarketTick tick = make_tick(next_id++);
                    queue.push(tick);
                    if (capacity > 0u) {
                        if (model.size() >= capacity) {
                            model.pop_front();
                        }
                        model.push_back(tick);
                    }
                } else {
                    MarketTick actual = sentinel;
                    const bool popped = (op < 8)
                        ? queue.try_pop(actual)
                        : queue.wait_pop(actual, 0ms);
                    if (model.empty()) {
                        EXPECT_FALSE(popped);
                        expect_tick_eq(actual, sentinel);
                    } else {
                        ASSERT_TRUE(popped);
                        expect_tick_eq(actual, model.front());
                        model.pop_front();
                    }
                }

                ASSERT_EQ(queue.size(), model.size());
                ASSERT_LE(queue.size(), capacity);
            }

            while (!model.empty()) {
                MarketTick actual;
                ASSERT_TRUE(queue.try_pop(actual));
                expect_tick_eq(actual, model.front());
                model.pop_front();
            }
            EXPECT_EQ(queue.size(), 0u);
            MarketTick leftover = sentinel;
            EXPECT_FALSE(queue.try_pop(leftover));
            expect_tick_eq(leftover, sentinel);
        }
    }
}

TEST_F(BinanceStreamerLiveTest, ReceivesLiveTicksViaQueue) {
    BinanceStreamerConfig config;
    config.market = BinanceMarket::Spot;
    config.environment = QuantXCore::config::Environment::Production;
    config.subscriptions = {
        {"BTCUSDT", BinanceStreamKind::AggTrade},
        {"ETHUSDT", BinanceStreamKind::BookTicker},
    };
    config.initial_backoff = 500ms;
    config.max_backoff = 5s;
    config.read_timeout = 20s;
    config.queue_capacity = 1u << 12;

    BinanceStreamer streamer(config);
    streamer.start();

    std::vector<MarketTick> received;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    constexpr std::size_t kMinTicks = 3;
    constexpr std::size_t kTargetTicks = 5;

    while (received.size() < kTargetTicks &&
           std::chrono::steady_clock::now() < deadline) {
        MarketTick tick;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            break;
        }

        if (streamer.queue().wait_pop(tick, remaining)) {
            std::cout << "[tick] symbol=" << tick.symbol
                      << " price=" << tick.price
                      << " volume=" << tick.volume
                      << " ts=" << tick.timestamp
                      << '\n';
            received.push_back(tick);
        }
    }

    streamer.stop();

    ASSERT_GE(received.size(), kMinTicks)
        << "Expected at least " << kMinTicks
        << " live ticks within the 5s window; received " << received.size()
        << ". Check network connectivity to Binance if this fails.";

    for (const auto& tick : received) {
        EXPECT_FALSE(tick.symbol.empty());
        EXPECT_TRUE(is_known_symbol(tick.symbol))
            << "Unexpected symbol: " << tick.symbol;
        EXPECT_GT(tick.price, 0.0);
        EXPECT_GT(tick.volume, 0.0);
        EXPECT_NE(tick.timestamp, 0u);
    }
}

TEST_F(BinanceStreamerLiveTest, ReceivesLiveTicksViaCallback) {
    BinanceStreamerConfig config;
    config.market = BinanceMarket::Spot;
    config.environment = QuantXCore::config::Environment::Production;
    config.subscriptions = {
        {"BTCUSDT", BinanceStreamKind::AggTrade},
        {"ETHUSDT", BinanceStreamKind::BookTicker},
    };
    config.initial_backoff = 500ms;
    config.max_backoff = 5s;
    config.read_timeout = 20s;

    BinanceStreamer streamer(config);

    std::mutex mtx;
    std::vector<MarketTick> received;

    streamer.set_tick_callback([&](const MarketTick& tick) {
        std::lock_guard<std::mutex> lock(mtx);
        received.push_back(tick);
        std::cout << "[callback tick] symbol=" << tick.symbol
                  << " price=" << tick.price
                  << " volume=" << tick.volume << '\n';
    });

    streamer.start();

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (received.size() >= 5) {
                break;
            }
        }
        std::this_thread::sleep_for(50ms);
    }

    streamer.stop();

    std::vector<MarketTick> snapshot;
    {
        std::lock_guard<std::mutex> lock(mtx);
        snapshot = received;
    }

    ASSERT_GE(snapshot.size(), 3u)
        << "Expected at least 3 live ticks via callback within 5s.";

    for (const auto& tick : snapshot) {
        EXPECT_FALSE(tick.symbol.empty());
        EXPECT_TRUE(is_known_symbol(tick.symbol));
        EXPECT_GT(tick.price, 0.0);
        EXPECT_GT(tick.volume, 0.0);
        EXPECT_NE(tick.timestamp, 0u);
    }
}

TEST_F(BinanceStreamerLiveTest, StopIsCleanAndIdempotent) {
    BinanceStreamerConfig config;
    config.market = BinanceMarket::Spot;
    config.environment = QuantXCore::config::Environment::Production;
    config.subscriptions = {{"BTCUSDT", BinanceStreamKind::AggTrade}};

    BinanceStreamer streamer(config);
    streamer.start();

    MarketTick tick;
    (void)streamer.queue().wait_pop(tick, 3s);

    streamer.stop();
    EXPECT_FALSE(streamer.is_running());

    streamer.stop();
    EXPECT_FALSE(streamer.is_running());
}

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = boost::beast::http;
namespace ssl = boost::asio::ssl;
namespace websocket = boost::beast::websocket;
using tcp = boost::asio::ip::tcp;

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const noexcept { ::EVP_PKEY_free(p); }
};
struct X509Deleter {
    void operator()(X509* x) const noexcept { ::X509_free(x); }
};
struct X509ExtDeleter {
    void operator()(X509_EXTENSION* ext) const noexcept { ::X509_EXTENSION_free(ext); }
};
struct BioDeleter {
    void operator()(BIO* b) const noexcept { ::BIO_free(b); }
};

using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using X509ExtPtr = std::unique_ptr<X509_EXTENSION, X509ExtDeleter>;
using BioPtr = std::unique_ptr<BIO, BioDeleter>;

struct TestCertKeyPair {
    X509Ptr cert;
    EvpPkeyPtr key;
};

EvpPkeyPtr make_test_ec_key() {
    EvpPkeyPtr key(::EVP_EC_gen("P-256"));
    if (!key) {
        throw std::runtime_error("EVP_EC_gen(P-256) failed");
    }
    return key;
}

void add_test_x509_ext(X509* issuer, X509* subject, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    ::X509V3_set_ctx(&ctx, issuer, subject, nullptr, nullptr, 0);
    X509ExtPtr ext(::X509V3_EXT_conf_nid(nullptr, &ctx, nid, value));
    if (!ext || ::X509_add_ext(subject, ext.get(), -1) != 1) {
        throw std::runtime_error("Failed to add X509 extension");
    }
}

TestCertKeyPair make_test_ca(const std::string& cn, long serial) {
    EvpPkeyPtr key = make_test_ec_key();
    X509Ptr cert(::X509_new());
    if (!cert ||
        ::X509_set_version(cert.get(), 2) != 1 ||
        ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), serial) != 1 ||
        ::X509_time_adj_ex(::X509_getm_notBefore(cert.get()), 0, -3600, nullptr) == nullptr ||
        ::X509_time_adj_ex(::X509_getm_notAfter(cert.get()), 0, 86400, nullptr) == nullptr ||
        ::X509_set_pubkey(cert.get(), key.get()) != 1) {
        throw std::runtime_error("Failed to initialize test CA certificate");
    }

    X509_NAME* name = ::X509_get_subject_name(cert.get());
    if (::X509_NAME_add_entry_by_txt(
            name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(cn.c_str()),
            static_cast<int>(cn.size()), -1, 0) != 1 ||
        ::X509_set_issuer_name(cert.get(), name) != 1) {
        throw std::runtime_error("Failed to set test CA subject/issuer");
    }

    add_test_x509_ext(cert.get(), cert.get(), NID_basic_constraints, "critical,CA:TRUE");
    add_test_x509_ext(cert.get(), cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign");
    add_test_x509_ext(cert.get(), cert.get(), NID_subject_key_identifier, "hash");

    if (::X509_sign(cert.get(), key.get(), ::EVP_sha256()) == 0) {
        throw std::runtime_error("X509_sign failed for test CA");
    }
    return TestCertKeyPair{std::move(cert), std::move(key)};
}

TestCertKeyPair make_test_leaf(const TestCertKeyPair& ca,
                               const std::string& cn,
                               const std::string& san,
                               long serial) {
    EvpPkeyPtr key = make_test_ec_key();
    X509Ptr cert(::X509_new());
    if (!cert ||
        ::X509_set_version(cert.get(), 2) != 1 ||
        ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), serial) != 1 ||
        ::X509_time_adj_ex(::X509_getm_notBefore(cert.get()), 0, -3600, nullptr) == nullptr ||
        ::X509_time_adj_ex(::X509_getm_notAfter(cert.get()), 0, 86400, nullptr) == nullptr ||
        ::X509_set_pubkey(cert.get(), key.get()) != 1) {
        throw std::runtime_error("Failed to initialize test leaf certificate");
    }

    X509_NAME* subject = ::X509_get_subject_name(cert.get());
    if (::X509_NAME_add_entry_by_txt(
            subject, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(cn.c_str()),
            static_cast<int>(cn.size()), -1, 0) != 1 ||
        ::X509_set_issuer_name(cert.get(), ::X509_get_subject_name(ca.cert.get())) != 1) {
        throw std::runtime_error("Failed to set test leaf subject/issuer");
    }

    add_test_x509_ext(ca.cert.get(), cert.get(), NID_basic_constraints, "critical,CA:FALSE");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_key_usage, "critical,digitalSignature");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_ext_key_usage, "serverAuth");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_subject_alt_name, san.c_str());

    if (::X509_sign(cert.get(), ca.key.get(), ::EVP_sha256()) == 0) {
        throw std::runtime_error("X509_sign failed for test leaf");
    }
    return TestCertKeyPair{std::move(cert), std::move(key)};
}

std::string cert_to_pem(X509* cert) {
    BioPtr bio(::BIO_new(::BIO_s_mem()));
    if (!bio || ::PEM_write_bio_X509(bio.get(), cert) != 1) {
        throw std::runtime_error("PEM_write_bio_X509 failed");
    }
    char* data = nullptr;
    const long len = ::BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(len));
}

std::string key_to_pem(EVP_PKEY* key) {
    BioPtr bio(::BIO_new(::BIO_s_mem()));
    if (!bio || ::PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        throw std::runtime_error("PEM_write_bio_PrivateKey failed");
    }
    char* data = nullptr;
    const long len = ::BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(len));
}

void write_text_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Failed to open temp file for writing: " + path.string());
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out) {
        throw std::runtime_error("Failed to write temp file: " + path.string());
    }
}

class LocalTlsWsServer {
public:
    LocalTlsWsServer(const TestCertKeyPair& leaf, std::string message_to_send)
        : ssl_ctx_(ssl::context::tls_server),
          acceptor_(ioc_, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)),
          message_to_send_(std::move(message_to_send)) {
        const std::string cert_pem = cert_to_pem(leaf.cert.get());
        const std::string key_pem = key_to_pem(leaf.key.get());
        ssl_ctx_.use_certificate_chain(asio::buffer(cert_pem));
        ssl_ctx_.use_private_key(asio::buffer(key_pem), ssl::context::pem);

        ::SSL_CTX_set_tlsext_servername_arg(ssl_ctx_.native_handle(), this);
        ::SSL_CTX_set_tlsext_servername_callback(ssl_ctx_.native_handle(), &LocalTlsWsServer::on_sni);

        port_ = acceptor_.local_endpoint().port();
        thread_ = std::thread([this] { run(); });
    }

    ~LocalTlsWsServer() { stop(); }

    LocalTlsWsServer(const LocalTlsWsServer&) = delete;
    LocalTlsWsServer& operator=(const LocalTlsWsServer&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    void stop() {
        if (stopped_.exchange(true)) {
            return;
        }
        asio::post(ioc_, [this] {
            boost::system::error_code ec;
            acceptor_.close(ec);
        });
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool wait_for_handshake_failure(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [this] { return handshake_failed_; });
    }

    [[nodiscard]] bool accepted_connection() const {
        std::lock_guard<std::mutex> lock(mu_);
        return accepted_connection_;
    }

    [[nodiscard]] bool ws_handshake_succeeded() const {
        std::lock_guard<std::mutex> lock(mu_);
        return ws_handshake_succeeded_;
    }

    [[nodiscard]] std::string observed_sni() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_sni_;
    }

    [[nodiscard]] std::string observed_host() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_host_;
    }

    [[nodiscard]] std::string observed_target() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_target_;
    }

private:
    static int on_sni(SSL* ssl, int* /*ad*/, void* arg) {
        auto* self = static_cast<LocalTlsWsServer*>(arg);
        const char* name = ::SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
        if (name != nullptr) {
            std::lock_guard<std::mutex> lock(self->mu_);
            self->observed_sni_ = name;
        }
        return SSL_TLSEXT_ERR_OK;
    }

    void run() {
        acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
            if (ec) {
                return;
            }
            handle_client(std::move(socket));
        });
        ioc_.run();
    }

    void handle_client(tcp::socket socket) {
        boost::system::error_code ec;

        {
            std::lock_guard<std::mutex> lock(mu_);
            accepted_connection_ = true;
        }

        websocket::stream<beast::ssl_stream<beast::tcp_stream>> ws(std::move(socket), ssl_ctx_);
        beast::get_lowest_layer(ws).expires_after(3s);

        ws.next_layer().handshake(ssl::stream_base::server, ec);
        if (ec) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                handshake_failed_ = true;
            }
            cv_.notify_all();
            return;
        }

        beast::flat_buffer req_buf;
        http::request<http::string_body> req;
        http::read(ws.next_layer(), req_buf, req, ec);
        if (ec) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                handshake_failed_ = true;
            }
            cv_.notify_all();
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            observed_host_ = std::string(req[http::field::host]);
            observed_target_ = std::string(req.target());
        }

        ws.accept(req, ec);
        if (ec) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                handshake_failed_ = true;
            }
            cv_.notify_all();
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            ws_handshake_succeeded_ = true;
        }
        cv_.notify_all();

        if (!message_to_send_.empty()) {
            ws.text(true);
            ws.write(asio::buffer(message_to_send_), ec);
        }

        // Wait for the client to initiate WebSocket close (or timeout).
        beast::flat_buffer close_buf;
        while (!ec) {
            ws.read(close_buf, ec);
            close_buf.clear();
        }
    }

    asio::io_context ioc_;
    ssl::context ssl_ctx_;
    tcp::acceptor acceptor_;
    std::uint16_t port_{0};
    std::string message_to_send_;
    std::atomic<bool> stopped_{false};
    std::thread thread_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool accepted_connection_{false};
    bool handshake_failed_{false};
    bool ws_handshake_succeeded_{false};
    std::string observed_sni_;
    std::string observed_host_;
    std::string observed_target_;
};

class BinanceStreamerTlsTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto unique_suffix =
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(std::random_device{}());
        temp_dir_ = std::filesystem::temp_directory_path() /
                    ("quantxcore_binance_streamer_tls_test_" + unique_suffix);
        std::filesystem::create_directories(temp_dir_);

        trusted_ca_ = make_test_ca("QuantXCore Streamer Test CA", 1);
        untrusted_ca_ = make_test_ca("QuantXCore Streamer Other CA", 2);

        trusted_ca_pem_path_ = temp_dir_ / "trusted_ca.pem";
        untrusted_ca_pem_path_ = temp_dir_ / "untrusted_ca.pem";
        write_text_file(trusted_ca_pem_path_, cert_to_pem(trusted_ca_.cert.get()));
        write_text_file(untrusted_ca_pem_path_, cert_to_pem(untrusted_ca_.cert.get()));
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    static std::string combined_agg_trade_frame() {
        const json frame = {
            {"stream", "btcusdt@aggTrade"},
            {"data", agg_trade_payload()},
        };
        return frame.dump();
    }

    static BinanceStreamerConfig make_test_config(BinanceMarket market,
                                                  QuantXCore::config::Environment environment) {
        BinanceStreamerConfig config;
        config.market = market;
        config.environment = environment;
        config.subscriptions = {{"BTCUSDT", BinanceStreamKind::AggTrade}};
        config.initial_backoff = 100ms;
        config.max_backoff = 200ms;
        config.read_timeout = 3s;
        config.queue_capacity = 16;
        return config;
    }

    std::filesystem::path temp_dir_;
    TestCertKeyPair trusted_ca_;
    TestCertKeyPair untrusted_ca_;
    std::filesystem::path trusted_ca_pem_path_;
    std::filesystem::path untrusted_ca_pem_path_;
};

} // namespace

TEST(BinanceStreamerEndpointConfigTest, DefaultConfigResolvesToSpotTestnet) {
    const BinanceStreamerConfig config{};
    EXPECT_EQ(config.market, QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(config.environment, QuantXCore::config::Environment::SpotTestnet);
    EXPECT_EQ(config.trading_config().market_type, QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(config.trading_config().environment, QuantXCore::config::Environment::SpotTestnet);

    const BinanceStreamer streamer(config);
    EXPECT_EQ(streamer.trading_config().market_type, QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(streamer.trading_config().environment, QuantXCore::config::Environment::SpotTestnet);
    EXPECT_EQ(streamer.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"stream.testnet.binance.vision", "9443"}));
}

TEST(BinanceStreamerEndpointConfigTest, AllFourValidConfigurationsResolveExpectedEndpointsAndDistinctHosts) {
    struct Case {
        QuantXCore::config::MarketType market;
        QuantXCore::config::Environment environment;
        QuantXCore::config::Endpoint expected;
    };

    const std::array<Case, 4> cases = {{
        {QuantXCore::config::MarketType::Spot,
         QuantXCore::config::Environment::SpotTestnet,
         {"stream.testnet.binance.vision", "9443"}},
        {QuantXCore::config::MarketType::Spot,
         QuantXCore::config::Environment::Production,
         {"stream.binance.com", "9443"}},
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::FuturesTestnet,
         {"demo-fstream.binance.com", "443"}},
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::Production,
         {"fstream.binance.com", "443"}},
    }};

    std::array<QuantXCore::config::Endpoint, 4> resolved{};
    for (std::size_t i = 0; i < cases.size(); ++i) {
        BinanceStreamerConfig config;
        config.market = cases[i].market;
        config.environment = cases[i].environment;

        const BinanceStreamer streamer(config);
        EXPECT_EQ(streamer.trading_config().market_type, cases[i].market);
        EXPECT_EQ(streamer.trading_config().environment, cases[i].environment);
        EXPECT_EQ(streamer.resolved_endpoint(), cases[i].expected);
        resolved[i] = streamer.resolved_endpoint();
    }

    for (std::size_t i = 0; i < resolved.size(); ++i) {
        for (std::size_t j = i + 1; j < resolved.size(); ++j) {
            EXPECT_NE(resolved[i].host, resolved[j].host)
                << "pair (" << i << ", " << j << ")";
        }
    }
}

TEST(BinanceStreamerEndpointConfigTest, RejectsIncompatibleAndInvalidConfigurations) {
    struct InvalidCase {
        QuantXCore::config::TradingConfig trading_config;
        std::string_view expected_diagnostic_substring;
    };

    const std::array<InvalidCase, 8> invalid_cases = {{
        {{QuantXCore::config::MarketType::Spot, QuantXCore::config::Environment::FuturesTestnet},
         "Incompatible"},
        {{QuantXCore::config::MarketType::UsdMFutures, QuantXCore::config::Environment::SpotTestnet},
         "Incompatible"},
        {{static_cast<QuantXCore::config::MarketType>(-1),
          QuantXCore::config::Environment::Production},
         "MarketType"},
        {{static_cast<QuantXCore::config::MarketType>(2),
          QuantXCore::config::Environment::SpotTestnet},
         "MarketType"},
        {{static_cast<QuantXCore::config::MarketType>(99),
          QuantXCore::config::Environment::FuturesTestnet},
         "MarketType"},
        {{QuantXCore::config::MarketType::Spot,
          static_cast<QuantXCore::config::Environment>(-1)},
         "Environment"},
        {{QuantXCore::config::MarketType::UsdMFutures,
          static_cast<QuantXCore::config::Environment>(99)},
         "Environment"},
        {{static_cast<QuantXCore::config::MarketType>(-1),
          static_cast<QuantXCore::config::Environment>(-1)},
         "MarketType"},
    }};

    for (const auto& entry : invalid_cases) {
        BinanceStreamerConfig config;
        config.market = entry.trading_config.market_type;
        config.environment = entry.trading_config.environment;
        try {
            (void)BinanceStreamer(config);
            FAIL() << "Expected std::invalid_argument for invalid BinanceStreamerConfig.";
        } catch (const std::invalid_argument& ex) {
            EXPECT_NE(std::string_view(ex.what()).find(entry.expected_diagnostic_substring),
                      std::string_view::npos)
                << "Unexpected diagnostic: " << ex.what();
        }
    }
}

TEST(BinanceStreamerEndpointConfigTest, DomainOracleMatchesEndpointRegistry) {
    const std::array<QuantXCore::config::MarketType, 5> markets = {
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::MarketType::UsdMFutures,
        static_cast<QuantXCore::config::MarketType>(-1),
        static_cast<QuantXCore::config::MarketType>(2),
        static_cast<QuantXCore::config::MarketType>(99),
    };
    const std::array<QuantXCore::config::Environment, 6> environments = {
        QuantXCore::config::Environment::SpotTestnet,
        QuantXCore::config::Environment::FuturesTestnet,
        QuantXCore::config::Environment::Production,
        static_cast<QuantXCore::config::Environment>(-1),
        static_cast<QuantXCore::config::Environment>(3),
        static_cast<QuantXCore::config::Environment>(99),
    };

    for (const auto market : markets) {
        for (const auto environment : environments) {
            SCOPED_TRACE(::testing::Message()
                         << "market=" << static_cast<int>(market)
                         << " environment=" << static_cast<int>(environment));

            BinanceStreamerConfig config;
            config.market = market;
            config.environment = environment;

            const auto expected =
                QuantXCore::config::try_resolve_binance_endpoints(config.trading_config());
            if (expected.has_value()) {
                const BinanceStreamer streamer(config);
                EXPECT_EQ(streamer.trading_config().market_type, market);
                EXPECT_EQ(streamer.trading_config().environment, environment);
                EXPECT_EQ(streamer.resolved_endpoint(), expected->market_data_ws);
            } else {
                EXPECT_THROW((void)BinanceStreamer(config), std::invalid_argument);
            }
        }
    }
}

TEST_F(BinanceStreamerTlsTest, SpotTestnetHandshakeSucceedsWithTrustedCaAndMatchingHostname) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "stream.testnet.binance.vision", "DNS:stream.testnet.binance.vision", 100);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::Spot, QuantXCore::config::Environment::SpotTestnet),
        std::move(override_opts));

    EXPECT_EQ(streamer->trading_config().market_type, QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(streamer->trading_config().environment, QuantXCore::config::Environment::SpotTestnet);
    EXPECT_EQ(streamer->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"stream.testnet.binance.vision", "9443"}));

    streamer->start();

    MarketTick tick;
    ASSERT_TRUE(streamer->queue().wait_pop(tick, 3s));
    EXPECT_EQ(tick.symbol, "BTCUSDT");
    EXPECT_DOUBLE_EQ(tick.price, 43123.45);
    EXPECT_DOUBLE_EQ(tick.volume, 0.125);
    EXPECT_EQ(tick.trade_id, 7001u);

    MarketEvent event;
    ASSERT_TRUE(streamer->event_queue().try_pop(event));
    ASSERT_TRUE(std::holds_alternative<TradeEvent>(event));
    EXPECT_EQ(std::get<TradeEvent>(event).symbol, "BTCUSDT");

    streamer->stop();
    server.stop();

    EXPECT_FALSE(streamer->is_running());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_TRUE(server.ws_handshake_succeeded());
    EXPECT_EQ(server.observed_sni(), "stream.testnet.binance.vision");
    EXPECT_EQ(server.observed_host(), "stream.testnet.binance.vision");
    EXPECT_EQ(server.observed_target(), "/stream?streams=btcusdt@aggTrade");
}

TEST_F(BinanceStreamerTlsTest, SpotHandshakeSucceedsWithTrustedCaAndMatchingHostname) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "stream.binance.com", "DNS:stream.binance.com", 101);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::Spot, QuantXCore::config::Environment::Production),
        std::move(override_opts));

    EXPECT_EQ(streamer->trading_config().market_type, QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(streamer->trading_config().environment, QuantXCore::config::Environment::Production);
    EXPECT_EQ(streamer->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"stream.binance.com", "9443"}));

    streamer->start();

    MarketTick tick;
    ASSERT_TRUE(streamer->queue().wait_pop(tick, 3s));
    EXPECT_EQ(tick.symbol, "BTCUSDT");
    EXPECT_DOUBLE_EQ(tick.price, 43123.45);
    EXPECT_DOUBLE_EQ(tick.volume, 0.125);
    EXPECT_EQ(tick.trade_id, 7001u);

    MarketEvent event;
    ASSERT_TRUE(streamer->event_queue().try_pop(event));
    ASSERT_TRUE(std::holds_alternative<TradeEvent>(event));
    EXPECT_EQ(std::get<TradeEvent>(event).symbol, "BTCUSDT");

    streamer->stop();
    server.stop();

    EXPECT_FALSE(streamer->is_running());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_TRUE(server.ws_handshake_succeeded());
    EXPECT_EQ(server.observed_sni(), "stream.binance.com");
    EXPECT_EQ(server.observed_host(), "stream.binance.com");
    EXPECT_EQ(server.observed_target(), "/stream?streams=btcusdt@aggTrade");
}

TEST_F(BinanceStreamerTlsTest, FuturesTestnetHandshakeSucceedsWithTrustedCaAndMatchingHostname) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "demo-fstream.binance.com", "DNS:demo-fstream.binance.com", 107);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::UsdMFutures,
                         QuantXCore::config::Environment::FuturesTestnet),
        std::move(override_opts));

    EXPECT_EQ(streamer->trading_config().market_type, QuantXCore::config::MarketType::UsdMFutures);
    EXPECT_EQ(streamer->trading_config().environment,
              QuantXCore::config::Environment::FuturesTestnet);
    EXPECT_EQ(streamer->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"demo-fstream.binance.com", "443"}));

    streamer->start();

    MarketTick tick;
    ASSERT_TRUE(streamer->queue().wait_pop(tick, 3s));
    EXPECT_EQ(tick.symbol, "BTCUSDT");
    EXPECT_EQ(tick.trade_id, 7001u);

    streamer->stop();
    server.stop();

    EXPECT_FALSE(streamer->is_running());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_TRUE(server.ws_handshake_succeeded());
    EXPECT_EQ(server.observed_sni(), "demo-fstream.binance.com");
    EXPECT_EQ(server.observed_host(), "demo-fstream.binance.com");
    EXPECT_EQ(server.observed_target(), "/stream?streams=btcusdt@aggTrade");
}

TEST_F(BinanceStreamerTlsTest, FuturesHandshakeSucceedsWithTrustedCaAndMatchingHostname) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fstream.binance.com", "DNS:fstream.binance.com", 102);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::UsdMFutures, QuantXCore::config::Environment::Production),
        std::move(override_opts));

    EXPECT_EQ(streamer->trading_config().market_type, QuantXCore::config::MarketType::UsdMFutures);
    EXPECT_EQ(streamer->trading_config().environment, QuantXCore::config::Environment::Production);
    EXPECT_EQ(streamer->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"fstream.binance.com", "443"}));

    streamer->start();

    MarketTick tick;
    ASSERT_TRUE(streamer->queue().wait_pop(tick, 3s));
    EXPECT_EQ(tick.symbol, "BTCUSDT");
    EXPECT_EQ(tick.trade_id, 7001u);

    streamer->stop();
    server.stop();

    EXPECT_FALSE(streamer->is_running());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_TRUE(server.ws_handshake_succeeded());
    EXPECT_EQ(server.observed_sni(), "fstream.binance.com");
    EXPECT_EQ(server.observed_host(), "fstream.binance.com");
    EXPECT_EQ(server.observed_target(), "/stream?streams=btcusdt@aggTrade");
}

TEST_F(BinanceStreamerTlsTest, InvalidConfigurationThrowsBeforeOpeningConnection) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "stream.testnet.binance.vision", "DNS:stream.testnet.binance.vision", 108);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    // Nonexistent CA bundle would fail TLS context initialization with boost::system::system_error
    // if TLS setup ran before configuration validation.
    const std::filesystem::path nonexistent_ca_path = temp_dir_ / "nonexistent_ca.pem";

    struct InvalidCase {
        BinanceMarket market;
        QuantXCore::config::Environment environment;
        std::string_view expected_diagnostic_substring;
    };

    const std::array<InvalidCase, 7> invalid_cases = {{
        {BinanceMarket::Spot, QuantXCore::config::Environment::FuturesTestnet, "Incompatible"},
        {BinanceMarket::UsdMFutures, QuantXCore::config::Environment::SpotTestnet, "Incompatible"},
        {static_cast<BinanceMarket>(-1), QuantXCore::config::Environment::Production, "MarketType"},
        {static_cast<BinanceMarket>(99), QuantXCore::config::Environment::SpotTestnet, "MarketType"},
        {BinanceMarket::Spot, static_cast<QuantXCore::config::Environment>(-1), "Environment"},
        {BinanceMarket::UsdMFutures, static_cast<QuantXCore::config::Environment>(99), "Environment"},
        {static_cast<BinanceMarket>(-1), static_cast<QuantXCore::config::Environment>(-1), "MarketType"},
    }};

    for (const auto& entry : invalid_cases) {
        QuantXCore::data::detail::StreamerConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = nonexistent_ca_path;
        override_opts.use_system_ca = false;

        try {
            (void)QuantXCore::data::detail::make_binance_streamer_for_test(
                make_test_config(entry.market, entry.environment), std::move(override_opts));
            FAIL() << "Expected std::invalid_argument before TLS initialization.";
        } catch (const std::invalid_argument& ex) {
            EXPECT_NE(std::string_view(ex.what()).find(entry.expected_diagnostic_substring),
                      std::string_view::npos)
                << "Unexpected diagnostic: " << ex.what();
        }
    }

    server.stop();
    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.ws_handshake_succeeded());
}

TEST_F(BinanceStreamerTlsTest, RejectsProductionCertificateWhenConfiguredForSpotTestnet) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "stream.binance.com", "DNS:stream.binance.com", 109);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::Spot, QuantXCore::config::Environment::SpotTestnet),
        std::move(override_opts));

    streamer->start();

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    EXPECT_FALSE(server.ws_handshake_succeeded());
    EXPECT_EQ(server.observed_sni(), "stream.testnet.binance.vision");
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_EQ(streamer->queue().size(), 0u);
    EXPECT_EQ(streamer->event_queue().size(), 0u);

    streamer->stop();
    server.stop();
    EXPECT_FALSE(streamer->is_running());
}

TEST_F(BinanceStreamerTlsTest, RejectsProductionCertificateWhenConfiguredForFuturesTestnet) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fstream.binance.com", "DNS:fstream.binance.com", 110);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::UsdMFutures,
                         QuantXCore::config::Environment::FuturesTestnet),
        std::move(override_opts));

    streamer->start();

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    EXPECT_FALSE(server.ws_handshake_succeeded());
    EXPECT_EQ(server.observed_sni(), "demo-fstream.binance.com");
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_EQ(streamer->queue().size(), 0u);
    EXPECT_EQ(streamer->event_queue().size(), 0u);

    streamer->stop();
    server.stop();
    EXPECT_FALSE(streamer->is_running());
}

TEST_F(BinanceStreamerTlsTest, RejectsUntrustedCertificateWithSystemCaOnly) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "stream.binance.com", "DNS:stream.binance.com", 103);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = std::nullopt;
    override_opts.use_system_ca = true;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::Spot, QuantXCore::config::Environment::Production),
        std::move(override_opts));

    streamer->start();

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    EXPECT_FALSE(server.ws_handshake_succeeded());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_EQ(streamer->queue().size(), 0u);
    EXPECT_EQ(streamer->event_queue().size(), 0u);

    streamer->stop();
    server.stop();
    EXPECT_FALSE(streamer->is_running());
}

TEST_F(BinanceStreamerTlsTest, RejectsCertificateSignedByWrongCa) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "stream.binance.com", "DNS:stream.binance.com", 104);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = untrusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::Spot, QuantXCore::config::Environment::Production),
        std::move(override_opts));

    streamer->start();

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    EXPECT_FALSE(server.ws_handshake_succeeded());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_EQ(streamer->queue().size(), 0u);
    EXPECT_EQ(streamer->event_queue().size(), 0u);

    streamer->stop();
    server.stop();
    EXPECT_FALSE(streamer->is_running());
}

TEST_F(BinanceStreamerTlsTest, RejectsCertificateWithMismatchedHostname) {
    // Certificate is signed by the trusted CA, but for fstream.binance.com instead of stream.binance.com.
    const auto leaf = make_test_leaf(
        trusted_ca_, "fstream.binance.com", "DNS:fstream.binance.com", 105);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::Spot, QuantXCore::config::Environment::Production),
        std::move(override_opts));

    streamer->start();

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    EXPECT_FALSE(server.ws_handshake_succeeded());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_EQ(streamer->queue().size(), 0u);
    EXPECT_EQ(streamer->event_queue().size(), 0u);

    streamer->stop();
    server.stop();
    EXPECT_FALSE(streamer->is_running());
}

TEST_F(BinanceStreamerTlsTest, FailsClosedWhenTlsHostnameIsInvalid) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "stream.binance.com", "DNS:stream.binance.com", 106);
    LocalTlsWsServer server(leaf, combined_agg_trade_frame());

    QuantXCore::data::detail::StreamerConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.tls_server_host = "";
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto streamer = QuantXCore::data::detail::make_binance_streamer_for_test(
        make_test_config(BinanceMarket::Spot, QuantXCore::config::Environment::Production),
        std::move(override_opts));

    streamer->start();
    std::this_thread::sleep_for(150ms);
    streamer->stop();
    server.stop();

    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.ws_handshake_succeeded());
    EXPECT_FALSE(streamer->is_connected());
    EXPECT_FALSE(streamer->is_running());
}
