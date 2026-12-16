#include <gtest/gtest.h>

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "QuantXCore/data/BinanceRestClient.hpp"
#include "QuantXCore/data/OrderBook.hpp"
#include "QuantXCore/data/OrderBookSync.hpp"

using nlohmann::json;
using quantxcore::data::DepthSnapshotResult;
using quantxcore::data::RestErrorCode;
using quantxcore::data::parse_depth_snapshot;
using quantxcore::data::parse_depth_snapshot_json;

namespace {

constexpr std::int64_t kMinEpochMs = 1'000'000'000'000LL;
constexpr std::int64_t kMaxEpochMs = 4'102'444'800'000LL;
constexpr std::int64_t kValidReceivedMs = 1'700'000'000'500LL;

json valid_spot_json() {
    return {
        {"lastUpdateId", 1027024},
        {"bids", json::array({json::array({"43000.50", "1.25"}),
                              json::array({"42999.00", "2.00"})})},
        {"asks", json::array({json::array({"43001.00", "0.75"}),
                              json::array({"43002.25", "3.50"})})},
    };
}

json valid_futures_json() {
    return {
        {"lastUpdateId", 9876543210ULL},
        {"E", 1'700'000'000'100LL},
        {"T", 1'700'000'000'099LL},
        {"bids", json::array({json::array({"43000.50", "1.25"})})},
        {"asks", json::array({json::array({"43001.00", "0.75"})})},
    };
}

std::string format_double_exact(double value) {
    std::array<char, 64> buf{};
    const auto [ptr, ec] =
        std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::general);
    EXPECT_EQ(ec, std::errc{});
    return std::string(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
}

void expect_snapshot_invariants(const QuantXCore::data::DepthSnapshot& snap) {
    EXPECT_GT(snap.last_update_id, 0u);
    for (const auto& level : snap.bids) {
        EXPECT_TRUE(std::isfinite(level.price));
        EXPECT_FALSE(std::signbit(level.price));
        EXPECT_GT(level.price, 0.0);
        EXPECT_TRUE(std::isfinite(level.quantity));
        EXPECT_FALSE(std::signbit(level.quantity));
        EXPECT_GT(level.quantity, 0.0);
    }
    for (const auto& level : snap.asks) {
        EXPECT_TRUE(std::isfinite(level.price));
        EXPECT_FALSE(std::signbit(level.price));
        EXPECT_GT(level.price, 0.0);
        EXPECT_TRUE(std::isfinite(level.quantity));
        EXPECT_FALSE(std::signbit(level.quantity));
        EXPECT_GT(level.quantity, 0.0);
    }
    if (snap.event_time_ms.has_value()) {
        EXPECT_GE(*snap.event_time_ms, kMinEpochMs);
        EXPECT_LE(*snap.event_time_ms, kMaxEpochMs);
    }
    if (snap.transaction_time_ms.has_value()) {
        EXPECT_GE(*snap.transaction_time_ms, kMinEpochMs);
        EXPECT_LE(*snap.transaction_time_ms, kMaxEpochMs);
    }
    if (snap.received_time_ms.has_value()) {
        EXPECT_GE(*snap.received_time_ms, kMinEpochMs);
        EXPECT_LE(*snap.received_time_ms, kMaxEpochMs);
    }
}

} // namespace

TEST(BinanceRestSnapshotParserTest, RestErrorCodeToStringCoversAllVariants) {
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::TlsError), "TlsError");
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::NetworkError), "NetworkError");
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::HttpError), "HttpError");
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::JsonParseError), "JsonParseError");
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::SchemaError), "SchemaError");
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::NumericParseError), "NumericParseError");
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::ValidationError), "ValidationError");
}

TEST(BinanceRestSnapshotParserTest, ParsesValidSpotSnapshot) {
    const auto res = parse_depth_snapshot_json(
        valid_spot_json().dump(), "BTCUSDT", kValidReceivedMs);

    ASSERT_TRUE(res.ok()) << res.error().message;
    EXPECT_FALSE(res.has_error());
    EXPECT_TRUE(static_cast<bool>(res));

    const auto& snap = res.value();
    EXPECT_EQ(snap.last_update_id, 1027024u);
    EXPECT_EQ(snap.symbol, "BTCUSDT");
    EXPECT_EQ(snap.received_time_ms, kValidReceivedMs);
    EXPECT_FALSE(snap.event_time_ms.has_value());
    EXPECT_FALSE(snap.transaction_time_ms.has_value());

    ASSERT_EQ(snap.bids.size(), 2u);
    EXPECT_DOUBLE_EQ(snap.bids[0].price, 43000.50);
    EXPECT_DOUBLE_EQ(snap.bids[0].quantity, 1.25);
    EXPECT_DOUBLE_EQ(snap.bids[1].price, 42999.00);
    EXPECT_DOUBLE_EQ(snap.bids[1].quantity, 2.00);

    ASSERT_EQ(snap.asks.size(), 2u);
    EXPECT_DOUBLE_EQ(snap.asks[0].price, 43001.00);
    EXPECT_DOUBLE_EQ(snap.asks[0].quantity, 0.75);
    EXPECT_DOUBLE_EQ(snap.asks[1].price, 43002.25);
    EXPECT_DOUBLE_EQ(snap.asks[1].quantity, 3.50);
    expect_snapshot_invariants(snap);
}

TEST(BinanceRestSnapshotParserTest, ParsesValidFuturesSnapshotWithMetadata) {
    const auto res = parse_depth_snapshot_json(
        valid_futures_json().dump(), "BTCUSDT", kValidReceivedMs);

    ASSERT_TRUE(res.ok()) << res.error().message;
    const auto& snap = res.value();
    EXPECT_EQ(snap.last_update_id, 9876543210ULL);
    EXPECT_EQ(snap.event_time_ms, 1'700'000'000'100LL);
    EXPECT_EQ(snap.transaction_time_ms, 1'700'000'000'099LL);
    EXPECT_EQ(snap.received_time_ms, kValidReceivedMs);
    EXPECT_EQ(snap.symbol, "BTCUSDT");
    ASSERT_EQ(snap.bids.size(), 1u);
    ASSERT_EQ(snap.asks.size(), 1u);
    expect_snapshot_invariants(snap);
}

TEST(BinanceRestSnapshotParserTest, AllowsEmptySidesAndNumericBoundaries) {
    {
        const json payload = {
            {"lastUpdateId", 1},
            {"E", kMinEpochMs},
            {"T", kMaxEpochMs},
            {"bids", json::array()},
            {"asks", json::array()},
        };
        const auto res = parse_depth_snapshot(payload);
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_EQ(res.value().last_update_id, 1u);
        EXPECT_EQ(res.value().event_time_ms, kMinEpochMs);
        EXPECT_EQ(res.value().transaction_time_ms, kMaxEpochMs);
        EXPECT_TRUE(res.value().bids.empty());
        EXPECT_TRUE(res.value().asks.empty());
        EXPECT_TRUE(res.value().symbol.empty());
        EXPECT_FALSE(res.value().received_time_ms.has_value());
        expect_snapshot_invariants(res.value());
    }
    {
        const std::string max_double = format_double_exact(std::numeric_limits<double>::max());
        const std::string min_normal = format_double_exact(std::numeric_limits<double>::min());
        const std::string denorm_min = format_double_exact(std::numeric_limits<double>::denorm_min());
        const json payload = {
            {"lastUpdateId", std::numeric_limits<std::uint64_t>::max()},
            {"bids", json::array({json::array({"1e-5", "1e2"}),
                                  json::array({min_normal, max_double}),
                                  json::array({denorm_min, "1E+5"})})},
            {"asks", json::array({json::array({"43000.50000000", "0.00000001"}),
                                  json::array({".5", "5."})})},
        };
        const auto res = parse_depth_snapshot(payload);
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_EQ(res.value().last_update_id, std::numeric_limits<std::uint64_t>::max());
        ASSERT_EQ(res.value().bids.size(), 3u);
        EXPECT_DOUBLE_EQ(res.value().bids[0].price, 1e-5);
        EXPECT_DOUBLE_EQ(res.value().bids[0].quantity, 100.0);
        EXPECT_DOUBLE_EQ(res.value().bids[1].price, std::numeric_limits<double>::min());
        EXPECT_DOUBLE_EQ(res.value().bids[1].quantity, std::numeric_limits<double>::max());
        EXPECT_DOUBLE_EQ(res.value().bids[2].price, std::numeric_limits<double>::denorm_min());
        EXPECT_DOUBLE_EQ(res.value().bids[2].quantity, 1e5);
        ASSERT_EQ(res.value().asks.size(), 2u);
        EXPECT_DOUBLE_EQ(res.value().asks[0].price, 43000.5);
        EXPECT_DOUBLE_EQ(res.value().asks[0].quantity, 1e-8);
        EXPECT_DOUBLE_EQ(res.value().asks[1].price, 0.5);
        EXPECT_DOUBLE_EQ(res.value().asks[1].quantity, 5.0);
        expect_snapshot_invariants(res.value());
    }
    {
        // High unsigned update IDs above INT64_MAX must parse without signed wraparound.
        const std::uint64_t above_int64_max =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1ULL;
        const json payload = {
            {"lastUpdateId", above_int64_max},
            {"bids", json::array({json::array({"100.0", "1.0"})})},
            {"asks", json::array({json::array({"101.0", "1.0"})})},
        };
        const auto res = parse_depth_snapshot_json(payload.dump(), "BTCUSDT", kValidReceivedMs);
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_EQ(res.value().last_update_id, above_int64_max);
        expect_snapshot_invariants(res.value());
    }
}

TEST(BinanceRestSnapshotParserTest, IgnoresUnknownExtraTopLevelFields) {
    json payload = valid_futures_json();
    payload["extraString"] = "ignored";
    payload["extraNumber"] = 42;
    payload["extraObject"] = {{"nested", true}};
    payload["extraArray"] = json::array({1, 2, 3});
    payload["extraNull"] = nullptr;

    const auto res = parse_depth_snapshot_json(payload.dump(), "BTCUSDT", kValidReceivedMs);
    ASSERT_TRUE(res.ok()) << res.error().message;
    const auto& snap = res.value();
    EXPECT_EQ(snap.last_update_id, 9876543210ULL);
    EXPECT_EQ(snap.event_time_ms, 1'700'000'000'100LL);
    EXPECT_EQ(snap.transaction_time_ms, 1'700'000'000'099LL);
    EXPECT_EQ(snap.received_time_ms, kValidReceivedMs);
    EXPECT_EQ(snap.symbol, "BTCUSDT");
    ASSERT_EQ(snap.bids.size(), 1u);
    ASSERT_EQ(snap.asks.size(), 1u);
    expect_snapshot_invariants(snap);
}

TEST(BinanceRestSnapshotParserTest, RejectsMalformedJsonPayloads) {
    const std::array<std::string_view, 8> malformed_payloads = {
        "",
        "   \t\n  ",
        "{",
        R"({"lastUpdateId": 1, "bids": [], "asks": []} trailing)",
        R"({"lastUpdateId": 1, "bids": [["100.0", "1.0"]], "asks": [)",
        R"({"lastUpdateId": NaN, "bids": [], "asks": []})",
        R"({"lastUpdateId": Infinity, "bids": [], "asks": []})",
        R"({"lastUpdateId": 1e309, "bids": [], "asks": []})",
    };

    for (const auto payload : malformed_payloads) {
        const auto res = parse_depth_snapshot_json(payload);
        ASSERT_TRUE(res.has_error()) << "Expected JsonParseError for: " << payload;
        EXPECT_EQ(res.error().code, RestErrorCode::JsonParseError);
        EXPECT_FALSE(res.error().message.empty());
        EXPECT_THROW((void)res.value(), std::bad_variant_access);
    }
}

TEST(BinanceRestSnapshotParserTest, RejectsNonObjectRoots) {
    const std::array<json, 5> non_objects = {
        json::array(),
        json(123),
        json("hello"),
        json(true),
        json(nullptr),
    };

    for (const auto& root : non_objects) {
        const auto res = parse_depth_snapshot(root);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::SchemaError);
        EXPECT_EQ(res.error().field, "$");
        EXPECT_THROW((void)res.value(), std::bad_variant_access);
    }
}

TEST(BinanceRestSnapshotParserTest, RejectsMissingRequiredFields) {
    for (const char* field : {"lastUpdateId", "bids", "asks"}) {
        json payload = valid_spot_json();
        payload.erase(field);
        const auto res = parse_depth_snapshot(payload);
        ASSERT_TRUE(res.has_error()) << "Expected failure when missing " << field;
        EXPECT_EQ(res.error().code, RestErrorCode::SchemaError);
        EXPECT_EQ(res.error().field, field);
        EXPECT_THROW((void)res.value(), std::bad_variant_access);
    }
}

TEST(BinanceRestSnapshotParserTest, RejectsInvalidLastUpdateId) {
    const std::array<json, 8> wrong_type_ids = {
        json("123456"),
        json(123.5),
        json(123.0),
        json(true),
        json(false),
        json(nullptr),
        json::array({1}),
        json::object({{"id", 1}}),
    };
    for (const auto& bad_id : wrong_type_ids) {
        json payload = valid_spot_json();
        payload["lastUpdateId"] = bad_id;
        const auto res = parse_depth_snapshot(payload);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::SchemaError);
        EXPECT_EQ(res.error().field, "lastUpdateId");
    }

    // Raw JSON integer overflow beyond uint64_t / int64_t range parses as float in nlohmann::json -> SchemaError.
    for (const std::string_view overflow_json : {
             std::string_view{R"({"lastUpdateId": 18446744073709551616, "bids": [], "asks": []})"},
             std::string_view{R"({"lastUpdateId": -9223372036854775809, "bids": [], "asks": []})"},
         }) {
        const auto res = parse_depth_snapshot_json(overflow_json);
        ASSERT_TRUE(res.has_error()) << "Expected error for: " << overflow_json;
        EXPECT_EQ(res.error().code, RestErrorCode::SchemaError);
        EXPECT_EQ(res.error().field, "lastUpdateId");
    }

    // Non-positive integer IDs (0, negative, INT64_MIN) -> ValidationError.
    for (const auto& bad_val : {
             json(0),
             json(-1),
             json(std::numeric_limits<std::int64_t>::min()),
         }) {
        json payload = valid_spot_json();
        payload["lastUpdateId"] = bad_val;
        const auto res = parse_depth_snapshot(payload);
        ASSERT_TRUE(res.has_error()) << "Expected ValidationError for lastUpdateId=" << bad_val.dump();
        EXPECT_EQ(res.error().code, RestErrorCode::ValidationError);
        EXPECT_EQ(res.error().field, "lastUpdateId");
    }
}

TEST(BinanceRestSnapshotParserTest, RejectsInvalidOptionalMetadataFields) {
    for (const char* ts_field : {"E", "T"}) {
        // Wrong JSON type -> SchemaError
        for (const auto& bad_type : {json("1700000000000"), json(1700000000000.5), json(nullptr), json(false)}) {
            json payload = valid_futures_json();
            payload[ts_field] = bad_type;
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error());
            EXPECT_EQ(res.error().code, RestErrorCode::SchemaError);
            EXPECT_EQ(res.error().field, ts_field);
        }

        // Out-of-range / negative / wrong unit -> ValidationError
        for (const auto& bad_val : {
                 json(-1),
                 json(0),
                 json(1'700'000'000LL),                  // Unix seconds
                 json(kMinEpochMs - 1),
                 json(kMaxEpochMs + 1),
                 json(1'700'000'000'000'000LL),          // Unix microseconds
                 json(std::numeric_limits<std::uint64_t>::max()),
             }) {
            json payload = valid_futures_json();
            payload[ts_field] = bad_val;
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error());
            EXPECT_EQ(res.error().code, RestErrorCode::ValidationError);
            EXPECT_EQ(res.error().field, ts_field);
        }
    }

    // Invalid received_time_ms
    const std::array<std::int64_t, 5> bad_received_timestamps = {
        -1,
        0,
        1'700'000'000,
        kMinEpochMs - 1,
        kMaxEpochMs + 1,
    };
    for (const std::int64_t bad_ts : bad_received_timestamps) {
        const auto bad_recv = parse_depth_snapshot(valid_spot_json(), "BTCUSDT", bad_ts);
        ASSERT_TRUE(bad_recv.has_error());
        EXPECT_EQ(bad_recv.error().code, RestErrorCode::ValidationError);
        EXPECT_EQ(bad_recv.error().field, "received_time_ms");
    }

    // Invalid symbol metadata (whitespace, control chars, embedded NUL, non-ASCII)
    const std::string nul_symbol("BTC\0USDT", 8);
    for (const std::string_view bad_sym_str : {
             std::string_view{"BTC USDT"},
             std::string_view{"BTC\nUSDT"},
             std::string_view{nul_symbol},
             std::string_view{"BTC\x80USDT"},
         }) {
        const auto bad_sym = parse_depth_snapshot(valid_spot_json(), bad_sym_str, kValidReceivedMs);
        ASSERT_TRUE(bad_sym.has_error());
        EXPECT_EQ(bad_sym.error().code, RestErrorCode::ValidationError);
        EXPECT_EQ(bad_sym.error().field, "symbol");
    }
}

TEST(BinanceRestSnapshotParserTest, RejectsMalformedOrderBookLevels) {
    // Non-array bids / asks
    for (const char* side : {"bids", "asks"}) {
        json payload = valid_spot_json();
        payload[side] = json::object();
        const auto res = parse_depth_snapshot(payload);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::SchemaError);
        EXPECT_EQ(res.error().field, side);
    }

    // Wrong level shape or element types -> SchemaError
    const std::array<json, 7> bad_level_shapes = {
        json::object(),
        json::array(),
        json::array({"43000.0"}),
        json::array({"43000.0", "1.0", "extra"}),
        json::array({43000.0, "1.0"}),
        json::array({"43000.0", 1.0}),
        json::array({nullptr, "1.0"}),
    };
    for (const auto& bad_level : bad_level_shapes) {
        json payload = valid_spot_json();
        payload["bids"] = json::array({bad_level});
        const auto res = parse_depth_snapshot(payload);
        ASSERT_TRUE(res.has_error()) << "Expected SchemaError for level: " << bad_level.dump();
        EXPECT_EQ(res.error().code, RestErrorCode::SchemaError);
    }

    // Malformed / non-finite / overflowing / trailing-char numeric strings -> NumericParseError
    const std::string embedded_nul("1.0\0", 4);
    const std::array<std::string_view, 27> bad_numeric_strings = {
        "",
        " ",
        "NaN",
        "nan",
        "-NaN",
        "nan(123)",
        "inf",
        "-inf",
        "Infinity",
        "-Infinity",
        "+1.0",
        " 1.0",
        "1.0 ",
        "1.0abc",
        "1.0.0",
        "1,000.0",
        "0x1p4",
        "1.7976931348623159e308",
        "1e400",
        "-1e400",
        "1e-324",
        "1e-400",
        "1e",
        "1e+",
        "1e-",
        ".",
        embedded_nul,
    };
    for (const auto bad : bad_numeric_strings) {
        {
            json payload = valid_spot_json();
            payload["bids"] = json::array({json::array({std::string(bad), "1.0"})});
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error()) << "Expected NumericParseError for bid price: " << bad;
            EXPECT_EQ(res.error().code, RestErrorCode::NumericParseError)
                << "Unexpected code for bid price '" << bad << "': " << res.error().message;
            EXPECT_EQ(res.error().field, "bids[0][0]");
        }
        {
            json payload = valid_spot_json();
            payload["asks"] = json::array({json::array({"43001.0", std::string(bad)})});
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error()) << "Expected NumericParseError for ask qty: " << bad;
            EXPECT_EQ(res.error().code, RestErrorCode::NumericParseError)
                << "Unexpected code for ask qty '" << bad << "': " << res.error().message;
            EXPECT_EQ(res.error().field, "asks[0][1]");
        }
    }

    // Zero and negative finite decimal strings -> ValidationError for BOTH price AND quantity
    const std::array<std::string_view, 8> non_positive_decimals = {
        "0",
        "0.0",
        "0.00000000",
        "0e-400",
        "-0.0",
        "-0",
        "-1.0",
        "-0.00000001",
    };
    for (const auto bad : non_positive_decimals) {
        {
            json payload = valid_spot_json();
            payload["bids"] = json::array({json::array({std::string(bad), "1.0"})});
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error()) << "Expected ValidationError for bid price: " << bad;
            EXPECT_EQ(res.error().code, RestErrorCode::ValidationError);
            EXPECT_EQ(res.error().field, "bids[0][0]");
        }
        {
            json payload = valid_spot_json();
            payload["bids"] = json::array({json::array({"43000.0", std::string(bad)})});
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error()) << "Expected ValidationError for bid qty: " << bad;
            EXPECT_EQ(res.error().code, RestErrorCode::ValidationError);
            EXPECT_EQ(res.error().field, "bids[0][1]");
        }
        {
            json payload = valid_spot_json();
            payload["asks"] = json::array({json::array({std::string(bad), "1.0"})});
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error()) << "Expected ValidationError for ask price: " << bad;
            EXPECT_EQ(res.error().code, RestErrorCode::ValidationError);
            EXPECT_EQ(res.error().field, "asks[0][0]");
        }
        {
            json payload = valid_spot_json();
            payload["asks"] = json::array({json::array({"43001.0", std::string(bad)})});
            const auto res = parse_depth_snapshot(payload);
            ASSERT_TRUE(res.has_error()) << "Expected ValidationError for ask qty: " << bad;
            EXPECT_EQ(res.error().code, RestErrorCode::ValidationError);
            EXPECT_EQ(res.error().field, "asks[0][1]");
        }
    }
}

TEST(BinanceRestSnapshotParserTest, ParsingIsAtomicWhenLateLevelFails) {
    auto build_payload_with_corrupt_tail = [](std::string_view bad_qty) {
        json payload;
        payload["lastUpdateId"] = 77777;
        payload["bids"] = json::array();
        payload["asks"] = json::array();
        for (int i = 0; i < 10; ++i) {
            payload["bids"].push_back(json::array({std::to_string(43000 - i) + ".5", "1.0"}));
            payload["asks"].push_back(json::array({std::to_string(43010 + i) + ".5", "2.0"}));
        }
        payload["asks"].push_back(json::array({"43050.0", std::string(bad_qty)}));
        return payload;
    };

    {
        const auto res = parse_depth_snapshot_json(
            build_payload_with_corrupt_tail("NaN").dump(), "BTCUSDT", kValidReceivedMs);
        ASSERT_TRUE(res.has_error());
        EXPECT_FALSE(res.ok());
        EXPECT_FALSE(static_cast<bool>(res));
        EXPECT_EQ(res.error().code, RestErrorCode::NumericParseError);
        EXPECT_EQ(res.error().field, "asks[10][1]");
        EXPECT_THROW((void)res.value(), std::bad_variant_access);
    }
    {
        const auto res = parse_depth_snapshot_json(
            build_payload_with_corrupt_tail("0.0").dump(), "BTCUSDT", kValidReceivedMs);
        ASSERT_TRUE(res.has_error());
        EXPECT_FALSE(res.ok());
        EXPECT_FALSE(static_cast<bool>(res));
        EXPECT_EQ(res.error().code, RestErrorCode::ValidationError);
        EXPECT_EQ(res.error().field, "asks[10][1]");
        EXPECT_THROW((void)res.value(), std::bad_variant_access);
    }
}

TEST(BinanceRestSnapshotParserPropertyTest, ValidSnapshotRoundtripDeterminismAndInvariants) {
    std::mt19937_64 rng(0xB1A4CE071ULL);
    std::uniform_int_distribution<std::size_t> level_count_dist(0, 25);
    std::uniform_real_distribution<double> price_dist(0.0001, 250000.0);
    std::uniform_real_distribution<double> qty_dist(0.00001, 5000.0);
    std::uniform_int_distribution<std::int64_t> ts_dist(kMinEpochMs, kMaxEpochMs);
    std::bernoulli_distribution coin(0.5);

    for (int iter = 0; iter < 500; ++iter) {
        std::uint64_t update_id = (iter == 0) ? 1ULL
                                : (iter == 1) ? std::numeric_limits<std::uint64_t>::max()
                                              : rng();
        if (update_id == 0ULL) {
            update_id = 1ULL;
        }
        const std::size_t bid_count = level_count_dist(rng);
        const std::size_t ask_count = level_count_dist(rng);

        json payload;
        payload["lastUpdateId"] = update_id;

        std::optional<std::int64_t> expected_e;
        std::optional<std::int64_t> expected_t;
        if (coin(rng)) {
            expected_e = ts_dist(rng);
            payload["E"] = *expected_e;
        }
        if (coin(rng)) {
            expected_t = ts_dist(rng);
            payload["T"] = *expected_t;
        }

        std::vector<QuantXCore::data::DepthLevel> expected_bids;
        std::vector<QuantXCore::data::DepthLevel> expected_asks;
        expected_bids.reserve(bid_count);
        expected_asks.reserve(ask_count);

        json bids_json = json::array();
        for (std::size_t i = 0; i < bid_count; ++i) {
            const double p = price_dist(rng);
            const double q = qty_dist(rng);
            expected_bids.push_back({p, q});
            bids_json.push_back(json::array({format_double_exact(p), format_double_exact(q)}));
        }

        json asks_json = json::array();
        for (std::size_t i = 0; i < ask_count; ++i) {
            const double p = price_dist(rng);
            const double q = qty_dist(rng);
            expected_asks.push_back({p, q});
            asks_json.push_back(json::array({format_double_exact(p), format_double_exact(q)}));
        }

        payload["bids"] = std::move(bids_json);
        payload["asks"] = std::move(asks_json);

        const std::string raw = payload.dump();
        const std::optional<std::int64_t> recv_ms =
            coin(rng) ? std::optional<std::int64_t>(ts_dist(rng)) : std::nullopt;
        const std::string sym = coin(rng) ? "BTCUSDT" : "";

        const auto res1 = parse_depth_snapshot_json(raw, sym, recv_ms);
        const auto res2 = parse_depth_snapshot_json(raw, sym, recv_ms);

        ASSERT_TRUE(res1.ok()) << "Iteration " << iter << ": " << res1.error().message;
        ASSERT_TRUE(res2.ok());

        const auto& snap = res1.value();
        EXPECT_EQ(snap.last_update_id, update_id);
        EXPECT_EQ(snap.event_time_ms, expected_e);
        EXPECT_EQ(snap.transaction_time_ms, expected_t);
        EXPECT_EQ(snap.received_time_ms, recv_ms);
        EXPECT_EQ(snap.symbol, sym);
        EXPECT_EQ(snap.bids, expected_bids);
        EXPECT_EQ(snap.asks, expected_asks);
        expect_snapshot_invariants(snap);

        // Determinism check
        EXPECT_EQ(res2.value().last_update_id, snap.last_update_id);
        EXPECT_EQ(res2.value().bids, snap.bids);
        EXPECT_EQ(res2.value().asks, snap.asks);
        EXPECT_EQ(res2.value().event_time_ms, snap.event_time_ms);
        EXPECT_EQ(res2.value().transaction_time_ms, snap.transaction_time_ms);
        EXPECT_EQ(res2.value().received_time_ms, snap.received_time_ms);
        EXPECT_EQ(res2.value().symbol, snap.symbol);
    }
}

TEST(BinanceRestSnapshotParserPropertyTest, AnySingleCorruptionRejectsAtomically) {
    std::mt19937_64 rng(0xC0440971ULL);
    std::uniform_int_distribution<std::size_t> level_count_dist(1, 15);
    std::uniform_real_distribution<double> price_dist(1.0, 100000.0);
    std::uniform_real_distribution<double> qty_dist(0.001, 100.0);
    std::uniform_int_distribution<int> corruption_kind_dist(0, 11);

    const std::array<std::string_view, 12> malformed_numbers = {
        "NaN", "-NaN", "inf", "-inf", "Infinity", "", "12.3x", "+5.0", "1e400", "1e-400", "0x1p4", " 1.0",
    };
    const std::array<std::string_view, 4> non_positive_numbers = {
        "0", "0.0", "-0.0", "-1.25",
    };

    for (int iter = 0; iter < 400; ++iter) {
        const std::size_t bid_count = level_count_dist(rng);
        const std::size_t ask_count = level_count_dist(rng);

        json payload;
        payload["lastUpdateId"] = static_cast<std::uint64_t>(iter + 1);
        payload["E"] = kValidReceivedMs - 10;
        payload["T"] = kValidReceivedMs - 20;
        payload["bids"] = json::array();
        payload["asks"] = json::array();

        for (std::size_t i = 0; i < bid_count; ++i) {
            payload["bids"].push_back(
                json::array({format_double_exact(price_dist(rng)), format_double_exact(qty_dist(rng))}));
        }
        for (std::size_t i = 0; i < ask_count; ++i) {
            payload["asks"].push_back(
                json::array({format_double_exact(price_dist(rng)), format_double_exact(qty_dist(rng))}));
        }

        const int kind = corruption_kind_dist(rng);
        std::string raw;
        RestErrorCode expected_code = RestErrorCode::ValidationError;
        std::optional<std::string> expected_field = std::nullopt;

        switch (kind) {
            case 0: {
                // Corrupt a random bid price to a malformed / non-finite / overflowing numeric string
                const std::size_t idx = rng() % bid_count;
                payload["bids"][idx][0] = std::string(malformed_numbers[rng() % malformed_numbers.size()]);
                expected_code = RestErrorCode::NumericParseError;
                expected_field = "bids[" + std::to_string(idx) + "][0]";
                raw = payload.dump();
                break;
            }
            case 1: {
                // Corrupt a random ask quantity to a malformed / non-finite / overflowing numeric string
                const std::size_t idx = rng() % ask_count;
                payload["asks"][idx][1] = std::string(malformed_numbers[rng() % malformed_numbers.size()]);
                expected_code = RestErrorCode::NumericParseError;
                expected_field = "asks[" + std::to_string(idx) + "][1]";
                raw = payload.dump();
                break;
            }
            case 2: {
                // Corrupt a random bid or ask price to zero or negative
                const bool use_bid = (rng() % 2) == 0;
                const char* side = use_bid ? "bids" : "asks";
                const std::size_t idx = rng() % (use_bid ? bid_count : ask_count);
                payload[side][idx][0] = std::string(non_positive_numbers[rng() % non_positive_numbers.size()]);
                expected_code = RestErrorCode::ValidationError;
                expected_field = std::string(side) + "[" + std::to_string(idx) + "][0]";
                raw = payload.dump();
                break;
            }
            case 3: {
                // Corrupt a random bid or ask quantity to zero or negative
                const bool use_bid = (rng() % 2) == 0;
                const char* side = use_bid ? "bids" : "asks";
                const std::size_t idx = rng() % (use_bid ? bid_count : ask_count);
                payload[side][idx][1] = std::string(non_positive_numbers[rng() % non_positive_numbers.size()]);
                expected_code = RestErrorCode::ValidationError;
                expected_field = std::string(side) + "[" + std::to_string(idx) + "][1]";
                raw = payload.dump();
                break;
            }
            case 4: {
                // Corrupt a random level to wrong JSON type (raw double instead of string)
                const std::size_t idx = rng() % bid_count;
                payload["bids"][idx][0] = 43000.5;
                expected_code = RestErrorCode::SchemaError;
                expected_field = "bids[" + std::to_string(idx) + "][0]";
                raw = payload.dump();
                break;
            }
            case 5: {
                // Corrupt a random level to wrong arity (1 or 3 elements)
                const std::size_t idx = rng() % ask_count;
                if ((rng() % 2) == 0) {
                    payload["asks"][idx] = json::array({"43001.0"});
                } else {
                    payload["asks"][idx] = json::array({"43001.0", "1.0", "2.0"});
                }
                expected_code = RestErrorCode::SchemaError;
                expected_field = "asks[" + std::to_string(idx) + "]";
                raw = payload.dump();
                break;
            }
            case 6: {
                // Zero or negative lastUpdateId
                payload["lastUpdateId"] =
                    (rng() % 2 == 0) ? 0LL : -static_cast<std::int64_t>((rng() % 1000) + 1);
                expected_code = RestErrorCode::ValidationError;
                expected_field = "lastUpdateId";
                raw = payload.dump();
                break;
            }
            case 7: {
                // Non-integer lastUpdateId
                payload["lastUpdateId"] = "12345";
                expected_code = RestErrorCode::SchemaError;
                expected_field = "lastUpdateId";
                raw = payload.dump();
                break;
            }
            case 8: {
                // Out-of-bounds E or T timestamp
                const char* field = (rng() % 2 == 0) ? "E" : "T";
                payload[field] = (rng() % 2 == 0) ? 1'700'000'000LL : (kMaxEpochMs + 1);
                expected_code = RestErrorCode::ValidationError;
                expected_field = field;
                raw = payload.dump();
                break;
            }
            case 9: {
                // Drop a required top-level field
                constexpr std::array<const char*, 3> req_fields = {"lastUpdateId", "bids", "asks"};
                const char* missing_field = req_fields[rng() % req_fields.size()];
                payload.erase(missing_field);
                expected_code = RestErrorCode::SchemaError;
                expected_field = missing_field;
                raw = payload.dump();
                break;
            }
            case 10: {
                // Append trailing non-JSON text
                raw = payload.dump() + " trailing";
                expected_code = RestErrorCode::JsonParseError;
                expected_field = std::nullopt;
                break;
            }
            case 11:
            default: {
                // Truncate the serialized JSON at a random non-empty prefix
                raw = payload.dump();
                const std::size_t cut = 1 + (rng() % (raw.size() - 1));
                raw.resize(cut);
                expected_code = RestErrorCode::JsonParseError;
                expected_field = std::nullopt;
                break;
            }
        }

        const auto res = parse_depth_snapshot_json(raw, "BTCUSDT", kValidReceivedMs);
        ASSERT_TRUE(res.has_error()) << "Iteration " << iter << " (kind=" << kind << ") unexpectedly succeeded";
        EXPECT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, expected_code)
            << "Iteration " << iter << " (kind=" << kind << "): " << res.error().message;
        EXPECT_EQ(res.error().field, expected_field)
            << "Iteration " << iter << " (kind=" << kind << "): " << res.error().message;
        EXPECT_FALSE(res.error().message.empty());
        EXPECT_THROW((void)res.value(), std::bad_variant_access);
    }
}

TEST(BinanceRestSnapshotParserPropertyTest, ValidParsedSnapshotsAlwaysSatisfyOrderBookSyncValidation) {
    std::mt19937_64 rng(0x5A170071ULL);
    std::uniform_int_distribution<std::size_t> level_count_dist(1, 10);
    std::uniform_real_distribution<double> bid_price_dist(10000.0, 40000.0);
    std::uniform_real_distribution<double> ask_price_dist(40001.0, 80000.0);
    std::uniform_real_distribution<double> qty_dist(0.01, 50.0);

    for (int iter = 0; iter < 100; ++iter) {
        const std::uint64_t snapshot_id = static_cast<std::uint64_t>(1000 + iter * 10);
        json payload;
        payload["lastUpdateId"] = snapshot_id;
        payload["bids"] = json::array();
        payload["asks"] = json::array();

        const std::size_t bid_count = level_count_dist(rng);
        const std::size_t ask_count = level_count_dist(rng);
        for (std::size_t i = 0; i < bid_count; ++i) {
            payload["bids"].push_back(
                json::array({format_double_exact(bid_price_dist(rng)), format_double_exact(qty_dist(rng))}));
        }
        for (std::size_t i = 0; i < ask_count; ++i) {
            payload["asks"].push_back(
                json::array({format_double_exact(ask_price_dist(rng)), format_double_exact(qty_dist(rng))}));
        }

        const auto parsed = parse_depth_snapshot_json(payload.dump(), "BTCUSDT", kValidReceivedMs);
        ASSERT_TRUE(parsed.ok()) << parsed.error().message;

        QuantXCore::data::OrderBook book;
        QuantXCore::data::OrderBookSync sync("BTCUSDT", QuantXCore::config::MarketType::Spot, book);
        QuantXCore::data::DepthEvent bridge;
        bridge.symbol = "BTCUSDT";
        bridge.first_update_id = snapshot_id + 1;
        bridge.final_update_id = snapshot_id + 1;
        ASSERT_EQ(sync.process_depth_event(bridge), QuantXCore::data::SyncResult::Buffered);

        const auto sync_res = sync.apply_snapshot(parsed.value());
        EXPECT_NE(sync_res, QuantXCore::data::SyncResult::InvalidSnapshot);
        EXPECT_EQ(sync_res, QuantXCore::data::SyncResult::Applied);
        EXPECT_TRUE(sync.is_in_sync());
    }
}
