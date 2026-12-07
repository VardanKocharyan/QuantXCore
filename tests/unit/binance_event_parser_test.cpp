#include <gtest/gtest.h>

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "QuantXCore/data/BinanceEventParser.hpp"

using nlohmann::json;
using namespace QuantXCore::data;

namespace {

constexpr std::int64_t kMinEpochMs = 1'000'000'000'000LL;
constexpr std::int64_t kMaxEpochMs = 4'102'444'800'000LL;
constexpr std::int64_t kReceivedTime = 1'700'000'000'500LL;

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

std::string format_double_exact(double value) {
    std::array<char, 64> buf{};
    const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value,
                                         std::chars_format::general);
    EXPECT_EQ(ec, std::errc{});
    return std::string(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
}

bool is_printable_non_ws_ascii(std::string_view s) {
    if (s.empty()) return false;
    for (const char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc <= 0x20U || uc >= 0x7FU) return false;
    }
    return true;
}

void expect_valid_trade_invariants(const TradeEvent& ev) {
    EXPECT_TRUE(is_printable_non_ws_ascii(ev.symbol));
    ASSERT_TRUE(ev.event_time_ms.has_value());
    ASSERT_TRUE(ev.trade_time_ms.has_value());
    ASSERT_TRUE(ev.received_time_ms.has_value());
    EXPECT_GE(*ev.event_time_ms, kMinEpochMs);
    EXPECT_LE(*ev.event_time_ms, kMaxEpochMs);
    EXPECT_GE(*ev.trade_time_ms, kMinEpochMs);
    EXPECT_LE(*ev.trade_time_ms, kMaxEpochMs);
    EXPECT_GE(*ev.received_time_ms, kMinEpochMs);
    EXPECT_LE(*ev.received_time_ms, kMaxEpochMs);
    EXPECT_TRUE(std::isfinite(ev.price));
    EXPECT_FALSE(std::signbit(ev.price));
    EXPECT_GT(ev.price, 0.0);
    EXPECT_TRUE(std::isfinite(ev.quantity));
    EXPECT_FALSE(std::signbit(ev.quantity));
    EXPECT_GT(ev.quantity, 0.0);
    ASSERT_TRUE(ev.aggregate_trade_id.has_value());
    ASSERT_TRUE(ev.first_trade_id.has_value());
    ASSERT_TRUE(ev.last_trade_id.has_value());
    EXPECT_LE(*ev.first_trade_id, *ev.last_trade_id);
}

void expect_valid_book_ticker_invariants(const BookTickerEvent& ev) {
    EXPECT_TRUE(is_printable_non_ws_ascii(ev.symbol));
    ASSERT_TRUE(ev.received_time_ms.has_value());
    EXPECT_GE(*ev.received_time_ms, kMinEpochMs);
    EXPECT_LE(*ev.received_time_ms, kMaxEpochMs);
    if (ev.event_time_ms.has_value()) {
        EXPECT_GE(*ev.event_time_ms, kMinEpochMs);
        EXPECT_LE(*ev.event_time_ms, kMaxEpochMs);
    }
    EXPECT_TRUE(std::isfinite(ev.bid_price));
    EXPECT_FALSE(std::signbit(ev.bid_price));
    EXPECT_GT(ev.bid_price, 0.0);
    EXPECT_TRUE(std::isfinite(ev.ask_price));
    EXPECT_FALSE(std::signbit(ev.ask_price));
    EXPECT_GT(ev.ask_price, 0.0);
    EXPECT_LE(ev.bid_price, ev.ask_price);
    EXPECT_TRUE(std::isfinite(ev.bid_quantity));
    EXPECT_FALSE(std::signbit(ev.bid_quantity));
    EXPECT_GE(ev.bid_quantity, 0.0);
    EXPECT_TRUE(std::isfinite(ev.ask_quantity));
    EXPECT_FALSE(std::signbit(ev.ask_quantity));
    EXPECT_GE(ev.ask_quantity, 0.0);
    EXPECT_TRUE(ev.update_id.has_value());
}

void expect_valid_depth_invariants(const DepthEvent& ev) {
    EXPECT_EQ(ev.event_type, "depthUpdate");
    EXPECT_TRUE(is_printable_non_ws_ascii(ev.symbol));
    ASSERT_TRUE(ev.event_time_ms.has_value());
    ASSERT_TRUE(ev.received_time_ms.has_value());
    EXPECT_GE(*ev.event_time_ms, kMinEpochMs);
    EXPECT_LE(*ev.event_time_ms, kMaxEpochMs);
    EXPECT_GE(*ev.received_time_ms, kMinEpochMs);
    EXPECT_LE(*ev.received_time_ms, kMaxEpochMs);
    EXPECT_LE(ev.first_update_id, ev.final_update_id);
    for (const auto& lvl : ev.bids) {
        EXPECT_TRUE(std::isfinite(lvl.price));
        EXPECT_FALSE(std::signbit(lvl.price));
        EXPECT_GT(lvl.price, 0.0);
        EXPECT_TRUE(std::isfinite(lvl.quantity));
        EXPECT_FALSE(std::signbit(lvl.quantity));
        EXPECT_GE(lvl.quantity, 0.0);
    }
    for (const auto& lvl : ev.asks) {
        EXPECT_TRUE(std::isfinite(lvl.price));
        EXPECT_FALSE(std::signbit(lvl.price));
        EXPECT_GT(lvl.price, 0.0);
        EXPECT_TRUE(std::isfinite(lvl.quantity));
        EXPECT_FALSE(std::signbit(lvl.quantity));
        EXPECT_GE(lvl.quantity, 0.0);
    }
}

void expect_trade_eq(const TradeEvent& a, const TradeEvent& b) {
    EXPECT_EQ(a.symbol, b.symbol);
    EXPECT_EQ(a.event_time_ms, b.event_time_ms);
    EXPECT_EQ(a.trade_time_ms, b.trade_time_ms);
    EXPECT_EQ(a.received_time_ms, b.received_time_ms);
    EXPECT_DOUBLE_EQ(a.price, b.price);
    EXPECT_EQ(std::signbit(a.price), std::signbit(b.price));
    EXPECT_DOUBLE_EQ(a.quantity, b.quantity);
    EXPECT_EQ(std::signbit(a.quantity), std::signbit(b.quantity));
    EXPECT_EQ(a.is_buyer_maker, b.is_buyer_maker);
    EXPECT_EQ(a.aggregate_trade_id, b.aggregate_trade_id);
    EXPECT_EQ(a.first_trade_id, b.first_trade_id);
    EXPECT_EQ(a.last_trade_id, b.last_trade_id);
}

void expect_book_ticker_eq(const BookTickerEvent& a, const BookTickerEvent& b) {
    EXPECT_EQ(a.symbol, b.symbol);
    EXPECT_EQ(a.event_time_ms, b.event_time_ms);
    EXPECT_EQ(a.received_time_ms, b.received_time_ms);
    EXPECT_DOUBLE_EQ(a.bid_price, b.bid_price);
    EXPECT_EQ(std::signbit(a.bid_price), std::signbit(b.bid_price));
    EXPECT_DOUBLE_EQ(a.bid_quantity, b.bid_quantity);
    EXPECT_EQ(std::signbit(a.bid_quantity), std::signbit(b.bid_quantity));
    EXPECT_DOUBLE_EQ(a.ask_price, b.ask_price);
    EXPECT_EQ(std::signbit(a.ask_price), std::signbit(b.ask_price));
    EXPECT_DOUBLE_EQ(a.ask_quantity, b.ask_quantity);
    EXPECT_EQ(std::signbit(a.ask_quantity), std::signbit(b.ask_quantity));
    EXPECT_EQ(a.update_id, b.update_id);
}

void expect_depth_eq(const DepthEvent& a, const DepthEvent& b) {
    EXPECT_EQ(a.event_type, b.event_type);
    EXPECT_EQ(a.event_time_ms, b.event_time_ms);
    EXPECT_EQ(a.received_time_ms, b.received_time_ms);
    EXPECT_EQ(a.symbol, b.symbol);
    EXPECT_EQ(a.first_update_id, b.first_update_id);
    EXPECT_EQ(a.final_update_id, b.final_update_id);
    EXPECT_EQ(a.pu_update_id, b.pu_update_id);
    ASSERT_EQ(a.bids.size(), b.bids.size());
    for (std::size_t i = 0; i < a.bids.size(); ++i) {
        EXPECT_DOUBLE_EQ(a.bids[i].price, b.bids[i].price);
        EXPECT_EQ(std::signbit(a.bids[i].price), std::signbit(b.bids[i].price));
        EXPECT_DOUBLE_EQ(a.bids[i].quantity, b.bids[i].quantity);
        EXPECT_EQ(std::signbit(a.bids[i].quantity), std::signbit(b.bids[i].quantity));
    }
    ASSERT_EQ(a.asks.size(), b.asks.size());
    for (std::size_t i = 0; i < a.asks.size(); ++i) {
        EXPECT_DOUBLE_EQ(a.asks[i].price, b.asks[i].price);
        EXPECT_EQ(std::signbit(a.asks[i].price), std::signbit(b.asks[i].price));
        EXPECT_DOUBLE_EQ(a.asks[i].quantity, b.asks[i].quantity);
        EXPECT_EQ(std::signbit(a.asks[i].quantity), std::signbit(b.asks[i].quantity));
    }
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
    payload.erase("M");
    payload["s"] = "BTCUSDT_260925";
    payload["m"] = false;
    payload["nq"] = "0.10";
    payload["st"] = 1;
    payload["extra"] = "ignored";
    const auto parsed = parse_binance_agg_trade(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->symbol, "BTCUSDT_260925");
    EXPECT_FALSE(parsed->is_buyer_maker);
    EXPECT_EQ(parsed->received_time_ms, kReceivedTime);
}

TEST(BinanceEventParserTest, RejectsAggTradeWithReversedTradeIdRange) {
    auto payload = spot_trade();
    payload["f"] = 1204;
    payload["l"] = 1203;
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
}

TEST(BinanceEventParserTest, AcceptsUint64MaximumIdsAndEqualTradeIdRange) {
    constexpr auto kMaxU64 = std::numeric_limits<std::uint64_t>::max();
    auto payload = spot_trade();
    payload["a"] = kMaxU64;
    payload["f"] = kMaxU64;
    payload["l"] = kMaxU64;
    const auto parsed = parse_binance_agg_trade(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->aggregate_trade_id, kMaxU64);
    EXPECT_EQ(parsed->first_trade_id, kMaxU64);
    EXPECT_EQ(parsed->last_trade_id, kMaxU64);
}

TEST(BinanceEventParserTest, RejectsMissingAggTradeFieldsAndWrongEventType) {
    const char* required[] = {"e", "E", "s", "a", "p", "q", "f", "l", "T", "m"};
    for (const char* field : required) {
        auto payload = spot_trade();
        payload.erase(field);
        EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime)) << field;
    }
    for (const auto& bad_e : {json("trade"), json("AGGTRADE"), json(123), json(nullptr)}) {
        auto payload = spot_trade();
        payload["e"] = bad_e;
        EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
    }
}

TEST(BinanceEventParserTest, RejectsInvalidAggTradeTypesIdsTimesAndDecimals) {
    auto payload = spot_trade();
    payload["s"] = 123;
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));
    payload = spot_trade();
    payload["m"] = "true";
    EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime));

    for (const auto& invalid : {json(-1), json(1.5), json("1"), json(true), json(nullptr)}) {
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

    for (const std::string value : {"", "0", "-0", "-0.0", "1.2x", "-1", "+1",
                                    " 1", "1 ", "0x1p4", "nan", "NaN", "-nan",
                                    "inf", "-inf", "infinity", "1e9999", "1e-9999"}) {
        payload = spot_trade();
        payload["p"] = value;
        EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime)) << "p=" << value;
        payload = spot_trade();
        payload["q"] = value;
        EXPECT_FALSE(parse_binance_agg_trade(payload, kReceivedTime)) << "q=" << value;
    }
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
    payload["E"] = 1'700'000'000'123LL;
    parsed = parse_binance_book_ticker(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->event_time_ms, 1'700'000'000'123LL);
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
    payload["e"] = nullptr;
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["E"] = "1700000000000";
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["u"] = -1;
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["u"] = true;
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["B"] = "-0.1";
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    payload = spot_book_ticker();
    payload["b"] = "50000garbage";
    EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime));
    EXPECT_FALSE(parse_binance_book_ticker(spot_book_ticker(), -1));
}

TEST(BinanceEventParserTest, RejectsCrossedBookTickerAndNegativeZeroQuantities) {
    // Crossed top-of-book (bid > ask) must be rejected.
    auto crossed = spot_book_ticker();
    crossed["b"] = "50000.21";
    crossed["a"] = "50000.20";
    EXPECT_FALSE(parse_binance_book_ticker(crossed, kReceivedTime));

    // Locked top-of-book (bid == ask) and positive zero quantities remain accepted.
    auto locked = spot_book_ticker();
    locked["b"] = "50000.20";
    locked["a"] = "50000.20";
    locked["B"] = "0";
    locked["A"] = "0.00000000";
    const auto parsed = parse_binance_book_ticker(locked, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_DOUBLE_EQ(parsed->bid_price, 50000.20);
    EXPECT_DOUBLE_EQ(parsed->ask_price, 50000.20);
    EXPECT_DOUBLE_EQ(parsed->bid_quantity, 0.0);
    EXPECT_DOUBLE_EQ(parsed->ask_quantity, 0.0);
    EXPECT_FALSE(std::signbit(parsed->bid_quantity));
    EXPECT_FALSE(std::signbit(parsed->ask_quantity));

    // Negative zero, underflow, and non-finite strings must be rejected on all bookTicker numeric fields.
    for (const char* field : {"b", "a"}) {
        for (const std::string bad : {"0", "-0", "-0.0", "-1", "nan", "inf", "-inf", "1e9999", "1e-9999"}) {
            auto payload = spot_book_ticker();
            payload[field] = bad;
            EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime)) << field << "=" << bad;
        }
    }
    for (const char* field : {"B", "A"}) {
        for (const std::string bad : {"-0", "-0.0", "-0.00000000", "-1", "nan", "inf", "-inf", "1e9999", "1e-9999"}) {
            auto payload = spot_book_ticker();
            payload[field] = bad;
            EXPECT_FALSE(parse_binance_book_ticker(payload, kReceivedTime)) << field << "=" << bad;
        }
    }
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
    EXPECT_FALSE(std::signbit(parsed->bids[1].quantity));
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

TEST(BinanceEventParserTest, DepthDeltaAllowsDeletedBidAboveAskPrice) {
    // A depthUpdate is an incremental delta: removing an old bid level (qty == 0)
    // at a price above a new ask is legitimate and must not be rejected.
    auto payload = spot_depth();
    payload["b"] = json::array({json::array({"50005.0", "0"})});
    payload["a"] = json::array({json::array({"50001.0", "2.0"})});
    const auto parsed = parse_binance_depth_update(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    ASSERT_EQ(parsed->bids.size(), 1u);
    ASSERT_EQ(parsed->asks.size(), 1u);
    EXPECT_DOUBLE_EQ(parsed->bids[0].price, 50005.0);
    EXPECT_DOUBLE_EQ(parsed->bids[0].quantity, 0.0);
}

TEST(BinanceEventParserTest, RejectsDepthWithReversedUpdateIdRangeAndAcceptsEqualMaxIds) {
    auto payload = spot_depth();
    payload["U"] = 106;
    payload["u"] = 105;
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));

    constexpr auto kMaxU64 = std::numeric_limits<std::uint64_t>::max();
    payload = spot_depth();
    payload["U"] = kMaxU64;
    payload["u"] = kMaxU64;
    const auto parsed = parse_binance_depth_update(payload, kReceivedTime);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->first_update_id, kMaxU64);
    EXPECT_EQ(parsed->final_update_id, kMaxU64);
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
    payload["b"] = json::array({json::array({"0", "1"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["a"] = json::array({json::array({"50001", "-1"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["b"] = json::array({json::array({"50000.0", "-0.0"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["b"] = json::array({json::array({"50000.0", "1e-9999"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["a"] = json::array({json::array({"50001.0", "1e-9999"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["a"] = json::array({json::array({"1e-9999", "1.0"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["a"] = json::array({json::array({"50001.0", "nan"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["a"] = json::array({json::array({"inf", "1.0"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    // Malformed mid-array element after a valid level must reject the entire event.
    payload = spot_depth();
    payload["b"] = json::array({json::array({"50000.0", "1.0"}),
                                json::array({"49999.0", "-0"})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    // Non-array sides and non-array level elements.
    for (const auto& bad_side : {json::object(), json("[]"), json(nullptr), json(123)}) {
        payload = spot_depth();
        payload["b"] = bad_side;
        EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
        payload = spot_depth();
        payload["a"] = bad_side;
        EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    }
    payload = spot_depth();
    payload["b"] = json::array({json::object({{"price", "50000.0"}, {"qty", "1.0"}})});
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));

    for (const auto& bad_pu : {json("99"), json(-1), json(1.5), json(true), json(nullptr),
                               json::parse("18446744073709551616")}) {
        payload = spot_depth();
        payload["pu"] = bad_pu;
        EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    }
    payload = spot_depth();
    payload["U"] = 1.5;
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["U"] = false;
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["u"] = json::parse("18446744073709551616");
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
    payload = spot_depth();
    payload["E"] = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(parse_binance_depth_update(payload, kReceivedTime));
}

TEST(BinanceEventParserTest, RejectsNonObjectAndDiscardedJsonRoots) {
    const json discarded = json::parse("{invalid", nullptr, false);
    ASSERT_TRUE(discarded.is_discarded());

    const std::vector<json> roots = {
        json(nullptr),
        json::array(),
        json("aggTrade"),
        json(42),
        json(true),
        discarded,
    };
    for (const auto& root : roots) {
        EXPECT_FALSE(parse_binance_agg_trade(root, kReceivedTime));
        EXPECT_FALSE(parse_binance_book_ticker(root, kReceivedTime));
        EXPECT_FALSE(parse_binance_depth_update(root, kReceivedTime));
    }
}

TEST(BinanceEventParserTest, RejectsInvalidSymbolsAcrossAllParsers) {
    const std::vector<json> bad_symbols = {
        json(""),
        json("   "),
        json(" BTCUSDT"),
        json("BTCUSDT "),
        json("BTC USDT"),
        json("BTC\tUSDT"),
        json("BTC\r\nUSDT"),
        json(std::string("BTC\0USDT", 8)),
        json("\x7F"),
        json("\xC3\xA9"),
        json(123),
        json(nullptr),
        json(true),
    };
    for (const auto& sym : bad_symbols) {
        auto trade = spot_trade();
        trade["s"] = sym;
        EXPECT_FALSE(parse_binance_agg_trade(trade, kReceivedTime));

        auto bt = spot_book_ticker();
        bt["s"] = sym;
        EXPECT_FALSE(parse_binance_book_ticker(bt, kReceivedTime));

        auto depth = spot_depth();
        depth["s"] = sym;
        EXPECT_FALSE(parse_binance_depth_update(depth, kReceivedTime));
    }
}

TEST(BinanceEventParserTest, EnforcesUnixMillisecondTimestampBoundsAcrossAllParsers) {
    // Exact lower and upper millisecond bounds must be accepted.
    for (const std::int64_t bound : {kMinEpochMs, kMaxEpochMs}) {
        auto trade = spot_trade();
        trade["E"] = bound;
        trade["T"] = bound;
        const auto t = parse_binance_agg_trade(trade, bound);
        ASSERT_TRUE(t) << bound;
        EXPECT_EQ(t->event_time_ms, bound);
        EXPECT_EQ(t->trade_time_ms, bound);
        EXPECT_EQ(t->received_time_ms, bound);

        auto bt = spot_book_ticker();
        bt["E"] = bound;
        const auto b = parse_binance_book_ticker(bt, bound);
        ASSERT_TRUE(b) << bound;
        EXPECT_EQ(b->event_time_ms, bound);
        EXPECT_EQ(b->received_time_ms, bound);

        auto depth = spot_depth();
        depth["E"] = bound;
        const auto d = parse_binance_depth_update(depth, bound);
        ASSERT_TRUE(d) << bound;
        EXPECT_EQ(d->event_time_ms, bound);
        EXPECT_EQ(d->received_time_ms, bound);
    }

    // Exchange/local clock skew (T > E or E > received_time_ms) remains valid.
    {
        auto trade = spot_trade();
        trade["E"] = 1'700'000'000'600LL;
        trade["T"] = 1'700'000'000'605LL;
        ASSERT_TRUE(parse_binance_agg_trade(trade, 1'700'000'000'500LL));
    }

    // Invalid units/ranges on received_time_ms.
    const std::int64_t bad_recv[] = {
        std::numeric_limits<std::int64_t>::min(),
        -1LL,
        0LL,
        123LL,
        1'700'000'000LL,          // Unix seconds
        kMinEpochMs - 1LL,
        kMaxEpochMs + 1LL,
        1'700'000'000'100'000LL,  // Unix microseconds
        1'700'000'000'100'000'000LL, // Unix nanoseconds
        std::numeric_limits<std::int64_t>::max(),
    };
    for (const std::int64_t ts : bad_recv) {
        EXPECT_FALSE(parse_binance_agg_trade(spot_trade(), ts)) << ts;
        EXPECT_FALSE(parse_binance_book_ticker(spot_book_ticker(), ts)) << ts;
        EXPECT_FALSE(parse_binance_depth_update(spot_depth(), ts)) << ts;
    }

    // Invalid units/ranges/types on JSON exchange timestamps (E, T).
    const std::vector<json> bad_json_ts = {
        json(-1),
        json(0),
        json(123),
        json(1'700'000'000LL),
        json(kMinEpochMs - 1LL),
        json(kMaxEpochMs + 1LL),
        json(1'700'000'000'100'000LL),
        json(1'700'000'000'100'000'000LL),
        json(std::numeric_limits<std::int64_t>::max()),
        json(std::numeric_limits<std::uint64_t>::max()),
        json(1'700'000'000'000.5),
        json(true),
        json(nullptr),
        json("1700000000000"),
    };
    for (const auto& ts : bad_json_ts) {
        auto trade = spot_trade();
        trade["E"] = ts;
        EXPECT_FALSE(parse_binance_agg_trade(trade, kReceivedTime));
        trade = spot_trade();
        trade["T"] = ts;
        EXPECT_FALSE(parse_binance_agg_trade(trade, kReceivedTime));

        auto bt = spot_book_ticker();
        bt["E"] = ts;
        EXPECT_FALSE(parse_binance_book_ticker(bt, kReceivedTime));

        auto depth = spot_depth();
        depth["E"] = ts;
        EXPECT_FALSE(parse_binance_depth_update(depth, kReceivedTime));
    }
}

TEST(BinanceEventParserPropertyTest, RoundtripAndSupplementaryFieldInvarianceForSpotAndFutures) {
    std::mt19937_64 rng(0xB1A4CE0320260001ULL);
    const std::array<std::string, 5> symbols = {
        "BTCUSDT", "ETHUSDT", "BNBBTC", "BTCUSDT_260925", "1000PEPEUSDT"};
    std::uniform_int_distribution<std::size_t> sym_dist(0, symbols.size() - 1);
    std::uniform_int_distribution<std::int64_t> ts_dist(kMinEpochMs, kMaxEpochMs);
    std::uniform_int_distribution<std::uint64_t> id_dist(0ULL, std::numeric_limits<std::uint64_t>::max());
    std::uniform_real_distribution<double> price_dist(0.0001, 250'000.0);
    std::uniform_real_distribution<double> qty_dist(0.000001, 500.0);
    std::uniform_int_distribution<int> coin(0, 1);
    std::uniform_int_distribution<std::size_t> level_count_dist(0, 6);

    for (int iter = 0; iter < 300; ++iter) {
        SCOPED_TRACE(iter);
        const std::string& sym = symbols[sym_dist(rng)];
        const std::int64_t recv_ms = ts_dist(rng);

        // 1. AggTrade roundtrip + metamorphic extra-field invariance + determinism
        {
            const std::int64_t event_ms = ts_dist(rng);
            const std::int64_t trade_ms = ts_dist(rng);
            const std::uint64_t agg_id = id_dist(rng);
            std::uint64_t first_id = id_dist(rng);
            std::uint64_t last_id = id_dist(rng);
            if (first_id > last_id) std::swap(first_id, last_id);
            const double price = price_dist(rng);
            const double qty = qty_dist(rng);
            const bool buyer_maker = (coin(rng) == 1);

            json payload = {
                {"e", "aggTrade"},
                {"E", event_ms},
                {"s", sym},
                {"a", agg_id},
                {"p", format_double_exact(price)},
                {"q", format_double_exact(qty)},
                {"f", first_id},
                {"l", last_id},
                {"T", trade_ms},
                {"m", buyer_maker},
            };
            if (coin(rng) == 1) payload["M"] = (coin(rng) == 1);

            const auto parsed = parse_binance_agg_trade(payload, recv_ms);
            ASSERT_TRUE(parsed);
            expect_valid_trade_invariants(*parsed);
            EXPECT_EQ(parsed->symbol, sym);
            EXPECT_EQ(parsed->event_time_ms, event_ms);
            EXPECT_EQ(parsed->trade_time_ms, trade_ms);
            EXPECT_EQ(parsed->received_time_ms, recv_ms);
            EXPECT_EQ(parsed->aggregate_trade_id, agg_id);
            EXPECT_EQ(parsed->first_trade_id, first_id);
            EXPECT_EQ(parsed->last_trade_id, last_id);
            EXPECT_DOUBLE_EQ(parsed->price, price);
            EXPECT_DOUBLE_EQ(parsed->quantity, qty);
            EXPECT_EQ(parsed->is_buyer_maker, buyer_maker);

            // Metamorphic: adding Futures/unknown supplementary fields preserves parsed output.
            json with_extra = payload;
            with_extra["nq"] = "0.05";
            with_extra["st"] = 1;
            with_extra["extra_meta"] = {{"k", iter}};
            const auto parsed_extra = parse_binance_agg_trade(with_extra, recv_ms);
            ASSERT_TRUE(parsed_extra);
            expect_trade_eq(*parsed_extra, *parsed);
        }

        // 2. BookTicker roundtrip (Spot & Futures variants) + supplementary-field invariance
        {
            const std::uint64_t update_id = id_dist(rng);
            double bid_p = price_dist(rng);
            double ask_p = price_dist(rng);
            if (bid_p > ask_p) std::swap(bid_p, ask_p);
            const double bid_q = (iter % 5 == 0) ? 0.0 : qty_dist(rng);
            const double ask_q = (iter % 7 == 0) ? 0.0 : qty_dist(rng);

            json payload = {
                {"u", update_id},
                {"s", sym},
                {"b", format_double_exact(bid_p)},
                {"B", format_double_exact(bid_q)},
                {"a", format_double_exact(ask_p)},
                {"A", format_double_exact(ask_q)},
            };
            const bool include_e = (coin(rng) == 1);
            const bool include_E = (coin(rng) == 1);
            const std::int64_t event_ms = ts_dist(rng);
            if (include_e) payload["e"] = "bookTicker";
            if (include_E) payload["E"] = event_ms;

            const auto parsed = parse_binance_book_ticker(payload, recv_ms);
            ASSERT_TRUE(parsed);
            expect_valid_book_ticker_invariants(*parsed);
            EXPECT_EQ(parsed->symbol, sym);
            EXPECT_EQ(parsed->update_id, update_id);
            EXPECT_EQ(parsed->received_time_ms, recv_ms);
            EXPECT_DOUBLE_EQ(parsed->bid_price, bid_p);
            EXPECT_DOUBLE_EQ(parsed->bid_quantity, bid_q);
            EXPECT_DOUBLE_EQ(parsed->ask_price, ask_p);
            EXPECT_DOUBLE_EQ(parsed->ask_quantity, ask_q);
            if (include_E) {
                EXPECT_EQ(parsed->event_time_ms, event_ms);
            } else {
                EXPECT_FALSE(parsed->event_time_ms.has_value());
            }

            json with_extra = payload;
            with_extra["T"] = ts_dist(rng);
            with_extra["ps"] = sym;
            with_extra["st"] = 1;
            const auto parsed_extra = parse_binance_book_ticker(with_extra, recv_ms);
            ASSERT_TRUE(parsed_extra);
            expect_book_ticker_eq(*parsed_extra, *parsed);
        }

        // 3. DepthUpdate roundtrip (Spot & Futures pu variants) + supplementary-field invariance
        {
            const std::int64_t event_ms = ts_dist(rng);
            std::uint64_t first_id = id_dist(rng);
            std::uint64_t final_id = id_dist(rng);
            if (first_id > final_id) std::swap(first_id, final_id);

            const std::size_t n_bids = level_count_dist(rng);
            const std::size_t n_asks = level_count_dist(rng);
            std::vector<PriceLevel> expected_bids;
            std::vector<PriceLevel> expected_asks;
            json bids_json = json::array();
            json asks_json = json::array();
            for (std::size_t i = 0; i < n_bids; ++i) {
                const double p = price_dist(rng);
                const double q = (i % 3 == 0) ? 0.0 : qty_dist(rng);
                expected_bids.push_back({p, q});
                bids_json.push_back(json::array({format_double_exact(p), format_double_exact(q)}));
            }
            for (std::size_t i = 0; i < n_asks; ++i) {
                const double p = price_dist(rng);
                const double q = (i % 3 == 0) ? 0.0 : qty_dist(rng);
                expected_asks.push_back({p, q});
                asks_json.push_back(json::array({format_double_exact(p), format_double_exact(q)}));
            }

            json payload = {
                {"e", "depthUpdate"},
                {"E", event_ms},
                {"s", sym},
                {"U", first_id},
                {"u", final_id},
                {"b", bids_json},
                {"a", asks_json},
            };
            const bool has_pu = (coin(rng) == 1);
            const std::uint64_t pu_id = id_dist(rng);
            if (has_pu) payload["pu"] = pu_id;

            const auto parsed = parse_binance_depth_update(payload, recv_ms);
            ASSERT_TRUE(parsed);
            expect_valid_depth_invariants(*parsed);
            EXPECT_EQ(parsed->symbol, sym);
            EXPECT_EQ(parsed->event_time_ms, event_ms);
            EXPECT_EQ(parsed->received_time_ms, recv_ms);
            EXPECT_EQ(parsed->first_update_id, first_id);
            EXPECT_EQ(parsed->final_update_id, final_id);
            if (has_pu) {
                EXPECT_EQ(parsed->pu_update_id, pu_id);
            } else {
                EXPECT_FALSE(parsed->pu_update_id.has_value());
            }
            ASSERT_EQ(parsed->bids.size(), expected_bids.size());
            ASSERT_EQ(parsed->asks.size(), expected_asks.size());
            for (std::size_t i = 0; i < expected_bids.size(); ++i) {
                EXPECT_DOUBLE_EQ(parsed->bids[i].price, expected_bids[i].price);
                EXPECT_DOUBLE_EQ(parsed->bids[i].quantity, expected_bids[i].quantity);
            }
            for (std::size_t i = 0; i < expected_asks.size(); ++i) {
                EXPECT_DOUBLE_EQ(parsed->asks[i].price, expected_asks[i].price);
                EXPECT_DOUBLE_EQ(parsed->asks[i].quantity, expected_asks[i].quantity);
            }

            json with_extra = payload;
            with_extra["T"] = ts_dist(rng);
            with_extra["ps"] = sym;
            with_extra["st"] = 1;
            const auto parsed_extra = parse_binance_depth_update(with_extra, recv_ms);
            ASSERT_TRUE(parsed_extra);
            expect_depth_eq(*parsed_extra, *parsed);
        }
    }
}

TEST(BinanceEventParserPropertyTest, MixedStructureAwareFuzzingEnforcesAllPostconditions) {
    std::mt19937_64 rng(0xB1A4CE0320260002ULL);

    struct Picked {
        json value;
        bool valid{false};
        double num{0.0};
        std::uint64_t uint_val{0};
    };

    const std::vector<json> valid_syms = {"BTCUSDT", "ETHUSDT", "BTCUSDT_260925"};
    const std::vector<json> bad_syms = {"", "   ", "BTC USDT", "BTC\nUSDT", "\x7F", "\xC3\xA9", 123, nullptr};
    const std::vector<json> valid_ts = {kMinEpochMs, 1'700'000'000'100LL, kMaxEpochMs};
    const std::vector<json> bad_ts = {
        -1LL, 0LL, 123LL, 1'700'000'000LL, kMinEpochMs - 1LL, kMaxEpochMs + 1LL,
        1'700'000'000'100'000LL, std::numeric_limits<std::int64_t>::max(),
        std::numeric_limits<std::uint64_t>::max(), 1.5, "1700000000000", true, nullptr};
    const std::vector<std::uint64_t> valid_ids = {0u, 100u, 105u, std::numeric_limits<std::uint64_t>::max()};
    const std::vector<json> bad_ids = {
        -1, 1.5, "100", true, nullptr, json::parse("18446744073709551616")};
    const std::vector<std::pair<std::string, double>> valid_pos = {
        {"0.001", 0.001}, {"50000.0", 50000.0}, {"50001.5", 50001.5}, {"1e2", 100.0}};
    const std::vector<std::pair<std::string, double>> valid_nonneg = {
        {"0", 0.0}, {"0.0", 0.0}, {"0.25", 0.25}, {"10.5", 10.5}};
    const std::vector<json> bad_pos = {
        "", "0", "0.0", "-0", "-0.0", "-1.5", "nan", "inf", "-inf", "1e9999",
        "1e-9999", " 1.0", "+1.0", "1.0x", 50000.0, nullptr};
    const std::vector<json> bad_nonneg = {
        "", "-0", "-0.0", "-1.5", "nan", "inf", "-inf", "1e9999",
        "1e-9999", " 1.0", "+1.0", "1.0x", 50000.0, nullptr};

    auto pick_json = [&](const std::vector<json>& good, const std::vector<json>& bad, int bad_pct) -> Picked {
        std::uniform_int_distribution<int> pct(0, 99);
        const bool choose_bad = pct(rng) < bad_pct;
        const auto& pool = choose_bad ? bad : good;
        std::uniform_int_distribution<std::size_t> idx(0, pool.size() - 1);
        return {pool[idx(rng)], !choose_bad, 0.0, 0};
    };

    auto pick_id = [&](int bad_pct) -> Picked {
        std::uniform_int_distribution<int> pct(0, 99);
        if (pct(rng) < bad_pct) {
            std::uniform_int_distribution<std::size_t> idx(0, bad_ids.size() - 1);
            return {bad_ids[idx(rng)], false, 0.0, 0};
        }
        std::uniform_int_distribution<std::size_t> idx(0, valid_ids.size() - 1);
        const std::uint64_t v = valid_ids[idx(rng)];
        return {json(v), true, 0.0, v};
    };

    auto pick_dec = [&](const std::vector<std::pair<std::string, double>>& good,
                        const std::vector<json>& bad,
                        int bad_pct) -> Picked {
        std::uniform_int_distribution<int> pct(0, 99);
        if (pct(rng) < bad_pct) {
            std::uniform_int_distribution<std::size_t> idx(0, bad.size() - 1);
            return {bad[idx(rng)], false, 0.0, 0};
        }
        std::uniform_int_distribution<std::size_t> idx(0, good.size() - 1);
        const auto& chosen = good[idx(rng)];
        return {json(chosen.first), true, chosen.second, 0};
    };

    std::uniform_int_distribution<int> coin(0, 1);

    int trade_accepted = 0, trade_rejected = 0;
    int bt_accepted = 0, bt_rejected = 0, bt_bad_E_trials = 0;
    int depth_accepted = 0, depth_rejected = 0;

    for (int i = 0; i < 600; ++i) {
        SCOPED_TRACE(i);
        const int bad_pct = (i % 3 == 0) ? 0 : 12;
        const bool recv_valid = (i % 25 != 0);
        const std::int64_t recv_ms = recv_valid ? kReceivedTime : 1'700'000'000LL;

        // AggTrade candidate with exact expected-validity oracle
        {
            const bool e_valid = (i % 19 != 0);
            const bool m_valid = (i % 23 != 0);
            const auto E = pick_json(valid_ts, bad_ts, bad_pct);
            const auto T = pick_json(valid_ts, bad_ts, bad_pct);
            const auto s = pick_json(valid_syms, bad_syms, bad_pct);
            const auto a = pick_id(bad_pct);
            const auto f = pick_id(bad_pct);
            const auto l = pick_id(bad_pct);
            const auto p = pick_dec(valid_pos, bad_pos, bad_pct);
            const auto q = pick_dec(valid_pos, bad_pos, bad_pct);

            const bool expected_valid = recv_valid && e_valid && m_valid &&
                                        E.valid && T.valid && s.valid &&
                                        a.valid && f.valid && l.valid &&
                                        (f.uint_val <= l.uint_val) &&
                                        p.valid && q.valid;

            json payload = {
                {"e", e_valid ? json("aggTrade") : json("trade")},
                {"E", E.value},
                {"T", T.value},
                {"s", s.value},
                {"a", a.value},
                {"f", f.value},
                {"l", l.value},
                {"p", p.value},
                {"q", q.value},
                {"m", m_valid ? json(i % 2 == 0) : json("true")},
            };
            const auto r1 = parse_binance_agg_trade(payload, recv_ms);
            const auto r2 = parse_binance_agg_trade(payload, recv_ms);
            EXPECT_EQ(r1.has_value(), expected_valid);
            ASSERT_EQ(r1.has_value(), r2.has_value());
            if (r1) {
                ++trade_accepted;
                expect_trade_eq(*r1, *r2);
                expect_valid_trade_invariants(*r1);
            } else {
                ++trade_rejected;
            }
        }

        // BookTicker candidate with exact expected-validity oracle and decoupled optional E
        {
            const auto u = pick_id(bad_pct);
            const auto s = pick_json(valid_syms, bad_syms, bad_pct);
            const auto b = pick_dec(valid_pos, bad_pos, bad_pct);
            const auto B = pick_dec(valid_nonneg, bad_nonneg, bad_pct);
            const auto a = pick_dec(valid_pos, bad_pos, bad_pct);
            const auto A = pick_dec(valid_nonneg, bad_nonneg, bad_pct);

            bool e_valid = true;
            bool E_valid = true;
            json payload = {
                {"u", u.value},
                {"s", s.value},
                {"b", b.value},
                {"B", B.value},
                {"a", a.value},
                {"A", A.value},
            };
            if (coin(rng) == 1) {
                e_valid = (i % 17 != 0);
                payload["e"] = e_valid ? json("bookTicker") : json("aggTrade");
            }
            if (coin(rng) == 1) {
                const auto E = pick_json(valid_ts, bad_ts, bad_pct);
                payload["E"] = E.value;
                E_valid = E.valid;
                if (!E.valid) ++bt_bad_E_trials;
            }

            const bool expected_valid = recv_valid && e_valid && E_valid &&
                                        u.valid && s.valid &&
                                        b.valid && B.valid && a.valid && A.valid &&
                                        (b.num <= a.num);

            const auto r1 = parse_binance_book_ticker(payload, recv_ms);
            const auto r2 = parse_binance_book_ticker(payload, recv_ms);
            EXPECT_EQ(r1.has_value(), expected_valid);
            ASSERT_EQ(r1.has_value(), r2.has_value());
            if (r1) {
                ++bt_accepted;
                expect_book_ticker_eq(*r1, *r2);
                expect_valid_book_ticker_invariants(*r1);
            } else {
                ++bt_rejected;
            }
        }

        // DepthUpdate candidate with exact expected-validity oracle
        {
            const bool e_valid = (i % 21 != 0);
            const auto E = pick_json(valid_ts, bad_ts, bad_pct);
            const auto s = pick_json(valid_syms, bad_syms, bad_pct);
            const auto U = pick_id(bad_pct);
            const auto u = pick_id(bad_pct);

            bool levels_valid = true;
            json bids = json::array();
            json asks = json::array();
            if (i % 4 != 0) {
                const auto bp = pick_dec(valid_pos, bad_pos, bad_pct);
                const auto bq = pick_dec(valid_nonneg, bad_nonneg, bad_pct);
                levels_valid = levels_valid && bp.valid && bq.valid;
                bids.push_back(json::array({bp.value, bq.value}));
            }
            if (i % 5 != 0) {
                const auto ap = pick_dec(valid_pos, bad_pos, bad_pct);
                const auto aq = pick_dec(valid_nonneg, bad_nonneg, bad_pct);
                levels_valid = levels_valid && ap.valid && aq.valid;
                asks.push_back(json::array({ap.value, aq.value}));
            }
            json payload = {
                {"e", e_valid ? json("depthUpdate") : json("bookTicker")},
                {"E", E.value},
                {"s", s.value},
                {"U", U.value},
                {"u", u.value},
                {"b", bids},
                {"a", asks},
            };
            bool pu_valid = true;
            if (coin(rng) == 1) {
                const auto pu = pick_id(bad_pct);
                payload["pu"] = pu.value;
                pu_valid = pu.valid;
            }

            const bool expected_valid = recv_valid && e_valid && E.valid && s.valid &&
                                        U.valid && u.valid && (U.uint_val <= u.uint_val) &&
                                        levels_valid && pu_valid;

            const auto r1 = parse_binance_depth_update(payload, recv_ms);
            const auto r2 = parse_binance_depth_update(payload, recv_ms);
            EXPECT_EQ(r1.has_value(), expected_valid);
            ASSERT_EQ(r1.has_value(), r2.has_value());
            if (r1) {
                ++depth_accepted;
                expect_depth_eq(*r1, *r2);
                expect_valid_depth_invariants(*r1);
            } else {
                ++depth_rejected;
            }
        }
    }

    EXPECT_GT(trade_accepted, 0);
    EXPECT_GT(trade_rejected, 0);
    EXPECT_GT(bt_accepted, 0);
    EXPECT_GT(bt_rejected, 0);
    EXPECT_GT(bt_bad_E_trials, 0);
    EXPECT_GT(depth_accepted, 0);
    EXPECT_GT(depth_rejected, 0);
}
