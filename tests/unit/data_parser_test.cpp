#include "QuantXCore/data/MarketTick.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace QuantXCore::data {
namespace {

constexpr std::uint64_t kMinEpochMs = 1'000'000'000'000ULL;
constexpr std::uint64_t kMaxEpochMs = 4'102'444'800'000ULL;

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

void expect_valid_tick_invariants(const MarketTick& tick) {
    EXPECT_TRUE(std::isfinite(tick.price));
    EXPECT_FALSE(std::signbit(tick.price));
    EXPECT_GT(tick.price, 0.0);
    EXPECT_TRUE(std::isfinite(tick.volume));
    EXPECT_FALSE(std::signbit(tick.volume));
    EXPECT_GT(tick.volume, 0.0);
    EXPECT_GE(tick.timestamp, kMinEpochMs);
    EXPECT_LE(tick.timestamp, kMaxEpochMs);
    if (!tick.symbol.empty()) {
        EXPECT_TRUE(is_printable_non_ws_ascii(tick.symbol));
    }
}

void expect_tick_eq(const MarketTick& a, const MarketTick& b) {
    EXPECT_DOUBLE_EQ(a.price, b.price);
    EXPECT_EQ(std::signbit(a.price), std::signbit(b.price));
    EXPECT_DOUBLE_EQ(a.volume, b.volume);
    EXPECT_EQ(std::signbit(a.volume), std::signbit(b.volume));
    EXPECT_EQ(a.timestamp, b.timestamp);
    EXPECT_EQ(a.isBuyerMaker, b.isBuyerMaker);
    EXPECT_EQ(a.trade_id, b.trade_id);
    EXPECT_EQ(a.symbol, b.symbol);
}

} // namespace

class ParserTest : public ::testing::Test {
protected:
    void SetUp() override {}
    void TearDown() override {}
};

// Test 1: Null / Empty payload
TEST_F(ParserTest, HandlesEmptyOrNullPayload) {
    EXPECT_FALSE(parse_binance_tick("").has_value());
    EXPECT_FALSE(parse_binance_tick("   ").has_value());
}

// Test 2: Invalid JSON format and non-object JSON roots
TEST_F(ParserTest, HandlesInvalidJsonFormatAndNonObjectRoots) {
    EXPECT_FALSE(parse_binance_tick("not a json").has_value());
    EXPECT_FALSE(parse_binance_tick("{invalid_json:").has_value());
    EXPECT_FALSE(parse_binance_tick("{'p': '100'}").has_value());
    EXPECT_FALSE(parse_binance_tick("null").has_value());
    EXPECT_FALSE(parse_binance_tick("[]").has_value());
    EXPECT_FALSE(parse_binance_tick("123").has_value());
    EXPECT_FALSE(parse_binance_tick("true").has_value());
    EXPECT_FALSE(parse_binance_tick(R"("aggTrade")").has_value());
    EXPECT_FALSE(parse_binance_tick(
        R"({"p":"50000.5","q":"0.1","T":1700000000000,"m":true} trailing)").has_value());
}

// Test 3: Missing mandatory fields
TEST_F(ParserTest, HandlesMissingMandatoryFields) {
    // Missing 'p'
    EXPECT_FALSE(parse_binance_tick(R"({"q":"0.1","T":1700000000000,"m":true})").has_value());
    // Missing 'q'
    EXPECT_FALSE(parse_binance_tick(R"({"p":"50000.5","T":1700000000000,"m":true})").has_value());
    // Missing 'T'
    EXPECT_FALSE(parse_binance_tick(R"({"p":"50000.5","q":"0.1","m":true})").has_value());
    // Missing 'm'
    EXPECT_FALSE(parse_binance_tick(R"({"p":"50000.5","q":"0.1","T":1700000000000})").has_value());
}

// Test 4: Valid payload (standard Binance Spot aggTrade stream structure)
TEST_F(ParserTest, ValidPayloadParsesCorrectly) {
    std::string_view json_payload = R"({
        "e": "aggTrade",
        "E": 1672531199100,
        "s": "BTCUSDT",
        "a": 12345,
        "p": "50000.50",
        "q": "0.125",
        "f": 100,
        "l": 105,
        "T": 1672531199000,
        "m": true,
        "M": true
    })";

    auto tick_opt = parse_binance_tick(json_payload);
    ASSERT_TRUE(tick_opt.has_value());

    const auto& tick = tick_opt.value();
    EXPECT_DOUBLE_EQ(tick.price, 50000.50);
    EXPECT_DOUBLE_EQ(tick.volume, 0.125);
    EXPECT_EQ(tick.timestamp, 1672531199000ULL);
    EXPECT_TRUE(tick.isBuyerMaker);
    EXPECT_EQ(tick.trade_id, 12345ULL);
    EXPECT_EQ(tick.symbol, "BTCUSDT");
}

// Test 5: Valid payload variant (compact / USD-M Futures with supplementary fields)
TEST_F(ParserTest, ValidPayload2AndFuturesSupplementaryFieldsParseCorrectly) {
    std::string_view json_payload = R"({
        "s": "ETHUSDT",
        "p": "1850.25",
        "q": "1.500",
        "T": 1672531200000,
        "m": false,
        "a": 99999
    })";

    auto tick_opt = parse_binance_tick(json_payload);
    ASSERT_TRUE(tick_opt.has_value());

    const auto& tick = tick_opt.value();
    EXPECT_DOUBLE_EQ(tick.price, 1850.25);
    EXPECT_DOUBLE_EQ(tick.volume, 1.500);
    EXPECT_EQ(tick.timestamp, 1672531200000ULL);
    EXPECT_FALSE(tick.isBuyerMaker);
    EXPECT_EQ(tick.trade_id, 99999ULL);
    EXPECT_EQ(tick.symbol, "ETHUSDT");

    // USD-M Futures aggTrade with nq, st, delivery symbol, and extra unknown keys.
    std::string_view futures_payload = R"({
        "e": "aggTrade",
        "E": 1700000000100,
        "s": "BTCUSDT_260925",
        "a": 555,
        "p": "50100.0",
        "q": "0.25",
        "nq": "0.20",
        "st": 1,
        "f": 500,
        "l": 500,
        "T": 1700000000099,
        "m": true,
        "extra_field": {"nested": [1, 2, 3]}
    })";
    auto fut_opt = parse_binance_tick(futures_payload);
    ASSERT_TRUE(fut_opt.has_value());
    EXPECT_EQ(fut_opt->symbol, "BTCUSDT_260925");
    EXPECT_EQ(fut_opt->trade_id, 555ULL);
    EXPECT_DOUBLE_EQ(fut_opt->price, 50100.0);
    EXPECT_DOUBLE_EQ(fut_opt->volume, 0.25);
}

// Test 6: Malformed field data types
TEST_F(ParserTest, HandlesMalformedFieldDataTypes) {
    // 'p' is not a string
    EXPECT_FALSE(parse_binance_tick(R"({"p":50000.5,"q":"0.1","T":1700000000000,"m":true})").has_value());
    // 'q' is not a string
    EXPECT_FALSE(parse_binance_tick(R"({"p":"50000.5","q":0.1,"T":1700000000000,"m":true})").has_value());
    // 'T' is string instead of int
    EXPECT_FALSE(parse_binance_tick(R"({"p":"50000.5","q":"0.1","T":"1700000000000","m":true})").has_value());
    // 'm' is string instead of bool
    EXPECT_FALSE(parse_binance_tick(R"({"p":"50000.5","q":"0.1","T":1700000000000,"m":"true"})").has_value());
}

// Test 7: Unparsable, non-finite, zero, negative, and negative-zero double values
TEST_F(ParserTest, RejectsInvalidNonFiniteZeroAndNegativeDecimals) {
    const std::vector<std::string> bad_decimals = {
        "", "abc", "xyz", "50000.5foo", "0", "0.0", "0.00000000",
        "-0", "-0.0", "-50000.0", "-0.1", "+100.0", " 100.0", "100.0 ",
        "0x1p10", "nan", "NaN", "-nan", "inf", "INF", "-inf", "infinity",
        "-infinity", "1e9999", "1e-9999",
    };
    for (const auto& bad : bad_decimals) {
        const std::string p_bad =
            R"({"p":")" + bad + R"(","q":"0.1","T":1700000000000,"m":true})";
        EXPECT_FALSE(parse_binance_tick(p_bad).has_value()) << "p=" << bad;

        const std::string q_bad =
            R"({"p":"50000.5","q":")" + bad + R"(","T":1700000000000,"m":true})";
        EXPECT_FALSE(parse_binance_tick(q_bad).has_value()) << "q=" << bad;
    }
}

// Test 8: Optional fields missing (symbol and trade_id)
TEST_F(ParserTest, OptionalFieldsHandledGracefully) {
    std::string_view json_payload = R"({
        "p": "100.0",
        "q": "0.125",
        "T": 1700000000000,
        "m": true
    })";

    auto tick_opt = parse_binance_tick(json_payload);
    ASSERT_TRUE(tick_opt.has_value());

    const auto& tick = tick_opt.value();
    EXPECT_DOUBLE_EQ(tick.price, 100.0);
    EXPECT_DOUBLE_EQ(tick.volume, 0.125);
    EXPECT_EQ(tick.timestamp, 1700000000000ULL);
    EXPECT_TRUE(tick.isBuyerMaker);
    EXPECT_EQ(tick.trade_id, 0ULL);
    EXPECT_TRUE(tick.symbol.empty());
}

// Test 9: Edge cases - very large numeric values and max bounds
TEST_F(ParserTest, VeryLargeNumbersAndBoundsParsedCorrectly) {
    std::string_view json_payload = R"({
        "p": "123456789.987654321",
        "q": "9999999.999",
        "T": 4102444800000,
        "a": 18446744073709551615,
        "f": 18446744073709551615,
        "l": 18446744073709551615,
        "m": false
    })";

    auto tick_opt = parse_binance_tick(json_payload);
    ASSERT_TRUE(tick_opt.has_value());
    const auto& tick = tick_opt.value();
    EXPECT_DOUBLE_EQ(tick.price, 123456789.987654321);
    EXPECT_DOUBLE_EQ(tick.volume, 9999999.999);
    EXPECT_EQ(tick.timestamp, kMaxEpochMs);
    EXPECT_EQ(tick.trade_id, std::numeric_limits<std::uint64_t>::max());

    // Exact minimum valid epoch ms timestamp.
    auto min_ts_opt = parse_binance_tick(
        R"({"p":"100.0","q":"1.0","T":1000000000000,"m":true})");
    ASSERT_TRUE(min_ts_opt.has_value());
    EXPECT_EQ(min_ts_opt->timestamp, kMinEpochMs);
}

// Test 10: Scientific notation double strings
TEST_F(ParserTest, ScientificNotationParsedCorrectly) {
    std::string_view json_payload = R"({
        "p": "1.23e4",
        "q": "5.67e8",
        "T": 1700000000000,
        "m": true
    })";

    auto tick_opt = parse_binance_tick(json_payload);
    ASSERT_TRUE(tick_opt.has_value());
    const auto& tick = tick_opt.value();
    EXPECT_DOUBLE_EQ(tick.price, 12300.0);
    EXPECT_DOUBLE_EQ(tick.volume, 567000000.0);
}

// Test 11: Timestamp negative wraparound, floats, overflow, and unit mismatches
TEST_F(ParserTest, RejectsInvalidTimestampsAndWrongUnits) {
    const std::vector<std::string> bad_ts = {
        "-1",
        "-9223372036854775808",
        "0",
        "123",
        "1700000000",           // Unix seconds
        "999999999999",         // kMinEpochMs - 1
        "4102444800001",        // kMaxEpochMs + 1
        "1700000000100000",     // Unix microseconds
        "1700000000100000000",  // Unix nanoseconds
        "9223372036854775807",  // INT64_MAX
        "18446744073709551614", // UINT64_MAX - 1
        "18446744073709551616", // 2^64 (float)
        "1700000000000.5",
        "true",
        "null",
        R"("1700000000000")",
    };
    for (const auto& ts : bad_ts) {
        const std::string bad_T =
            R"({"p":"50000.0","q":"1.0","T":)" + ts + R"(,"m":true})";
        EXPECT_FALSE(parse_binance_tick(bad_T).has_value()) << "T=" << ts;

        const std::string bad_E =
            R"({"E":)" + ts + R"(,"p":"50000.0","q":"1.0","T":1700000000000,"m":true})";
        EXPECT_FALSE(parse_binance_tick(bad_E).has_value()) << "E=" << ts;
    }
}

// Test 12: Trade ID negative wraparound, float truncation/UB, bad types, and reversed f/l
TEST_F(ParserTest, RejectsInvalidTradeIdsAndReversedTradeIdRange) {
    const std::vector<std::string> bad_ids = {
        "-1",
        "-5.5",
        "12.75",
        "18446744073709551616",
        R"("123")",
        "true",
        "null",
        "[]",
    };
    for (const auto& id : bad_ids) {
        const std::string bad_a =
            R"({"p":"50000.0","q":"1.0","T":1700000000000,"m":true,"a":)" + id + "}";
        EXPECT_FALSE(parse_binance_tick(bad_a).has_value()) << "a=" << id;

        const std::string bad_f =
            R"({"p":"50000.0","q":"1.0","T":1700000000000,"m":true,"f":)" + id + R"(,"l":10})";
        EXPECT_FALSE(parse_binance_tick(bad_f).has_value()) << "f=" << id;

        const std::string bad_l =
            R"({"p":"50000.0","q":"1.0","T":1700000000000,"m":true,"f":1,"l":)" + id + "}";
        EXPECT_FALSE(parse_binance_tick(bad_l).has_value()) << "l=" << id;
    }

    // Reversed f > l range must be rejected.
    EXPECT_FALSE(parse_binance_tick(
        R"({"p":"50000.0","q":"1.0","T":1700000000000,"m":true,"f":105,"l":104})").has_value());
}

// Test 13: Invalid optional symbol and wrong event type
TEST_F(ParserTest, RejectsInvalidOptionalSymbolAndWrongEventType) {
    // Wrong event types (including raw @trade stream, which carries p/q/T/m but is not aggTrade).
    EXPECT_FALSE(parse_binance_tick(
        R"({"e":"trade","E":1700000000100,"s":"BTCUSDT","t":123,"p":"50000.0","q":"1.0","T":1700000000000,"m":true})").has_value());
    EXPECT_FALSE(parse_binance_tick(
        R"({"e":"depthUpdate","p":"50000.0","q":"1.0","T":1700000000000,"m":true})").has_value());
    EXPECT_FALSE(parse_binance_tick(
        R"({"e":"AGGTRADE","p":"50000.0","q":"1.0","T":1700000000000,"m":true})").has_value());
    EXPECT_FALSE(parse_binance_tick(
        R"({"e":123,"p":"50000.0","q":"1.0","T":1700000000000,"m":true})").has_value());
    EXPECT_FALSE(parse_binance_tick(
        R"({"e":null,"p":"50000.0","q":"1.0","T":1700000000000,"m":true})").has_value());

    // Malformed optional 's' must reject instead of silently falling back to empty string.
    const std::vector<std::string> bad_symbols = {
        R"("")",
        R"("   ")",
        R"(" BTCUSDT")",
        R"("BTCUSDT ")",
        R"("BTC USDT")",
        R"("BTC\nUSDT")",
        R"("BTC\u0000USDT")",
        R"("\u007f")",
        "\"\xC3\xA9\"",
        "123",
        "null",
        "true",
    };
    for (const auto& sym : bad_symbols) {
        const std::string payload =
            R"({"p":"50000.0","q":"1.0","T":1700000000000,"m":true,"s":)" + sym + "}";
        EXPECT_FALSE(parse_binance_tick(payload).has_value()) << "s=" << sym;
    }
}

TEST(DataParserPropertyTest, RoundtripAndSupplementaryFieldInvariance) {
    std::mt19937_64 rng(0xDA7A032026000001ULL);
    const std::array<std::string, 5> symbols = {
        "BTCUSDT", "ETHUSDT", "BNBBTC", "BTCUSDT_260925", "1000PEPEUSDT"};
    std::uniform_int_distribution<std::size_t> sym_dist(0, symbols.size() - 1);
    std::uniform_int_distribution<std::uint64_t> ts_dist(kMinEpochMs, kMaxEpochMs);
    std::uniform_int_distribution<std::uint64_t> id_dist(0ULL, std::numeric_limits<std::uint64_t>::max());
    std::uniform_real_distribution<double> price_dist(0.0001, 250'000.0);
    std::uniform_real_distribution<double> qty_dist(0.000001, 500.0);
    std::uniform_int_distribution<int> coin(0, 1);

    for (int iter = 0; iter < 300; ++iter) {
        SCOPED_TRACE(iter);
        const double price = price_dist(rng);
        const double qty = qty_dist(rng);
        const std::uint64_t trade_ms = ts_dist(rng);
        const bool buyer_maker = (coin(rng) == 1);
        const bool has_symbol = (coin(rng) == 1);
        const bool has_trade_id = (coin(rng) == 1);
        const bool has_event_type = (coin(rng) == 1);
        const std::string sym = has_symbol ? symbols[sym_dist(rng)] : std::string{};
        const std::uint64_t trade_id = has_trade_id ? id_dist(rng) : 0ULL;

        nlohmann::json payload = {
            {"p", format_double_exact(price)},
            {"q", format_double_exact(qty)},
            {"T", trade_ms},
            {"m", buyer_maker},
        };
        if (has_event_type) payload["e"] = "aggTrade";
        if (coin(rng) == 1) payload["E"] = ts_dist(rng);
        if (has_symbol) payload["s"] = sym;
        if (has_trade_id) payload["a"] = trade_id;
        if (coin(rng) == 1) {
            std::uint64_t f = id_dist(rng);
            std::uint64_t l = id_dist(rng);
            if (f > l) std::swap(f, l);
            payload["f"] = f;
            payload["l"] = l;
        }

        const std::string serialized = payload.dump();
        const auto parsed = parse_binance_tick(serialized);
        ASSERT_TRUE(parsed.has_value());
        expect_valid_tick_invariants(*parsed);
        EXPECT_DOUBLE_EQ(parsed->price, price);
        EXPECT_DOUBLE_EQ(parsed->volume, qty);
        EXPECT_EQ(parsed->timestamp, trade_ms);
        EXPECT_EQ(parsed->isBuyerMaker, buyer_maker);
        EXPECT_EQ(parsed->trade_id, trade_id);
        EXPECT_EQ(parsed->symbol, sym);

        // Metamorphic: adding Spot/Futures supplementary fields produces identical MarketTick.
        nlohmann::json with_extra = payload;
        with_extra["M"] = true;
        with_extra["nq"] = "0.10";
        with_extra["st"] = 1;
        with_extra["extra"] = iter;
        const auto parsed_extra = parse_binance_tick(with_extra.dump());
        ASSERT_TRUE(parsed_extra.has_value());
        expect_tick_eq(*parsed_extra, *parsed);
    }
}

TEST(DataParserPropertyTest, MixedStructureAwareFuzzingEnforcesAllPostconditions) {
    std::mt19937_64 rng(0xDA7A032026000002ULL);

    struct Picked {
        nlohmann::json value;
        bool valid{false};
        std::uint64_t uint_val{0};
    };

    const std::vector<nlohmann::json> valid_pos = {"0.001", "50000.25", "1.2e3"};
    const std::vector<nlohmann::json> bad_dec = {
        "", "0", "0.0", "-0", "-0.0", "-5.0", "nan", "inf", "-inf",
        "1e9999", "1e-9999", " 1.0", "+1.0", 123.4, nullptr};
    const std::vector<nlohmann::json> valid_ts = {kMinEpochMs, 1'700'000'000'000ULL, kMaxEpochMs};
    const std::vector<nlohmann::json> bad_ts = {
        -1, 0, 1'700'000'000LL, kMinEpochMs - 1ULL, kMaxEpochMs + 1ULL,
        1'700'000'000'100'000ULL, std::numeric_limits<std::uint64_t>::max(),
        1.5, "1700000000000", true, nullptr};
    const std::vector<std::uint64_t> valid_ids = {0ULL, 42ULL, 100ULL, std::numeric_limits<std::uint64_t>::max()};
    const std::vector<nlohmann::json> bad_ids = {
        -1, -5.5, 12.75, "42", true, nullptr, nlohmann::json::parse("18446744073709551616")};
    const std::vector<nlohmann::json> valid_syms = {"BTCUSDT", "ETHUSDT", "BTCUSDT_260925"};
    const std::vector<nlohmann::json> bad_syms = {
        "", "   ", "BTC USDT", "BTC\nUSDT", "\x7F", "\xC3\xA9", 99, nullptr};

    auto pick_json = [&](const std::vector<nlohmann::json>& good,
                         const std::vector<nlohmann::json>& bad,
                         int bad_pct) -> Picked {
        std::uniform_int_distribution<int> pct(0, 99);
        const bool choose_bad = pct(rng) < bad_pct;
        const auto& pool = choose_bad ? bad : good;
        std::uniform_int_distribution<std::size_t> idx(0, pool.size() - 1);
        return {pool[idx(rng)], !choose_bad, 0};
    };

    auto pick_id = [&](int bad_pct) -> Picked {
        std::uniform_int_distribution<int> pct(0, 99);
        if (pct(rng) < bad_pct) {
            std::uniform_int_distribution<std::size_t> idx(0, bad_ids.size() - 1);
            return {bad_ids[idx(rng)], false, 0};
        }
        std::uniform_int_distribution<std::size_t> idx(0, valid_ids.size() - 1);
        const std::uint64_t v = valid_ids[idx(rng)];
        return {nlohmann::json(v), true, v};
    };

    std::uniform_int_distribution<int> coin(0, 1);

    int accepted = 0;
    int rejected = 0;
    int bad_E_trials = 0;
    int bad_fl_trials = 0;
    for (int i = 0; i < 600; ++i) {
        SCOPED_TRACE(i);
        const int bad_pct = (i % 3 == 0) ? 0 : 15;
        const auto p = pick_json(valid_pos, bad_dec, bad_pct);
        const auto q = pick_json(valid_pos, bad_dec, bad_pct);
        const auto T = pick_json(valid_ts, bad_ts, bad_pct);
        const bool m_valid = (i % 23 != 0);

        nlohmann::json payload = {
            {"p", p.value},
            {"q", q.value},
            {"T", T.value},
            {"m", m_valid ? nlohmann::json(i % 2 == 0) : nlohmann::json("false")},
        };

        bool e_valid = true;
        bool E_valid = true;
        bool a_valid = true;
        bool s_valid = true;
        bool fl_valid = true;

        if (coin(rng) == 1) {
            e_valid = (i % 19 != 0);
            payload["e"] = e_valid ? nlohmann::json("aggTrade") : nlohmann::json("trade");
        }
        if (coin(rng) == 1) {
            const auto a = pick_id(bad_pct);
            payload["a"] = a.value;
            a_valid = a.valid;
        }
        if (coin(rng) == 1) {
            const auto s = pick_json(valid_syms, bad_syms, bad_pct);
            payload["s"] = s.value;
            s_valid = s.valid;
        }
        if (coin(rng) == 1) {
            const auto E = pick_json(valid_ts, bad_ts, bad_pct);
            payload["E"] = E.value;
            E_valid = E.valid;
            if (!E.valid) ++bad_E_trials;
        }

        const bool has_f = (coin(rng) == 1);
        const bool has_l = (coin(rng) == 1);
        Picked f{};
        Picked l{};
        if (has_f) {
            f = pick_id(bad_pct);
            payload["f"] = f.value;
            fl_valid = fl_valid && f.valid;
        }
        if (has_l) {
            l = pick_id(bad_pct);
            payload["l"] = l.value;
            fl_valid = fl_valid && l.valid;
        }
        if (has_f && has_l && f.valid && l.valid && f.uint_val > l.uint_val) {
            fl_valid = false;
        }
        if (!fl_valid) ++bad_fl_trials;

        const bool expected_valid = p.valid && q.valid && T.valid && m_valid &&
                                    e_valid && E_valid && a_valid && s_valid && fl_valid;

        const std::string raw = payload.dump();
        const auto r1 = parse_binance_tick(raw);
        const auto r2 = parse_binance_tick(raw);
        EXPECT_EQ(r1.has_value(), expected_valid);
        ASSERT_EQ(r1.has_value(), r2.has_value());
        if (r1.has_value()) {
            ++accepted;
            expect_tick_eq(*r1, *r2);
            expect_valid_tick_invariants(*r1);
        } else {
            ++rejected;
        }
    }

    EXPECT_GT(accepted, 0);
    EXPECT_GT(rejected, 0);
    EXPECT_GT(bad_E_trials, 0);
    EXPECT_GT(bad_fl_trials, 0);
}

} // namespace QuantXCore::data
