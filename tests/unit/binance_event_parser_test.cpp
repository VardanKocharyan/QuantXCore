#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>

#include <nlohmann/json.hpp>

#include "QuantXCore/data/BinanceEventParser.hpp"

using nlohmann::json;
using namespace QuantXCore::data;

namespace {

constexpr std::int64_t kReceivedTime = 1'700'000'000'500;

json spot_trade() {
    return {{"e", "aggTrade"}, {"E", 1'700'000'000'100LL}, {"s", "BTCUSDT"},
            {"a", 1234}, {"p", "50123.45"}, {"q", "0.125"}, {"f", 1200},
            {"l", 1203}, {"T", 1'700'000'000'099LL}, {"m", true}, {"M", true}};
}

json spot_book_ticker() {
    return {{"u", 789}, {"s", "BTCUSDT"}, {"b", "50000.10"}, {"B", "1.25"},
            {"a", "50000.20"}, {"A", "0.75"}};
}

json spot_depth() {
    return {{"e", "depthUpdate"}, {"E", 1'700'000'000'200LL}, {"s", "BTCUSDT"},
            {"U", 100}, {"u", 105},
            {"b", json::array({json::array({"50000.0", "1.5"}),
                                json::array({"49999.5", "0"})})},
            {"a", json::array({json::array({"50001.0", "2.0"})})}};
}

} // namespace

TEST(BinanceEventParserTest, ParsesSpotAggTradeAndMapsEveryTradeField) {
    const auto parsed = parse_binance_agg_trade(spot_trade(), kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->symbol, "BTCUSDT");
    EXPECT_EQ(parsed->event_time_ms, 1'700'000'000'100LL);
    EXPECT_EQ(parsed->trade_time_ms, 1'700'000'000'099LL);
    EXPECT_EQ(parsed->received_time_ms, kReceivedTime);
    EXPECT_EQ(parsed->aggregate_trade_id, 1234u);
    EXPECT_EQ(parsed->first_trade_id, 1200u);
    EXPECT_EQ(parsed->last_trade_id, 1203u);
    EXPECT_DOUBLE_EQ(parsed->price, 50123.45);
    EXPECT_DOUBLE_EQ(parsed->quantity, 0.125);
    EXPECT_TRUE(parsed->is_buyer_maker);
    EXPECT_NE(parsed->event_time_ms, parsed->trade_time_ms);
}

TEST(BinanceEventParserTest, ParsesFuturesAggTradeAndIgnoresSupplementaryFields) {
    auto payload = spot_trade();
    payload["m"] = false;
    payload["nq"] = "0.10";
    payload["st"] = 1;
    payload["extra"] = "ignored";
    const auto parsed = parse_binance_agg_trade(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_FALSE(parsed->is_buyer_maker);
    EXPECT_EQ(parsed->received_time_ms, kReceivedTime);
}

TEST(BinanceEventParserTest, RejectsAggTradeWithReversedTradeIdRange) {
    auto payload = spot_trade();
    payload["f"] = 1204;
    payload["l"] = 1203;
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
}

TEST(BinanceEventParserTest, AcceptsUint64MaximumAsAggregateTradeId) {
    auto payload = spot_trade();
    payload["a"] = std::numeric_limits<std::uint64_t>::max();
    const auto parsed = parse_binance_agg_trade(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->aggregate_trade_id, std::numeric_limits<std::uint64_t>::max());
}

TEST(BinanceEventParserTest, RejectsMissingAggTradeFieldsAndWrongEventType) {
    const char* required[] = {"e", "E", "s", "a", "p", "q", "f", "l", "T", "m"};
    for (const char* field : required) {
        auto payload = spot_trade();
        payload.erase(field);
        EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime)) << field;
    }
    auto payload = spot_trade();
    payload["e"] = "trade";
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
}

TEST(BinanceEventParserTest, RejectsInvalidAggTradeTypesIdsTimesAndDecimals) {
    auto payload = spot_trade();
    payload["s"] = 123;
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
    payload = spot_trade();
    payload["m"] = "true";
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));

    for (const auto& invalid : {json(-1), json(1.5), json("1")}) {
        payload = spot_trade();
        payload["a"] = invalid;
        EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
    }
    payload = spot_trade();
    payload["a"] = json::parse("18446744073709551616");
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
    payload = spot_trade();
    payload["E"] = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
    payload = spot_trade();
    payload["T"] = -1;
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));

    for (const std::string value : {"", "1.2x", "-1", "nan", "inf", "1e9999"}) {
        payload = spot_trade();
        payload["p"] = value;
        EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime)) << value;
    }
    payload = spot_trade();
    payload["q"] = "0";
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
    EXPECT_FALSE(parse_binance_agg_trade(spot_trade(), -1));
}

TEST(BinanceEventParserTest, ParsesSpotBookTickerWithoutEventTypeOrTimestamp) {
    const auto parsed = parse_binance_book_ticker(spot_book_ticker(), kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->symbol, "BTCUSDT");
    EXPECT_EQ(parsed->update_id, 789u);
    EXPECT_DOUBLE_EQ(parsed->bid_price, 50000.10);
    EXPECT_DOUBLE_EQ(parsed->bid_quantity, 1.25);
    EXPECT_DOUBLE_EQ(parsed->ask_price, 50000.20);
    EXPECT_DOUBLE_EQ(parsed->ask_quantity, 0.75);
    EXPECT_EQ(parsed->received_time_ms, kReceivedTime);
    EXPECT_FALSE(parsed->event_time_ms);
}

TEST(BinanceEventParserTest, ParsesFuturesBookTickerAndIgnoresTransactionTime) {
    auto payload = spot_book_ticker();
    payload["e"] = "bookTicker";
    payload["E"] = 1'700'000'000'300LL;
    payload["T"] = 1'700'000'000'299LL;
    payload["ps"] = "BTCUSDT";
    payload["st"] = 1;
    const auto parsed = parse_binance_book_ticker(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->event_time_ms, 1'700'000'000'300LL);
    EXPECT_EQ(parsed->received_time_ms, kReceivedTime);
}

TEST(BinanceEventParserTest, BookTickerEventTypeAndTimestampAreIndependentlyOptional) {
    auto payload = spot_book_ticker();
    payload["e"] = "bookTicker";
    auto parsed = parse_binance_book_ticker(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_FALSE(parsed->event_time_ms);

    payload = spot_book_ticker();
    payload["E"] = 123;
    parsed = parse_binance_book_ticker(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->event_time_ms, 123);
}

TEST(BinanceEventParserTest, RejectsMissingOrInvalidBookTickerFields) {
    const char* required[] = {"u", "s", "b", "B", "a", "A"};
    for (const char* field : required) {
        auto payload = spot_book_ticker();
        payload.erase(field);
        EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime)) << field;
    }
    auto payload = spot_book_ticker();
    payload["e"] = "aggTrade";
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["e"] = 1;
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["E"] = "123";
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["u"] = -1;
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["B"] = "-0.1";
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["b"] = "50000garbage";
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    EXPECT_FALSE(parse_binance_book_ticker(spot_book_ticker(), -1));
}

TEST(BinanceEventParserTest, ParsesSpotDepthWithoutPuAndPreservesAllLevels) {
    const auto parsed = parse_binance_depth_update(spot_depth(), kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->event_type, "depthUpdate");
    EXPECT_EQ(parsed->symbol, "BTCUSDT");
    EXPECT_EQ(parsed->event_time_ms, 1'700'000'000'200LL);
    EXPECT_EQ(parsed->received_time_ms, kReceivedTime);
    EXPECT_EQ(parsed->first_update_id, 100u);
    EXPECT_EQ(parsed->final_update_id, 105u);
    EXPECT_FALSE(parsed->pu_update_id);
    ASSERT_EQ(parsed->bids.size(), 2u);
    ASSERT_EQ(parsed->asks.size(), 1u);
    EXPECT_DOUBLE_EQ(parsed->bids[0].price, 50000.0);
    EXPECT_DOUBLE_EQ(parsed->bids[0].quantity, 1.5);
    EXPECT_DOUBLE_EQ(parsed->bids[1].quantity, 0.0);
    EXPECT_DOUBLE_EQ(parsed->asks[0].price, 50001.0);
}

TEST(BinanceEventParserTest, ParsesFuturesDepthWithPuAndSupplementaryFields) {
    auto payload = spot_depth();
    payload["pu"] = 99;
    payload["T"] = 1'700'000'000'199LL;
    payload["ps"] = "BTCUSDT";
    payload["st"] = 1;
    const auto parsed = parse_binance_depth_update(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->pu_update_id, 99u);
    EXPECT_EQ(parsed->first_update_id, 100u);
    EXPECT_EQ(parsed->final_update_id, 105u);
}

TEST(BinanceEventParserTest, RejectsDepthWithReversedUpdateIdRange) {
    auto payload = spot_depth();
    payload["U"] = 106;
    payload["u"] = 105;
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
}

TEST(BinanceEventParserTest, AcceptsEmptyDepthSidesAndBothSidesEmpty) {
    auto payload = spot_depth();
    payload["b"] = json::array();
    auto parsed = parse_binance_depth_update(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->bids.empty());
    EXPECT_FALSE(parsed->asks.empty());

    payload["a"] = json::array();
    parsed = parse_binance_depth_update(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->bids.empty());
    EXPECT_TRUE(parsed->asks.empty());
}

TEST(BinanceEventParserTest, RejectsMissingDepthFieldsAndIncorrectEventType) {
    const char* required[] = {"e", "E", "s", "U", "u", "b", "a"};
    for (const char* field : required) {
        auto payload = spot_depth();
        payload.erase(field);
        EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime)) << field;
    }
    auto payload = spot_depth();
    payload["e"] = "aggTrade";
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    EXPECT_FALSE(parse_binance_depth_update(spot_depth(), -1));
}

TEST(BinanceEventParserTest, RejectsMalformedDepthLevelsAndInvalidNumericFields) {
    auto payload = spot_depth();
    payload["b"] = json::array({json::array({"50000.0"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["a"] = json::array({json::array({"50001.0", "1", "extra"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["b"] = json::array({json::array({50000.0, "1"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["b"] = json::array({json::array({"-1", "1"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["a"] = json::array({json::array({"50001", "-1"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["pu"] = "99";
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["U"] = 1.5;
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["u"] = json::parse("18446744073709551616");
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["E"] = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
}
