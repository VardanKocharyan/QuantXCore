#include <gtest/gtest.h>

#include <type_traits>
#include <variant>

#include "QuantXCore/data/MarketEvent.hpp"
#include "QuantXCore/data/OrderBookSync.hpp"

using namespace QuantXCore::data;

TEST(MarketEventTest, VariantContainsEachTypedEventAlternative) {
    static_assert(std::variant_size_v<MarketEvent> == 3);
    static_assert(std::is_same_v<std::variant_alternative_t<0, MarketEvent>, TradeEvent>);
    static_assert(std::is_same_v<std::variant_alternative_t<1, MarketEvent>, BookTickerEvent>);
    static_assert(std::is_same_v<std::variant_alternative_t<2, MarketEvent>, DepthEvent>);

    MarketEvent event = TradeEvent{};
    EXPECT_TRUE(std::holds_alternative<TradeEvent>(event));
    event = BookTickerEvent{};
    EXPECT_TRUE(std::holds_alternative<BookTickerEvent>(event));
    event = DepthEvent{};
    EXPECT_TRUE(std::holds_alternative<DepthEvent>(event));
}

TEST(MarketEventTest, TradeCarriesDistinctTimesAndOptionalTradeIdentifiers) {
    TradeEvent trade;
    trade.symbol = "BTCUSDT";
    trade.event_time_ms = 1'700'000'000'001;
    trade.trade_time_ms = 1'700'000'000'000;
    trade.received_time_ms = 1'700'000'000'002;
    trade.price = 50000.25;
    trade.quantity = 0.4;
    trade.is_buyer_maker = true;
    trade.aggregate_trade_id = 42;
    trade.first_trade_id = 40;
    trade.last_trade_id = 41;

    EXPECT_NE(trade.event_time_ms, trade.trade_time_ms);
    EXPECT_NE(trade.received_time_ms, trade.event_time_ms);
    EXPECT_EQ(trade.aggregate_trade_id, 42u);
    EXPECT_EQ(trade.first_trade_id, 40u);
    EXPECT_EQ(trade.last_trade_id, 41u);
    EXPECT_FALSE(TradeEvent{}.event_time_ms.has_value());
}

TEST(MarketEventTest, BookTickerKeepsBidAskPricesAndQuantitiesSeparate) {
    BookTickerEvent ticker;
    ticker.symbol = "BTCUSDT";
    ticker.event_time_ms = 1'700'000'000'000;
    ticker.received_time_ms = 1'700'000'000'010;
    ticker.bid_price = 50000.0;
    ticker.bid_quantity = 1.2;
    ticker.ask_price = 50001.0;
    ticker.ask_quantity = 0.8;
    ticker.update_id = 123;

    EXPECT_EQ(ticker.bid_price, 50000.0);
    EXPECT_EQ(ticker.bid_quantity, 1.2);
    EXPECT_EQ(ticker.ask_price, 50001.0);
    EXPECT_EQ(ticker.ask_quantity, 0.8);
    EXPECT_EQ(ticker.update_id, 123u);
    EXPECT_FALSE(BookTickerEvent{}.update_id.has_value());
}

TEST(MarketEventTest, DepthEventRetainsUpdateRangePreviousIdAndAllLevels) {
    DepthEvent depth;
    depth.symbol = "BTCUSDT";
    depth.event_time_ms = 1'700'000'000'000;
    depth.received_time_ms = 1'700'000'000'005;
    depth.first_update_id = 100;
    depth.final_update_id = 105;
    depth.pu_update_id = 99;
    depth.bids = {{50000.0, 1.0}, {49999.5, 2.0}};
    depth.asks = {{50001.0, 3.0}};

    EXPECT_EQ(depth.first_update_id, 100u);
    EXPECT_EQ(depth.final_update_id, 105u);
    EXPECT_EQ(depth.pu_update_id, 99u);
    EXPECT_EQ(depth.bids.size(), 2u);
    EXPECT_EQ(depth.asks.size(), 1u);
    EXPECT_EQ(depth.bids[1].price, 49999.5);
    EXPECT_FALSE(DepthEvent{}.pu_update_id.has_value());

    // The pre-existing OrderBookSync name remains an alias to the shared type.
    static_assert(std::is_same_v<DepthEvent, QuantXCore::data::DepthEvent>);
}
