// tests/unit/binance_streamer_test.cpp

#include <cstdlib>
#include <chrono>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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
