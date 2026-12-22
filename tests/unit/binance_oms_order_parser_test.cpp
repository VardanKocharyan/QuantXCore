#include <array>
#include <charconv>
#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "QuantXCore/execution/BinanceOmsClient.hpp"

namespace {

using nlohmann::json;
using quantxcore::execution::OmsErrorCode;
using quantxcore::execution::OrderResponse;
using quantxcore::execution::parse_order_response;
using quantxcore::execution::parse_order_response_json;

json valid_minimal_order_json() {
    return {
        {"orderId", 42},
        {"status", "FILLED"},
        {"executedQty", "0.25000000"},
        {"clientOrderId", "qxc-order-001"},
        {"cummulativeQuoteQty", "10750.50000000"},
    };
}

std::string format_double_exact(double value) {
    std::array<char, 64> buf{};
    const auto [ptr, ec] =
        std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::general);
    EXPECT_EQ(ec, std::errc{});
    return std::string(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
}

double parse_double_oracle(std::string_view text) {
    double out = 0.0;
    const auto [ptr, ec] =
        std::from_chars(text.data(), text.data() + text.size(), out, std::chars_format::general);
    EXPECT_EQ(ec, std::errc{}) << "Oracle failed for: " << text;
    EXPECT_EQ(ptr, text.data() + text.size()) << "Oracle trailing chars for: " << text;
    return out;
}

void expect_default_parsed_fields(const OrderResponse& res) {
    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_TRUE(res.client_order_id.empty());
    EXPECT_TRUE(res.status.empty());
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
    EXPECT_FALSE(std::signbit(res.executed_qty));
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 0.0);
    EXPECT_FALSE(std::signbit(res.cumulative_quote_qty));
}

void expect_failure(const OrderResponse& res,
                    OmsErrorCode expected_code,
                    const std::optional<std::string>& expected_field,
                    std::string_view expected_raw) {
    expect_default_parsed_fields(res);
    EXPECT_EQ(res.raw_response, expected_raw);
    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, expected_code);
    EXPECT_EQ(res.error->field, expected_field);
    EXPECT_FALSE(res.error->message.empty());
    EXPECT_EQ(res.error->attempts, 0u);
    EXPECT_FALSE(res.error->http_status.has_value());
    EXPECT_FALSE(res.error->exchange_code.has_value());
    EXPECT_FALSE(res.error->http_category.has_value());
    EXPECT_FALSE(res.error->retry_after.has_value());
    EXPECT_FALSE(res.error->rate_limit.has_value());
}

class ScopedLocaleGuard {
public:
    ScopedLocaleGuard() : prev_cpp_locale_(std::locale()) {
        if (const char* current_c = std::setlocale(LC_ALL, nullptr); current_c != nullptr) {
            prev_c_locale_ = current_c;
        }
    }

    ~ScopedLocaleGuard() { restore(); }

    ScopedLocaleGuard(const ScopedLocaleGuard&) = delete;
    ScopedLocaleGuard& operator=(const ScopedLocaleGuard&) = delete;

    [[nodiscard]] bool try_activate_comma_decimal(const char* locale_name) {
        restore();
        try {
            const std::locale target(locale_name);
            if (std::setlocale(LC_ALL, locale_name) == nullptr) {
                return false;
            }
            c_locale_modified_ = true;

            std::locale::global(target);
            cpp_locale_modified_ = true;

            const auto* conv = std::localeconv();
            const char cpp_decimal =
                std::use_facet<std::numpunct<char>>(std::locale()).decimal_point();
            if (conv == nullptr || conv->decimal_point == nullptr ||
                std::string_view(conv->decimal_point) != "," || cpp_decimal != ',') {
                restore();
                return false;
            }

            activated_ = true;
            return true;
        } catch (...) {
            restore();
            return false;
        }
    }

    void restore() noexcept {
        if (cpp_locale_modified_) {
            try {
                std::locale::global(prev_cpp_locale_);
            } catch (...) {
            }
            cpp_locale_modified_ = false;
        }
        if (c_locale_modified_ && !prev_c_locale_.empty()) {
            std::setlocale(LC_ALL, prev_c_locale_.c_str());
            c_locale_modified_ = false;
        }
        activated_ = false;
    }

    [[nodiscard]] bool activated() const noexcept { return activated_; }

private:
    std::locale prev_cpp_locale_;
    std::string prev_c_locale_;
    bool c_locale_modified_{false};
    bool cpp_locale_modified_{false};
    bool activated_{false};
};

std::string generate_valid_decimal_string(std::mt19937_64& rng, int iter) {
    std::uniform_int_distribution<int> kind_dist(0, 6);
    const int kind = (iter < 7) ? iter : kind_dist(rng);

    switch (kind) {
        case 0: {
            // Genuine zero formats
            const std::array<const char*, 4> zeros = {"0", "0.0", "0.00000000", "0e0"};
            std::uniform_int_distribution<std::size_t> z_dist(0, zeros.size() - 1);
            return zeros[z_dist(rng)];
        }
        case 1: {
            // Small scientific-notation values (including subnormal and min normal boundaries)
            if (iter == 1) {
                return format_double_exact(std::numeric_limits<double>::denorm_min());
            }
            std::uniform_real_distribution<double> mantissa_dist(1.0, 9.999999);
            std::uniform_int_distribution<int> exp_dist(-300, -5);
            std::ostringstream oss;
            oss.imbue(std::locale::classic());
            oss << std::scientific << std::setprecision(6) << mantissa_dist(rng);
            std::string base = oss.str();
            const auto epos = base.find('e');
            if (epos != std::string::npos) {
                base.resize(epos);
            }
            return base + ((exp_dist(rng) % 2 == 0) ? "e" : "E") + std::to_string(exp_dist(rng));
        }
        case 2: {
            // Large finite quantities (including double::max)
            if (iter == 2) {
                return format_double_exact(std::numeric_limits<double>::max());
            }
            std::uniform_real_distribution<double> mantissa_dist(1.0, 9.999999);
            std::uniform_int_distribution<int> exp_dist(6, 300);
            std::ostringstream oss;
            oss.imbue(std::locale::classic());
            oss << std::fixed << std::setprecision(6) << mantissa_dist(rng);
            return oss.str() + "e" + std::to_string(exp_dist(rng));
        }
        case 3: {
            // Integer-like decimal strings
            std::uniform_int_distribution<std::uint64_t> int_dist(1, 100'000'000ULL);
            return std::to_string(int_dist(rng));
        }
        case 4: {
            // Fixed-point trailing-zero formats (Binance-style 8-decimal strings)
            std::uniform_real_distribution<double> val_dist(0.0, 1'000'000.0);
            std::uniform_int_distribution<int> prec_dist(2, 8);
            std::ostringstream oss;
            oss.imbue(std::locale::classic());
            oss << std::fixed << std::setprecision(prec_dist(rng)) << val_dist(rng);
            return oss.str() + "00";
        }
        case 5: {
            // Exact double::min normal boundary or typical trade quantity
            if (iter == 5) {
                return format_double_exact(std::numeric_limits<double>::min());
            }
            std::uniform_real_distribution<double> val_dist(1e-8, 500'000.0);
            return format_double_exact(val_dist(rng));
        }
        default: {
            // Standard decimal strings
            std::uniform_real_distribution<double> val_dist(0.0, 100'000.0);
            return format_double_exact(val_dist(rng));
        }
    }
}

std::int64_t generate_positive_order_id(std::mt19937_64& rng, int iter) {
    if (iter == 0) {
        return 1;
    }
    if (iter == 1) {
        return std::numeric_limits<std::int64_t>::max();
    }
    std::uniform_int_distribution<int> bucket_dist(0, 2);
    switch (bucket_dist(rng)) {
        case 0: {
            std::uniform_int_distribution<std::int64_t> small_dist(1, 10'000);
            return small_dist(rng);
        }
        case 1: {
            std::uniform_int_distribution<std::int64_t> mid_dist(10'001, 1'000'000'000LL);
            return mid_dist(rng);
        }
        default: {
            std::uniform_int_distribution<std::int64_t> large_dist(
                1'000'000'001LL, std::numeric_limits<std::int64_t>::max());
            return large_dist(rng);
        }
    }
}

} // namespace

TEST(BinanceOmsOrderParserTest, ParsesValidMinimalResponse) {
    const std::string raw = valid_minimal_order_json().dump();
    const auto res = parse_order_response_json(raw);

    ASSERT_TRUE(res.success) << (res.error.has_value() ? res.error->message : "");
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 42);
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_EQ(res.client_order_id, "qxc-order-001");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 10750.5);
    EXPECT_EQ(res.raw_response, raw);

    const auto obj_res = parse_order_response(valid_minimal_order_json());
    ASSERT_TRUE(obj_res.success);
    EXPECT_FALSE(obj_res.error.has_value());
    EXPECT_EQ(obj_res.order_id, 42);
    EXPECT_EQ(obj_res.status, "FILLED");
    EXPECT_EQ(obj_res.client_order_id, "qxc-order-001");
    EXPECT_DOUBLE_EQ(obj_res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(obj_res.cumulative_quote_qty, 10750.5);
    EXPECT_TRUE(obj_res.raw_response.empty());
}

TEST(BinanceOmsOrderParserTest, ParsesValidFullBinanceResponseAndPreservesRawVerbatim) {
    const std::string raw = R"(  {
        "symbol": "BTCUSDT",
        "orderId": 9223372036854775807,
        "orderListId": -1,
        "clientOrderId": "client order #123 ~!@#",
        "transactTime": 1700000000123,
        "price": "43000.00000000",
        "origQty": "0.50000000",
        "executedQty": "0.00000000",
        "cummulativeQuoteQty": "0",
        "status": "PARTIALLY_FILLED",
        "timeInForce": "GTC",
        "type": "LIMIT",
        "side": "BUY",
        "fills": [
            {"price": "43000.00", "qty": "0.25", "commission": "0.00025", "commissionAsset": "BTC"}
        ],
        "extraNull": null
    }  )";

    const auto res = parse_order_response_json(raw);
    ASSERT_TRUE(res.success) << (res.error.has_value() ? res.error->message : "");
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(res.client_order_id, "client order #123 ~!@#");
    EXPECT_EQ(res.status, "PARTIALLY_FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
    EXPECT_FALSE(std::signbit(res.executed_qty));
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 0.0);
    EXPECT_FALSE(std::signbit(res.cumulative_quote_qty));
    EXPECT_EQ(res.raw_response, raw);
}

TEST(BinanceOmsOrderParserTest, AcceptsNumericAndAsciiBoundaries) {
    const std::string max_double = format_double_exact(std::numeric_limits<double>::max());
    const std::string min_normal = format_double_exact(std::numeric_limits<double>::min());
    const std::string denorm_min = format_double_exact(std::numeric_limits<double>::denorm_min());

    {
        const json payload = {
            {"orderId", 1},
            {"status", "!~"},
            {"executedQty", min_normal},
            {"clientOrderId", " !~"},
            {"cummulativeQuoteQty", max_double},
        };
        const auto res = parse_order_response(payload);
        ASSERT_TRUE(res.success) << (res.error.has_value() ? res.error->message : "");
        EXPECT_EQ(res.order_id, 1);
        EXPECT_EQ(res.status, "!~");
        EXPECT_EQ(res.client_order_id, " !~");
        EXPECT_DOUBLE_EQ(res.executed_qty, std::numeric_limits<double>::min());
        EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, std::numeric_limits<double>::max());
    }
    {
        const json payload = {
            {"orderId", std::numeric_limits<std::int64_t>::max()},
            {"status", "NEW"},
            {"executedQty", denorm_min},
            {"clientOrderId", "cid"},
            {"cummulativeQuoteQty", "1e-8"},
        };
        const auto res = parse_order_response(payload);
        ASSERT_TRUE(res.success) << (res.error.has_value() ? res.error->message : "");
        EXPECT_EQ(res.order_id, std::numeric_limits<std::int64_t>::max());
        EXPECT_DOUBLE_EQ(res.executed_qty, std::numeric_limits<double>::denorm_min());
        EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 1e-8);
    }
}

TEST(BinanceOmsOrderParserTest, RejectsEmptyAndMalformedJsonPreservingRaw) {
    const std::array<std::string_view, 8> bad_payloads = {
        "",
        "   \t\n  ",
        "{",
        "not json at all",
        R"({"orderId":1,"status":"NEW","executedQty":"0","clientOrderId":"a","cummulativeQuoteQty":"0"} trailing)",
        R"({"orderId":NaN,"status":"NEW","executedQty":"0","clientOrderId":"a","cummulativeQuoteQty":"0"})",
        R"({"orderId":Infinity,"status":"NEW","executedQty":"0","clientOrderId":"a","cummulativeQuoteQty":"0"})",
        R"({"orderId":1e309,"status":"NEW","executedQty":"0","clientOrderId":"a","cummulativeQuoteQty":"0"})",
    };

    for (const auto raw : bad_payloads) {
        SCOPED_TRACE(std::string(raw));
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::JsonParseError, std::nullopt, raw);
    }
}

TEST(BinanceOmsOrderParserTest, RejectsNonObjectRootsPreservingRaw) {
    const std::array<json, 6> non_objects = {
        json::array(),
        json(123),
        json(45.67),
        json("hello"),
        json(true),
        json(nullptr),
    };

    for (const auto& root : non_objects) {
        const std::string raw = root.dump();
        SCOPED_TRACE(raw);

        const auto obj_res = parse_order_response(root);
        expect_failure(obj_res, OmsErrorCode::SchemaError, std::nullopt, "");

        const auto str_res = parse_order_response_json(raw);
        expect_failure(str_res, OmsErrorCode::SchemaError, std::nullopt, raw);
    }
}

TEST(BinanceOmsOrderParserTest, RejectsMissingRequiredFieldsAtomically) {
    const std::array<const char*, 5> required_fields = {
        "orderId",
        "status",
        "executedQty",
        "clientOrderId",
        "cummulativeQuoteQty",
    };

    for (const char* field : required_fields) {
        SCOPED_TRACE(field);
        json payload = valid_minimal_order_json();
        payload.erase(field);
        const std::string raw = payload.dump();

        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::SchemaError, std::string(field), raw);
    }
}

TEST(BinanceOmsOrderParserTest, ValidatesOrderIdTypeRangeAndPositivity) {
    const std::array<json, 8> wrong_types = {
        json("42"),
        json(42.5),
        json(42.0),
        json(true),
        json(false),
        json(nullptr),
        json::array({42}),
        json::object({{"id", 42}}),
    };
    for (const auto& bad_type : wrong_types) {
        json payload = valid_minimal_order_json();
        payload["orderId"] = bad_type;
        const std::string raw = payload.dump();
        SCOPED_TRACE(raw);
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::SchemaError, "orderId", raw);
    }

    // Numbers exceeding uint64_t or below int64_t, and float negative zero (-0.0),
    // parse as float in nlohmann::json -> SchemaError.
    const std::array<std::string_view, 3> json_float_cases = {
        R"({"orderId":18446744073709551616,"status":"NEW","executedQty":"0","clientOrderId":"cid","cummulativeQuoteQty":"0"})",
        R"({"orderId":-9223372036854775809,"status":"NEW","executedQty":"0","clientOrderId":"cid","cummulativeQuoteQty":"0"})",
        R"({"orderId":-0.0,"status":"NEW","executedQty":"0","clientOrderId":"cid","cummulativeQuoteQty":"0"})",
    };
    for (const auto raw : json_float_cases) {
        SCOPED_TRACE(std::string(raw));
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::SchemaError, "orderId", raw);
    }

    // Raw JSON integer negative zero (-0) parses as integer 0 -> ValidationError.
    {
        const std::string raw =
            R"({"orderId":-0,"status":"NEW","executedQty":"0","clientOrderId":"cid","cummulativeQuoteQty":"0"})";
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::ValidationError, "orderId", raw);
    }

    // Unsigned integers above INT64_MAX -> NumericParseError.
    const std::uint64_t above_int64_max =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1ULL;
    for (const std::uint64_t overflow_val : {
             above_int64_max,
             std::numeric_limits<std::uint64_t>::max(),
         }) {
        json payload = valid_minimal_order_json();
        payload["orderId"] = overflow_val;
        const std::string raw = payload.dump();
        SCOPED_TRACE(raw);
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::NumericParseError, "orderId", raw);
    }

    // Non-positive integers -> ValidationError.
    for (const auto& non_positive : {
             json(0),
             json(0ULL),
             json(-1),
             json(std::numeric_limits<std::int64_t>::min()),
         }) {
        json payload = valid_minimal_order_json();
        payload["orderId"] = non_positive;
        const std::string raw = payload.dump();
        SCOPED_TRACE(raw);
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::ValidationError, "orderId", raw);
    }
}

TEST(BinanceOmsOrderParserTest, ValidatesStatusTypeAndPrintableNonWhitespaceAscii) {
    const std::array<json, 6> wrong_types = {
        json(1),
        json(1.5),
        json(true),
        json(nullptr),
        json::array({"NEW"}),
        json::object({{"status", "NEW"}}),
    };
    for (const auto& bad_type : wrong_types) {
        json payload = valid_minimal_order_json();
        payload["status"] = bad_type;
        const std::string raw = payload.dump();
        SCOPED_TRACE(raw);
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::SchemaError, "status", raw);
    }

    const std::string embedded_nul("NEW\0OK", 6);
    const std::array<std::string, 12> invalid_statuses = {
        "",
        " ",
        " NEW",
        "NEW ",
        "PARTIALLY FILLED",
        "NEW\t",
        "NEW\n",
        "NEW\r",
        embedded_nul,
        "\x1f",
        "\x7f",
        "NEW\x80",
    };
    for (const auto& bad_status : invalid_statuses) {
        json payload = valid_minimal_order_json();
        payload["status"] = bad_status;
        const auto obj_res = parse_order_response(payload);
        expect_failure(obj_res, OmsErrorCode::ValidationError, "status", "");
    }

    // Raw JSON escaped control (\u0000) and non-ASCII (\u00e9) in status.
    const std::array<std::string_view, 2> escaped_bad_statuses = {
        R"({"orderId":42,"status":"NEW\u0000OK","executedQty":"0.25","clientOrderId":"cid","cummulativeQuoteQty":"10.0"})",
        R"({"orderId":42,"status":"FILL\u00e9D","executedQty":"0.25","clientOrderId":"cid","cummulativeQuoteQty":"10.0"})",
    };
    for (const auto raw : escaped_bad_statuses) {
        SCOPED_TRACE(std::string(raw));
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::ValidationError, "status", raw);
    }
}

TEST(BinanceOmsOrderParserTest, ValidatesClientOrderIdTypeAndPrintableAscii) {
    const std::array<json, 6> wrong_types = {
        json(123),
        json(1.5),
        json(false),
        json(nullptr),
        json::array({"cid"}),
        json::object({{"id", "cid"}}),
    };
    for (const auto& bad_type : wrong_types) {
        json payload = valid_minimal_order_json();
        payload["clientOrderId"] = bad_type;
        const std::string raw = payload.dump();
        SCOPED_TRACE(raw);
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::SchemaError, "clientOrderId", raw);
    }

    const std::string embedded_nul("cid\0suffix", 10);
    const std::array<std::string, 9> invalid_ids = {
        "",
        "cid\t1",
        "cid\n1",
        "cid\r1",
        embedded_nul,
        "\x01",
        "\x1f",
        "\x7f",
        "cid\x80",
    };
    for (const auto& bad_id : invalid_ids) {
        json payload = valid_minimal_order_json();
        payload["clientOrderId"] = bad_id;
        const auto obj_res = parse_order_response(payload);
        expect_failure(obj_res, OmsErrorCode::ValidationError, "clientOrderId", "");
    }

    // Raw JSON escaped control (\u0000) and non-ASCII (\u00e9) in clientOrderId.
    const std::array<std::string_view, 2> escaped_bad_cids = {
        R"({"orderId":42,"status":"FILLED","executedQty":"0.25","clientOrderId":"cid\u0000x","cummulativeQuoteQty":"10.0"})",
        R"({"orderId":42,"status":"FILLED","executedQty":"0.25","clientOrderId":"cid\u00e9","cummulativeQuoteQty":"10.0"})",
    };
    for (const auto raw : escaped_bad_cids) {
        SCOPED_TRACE(std::string(raw));
        const auto res = parse_order_response_json(raw);
        expect_failure(res, OmsErrorCode::ValidationError, "clientOrderId", raw);
    }
}

TEST(BinanceOmsOrderParserTest, ValidatesDecimalQuantityFieldsStrictEdgeCases) {
    const std::array<const char*, 2> decimal_fields = {
        "executedQty",
        "cummulativeQuoteQty",
    };

    const std::array<json, 6> wrong_types = {
        json(0),
        json(1.25),
        json(true),
        json(nullptr),
        json::array({"1.0"}),
        json::object({{"v", "1.0"}}),
    };

    const std::string embedded_nul("1.0\0", 4);
    const std::array<std::string, 20> numeric_errors = {
        "",
        " ",
        " 1.0",
        "1.0 ",
        "\t1.0",
        "1.0\n",
        "+0",
        "+1.0",
        "1.0abc",
        embedded_nul,
        "NaN",
        "nan",
        "inf",
        "Infinity",
        "-inf",
        "-Infinity",
        "0x1p4",
        "1e400",
        "1e-400",
        "12,34",
    };

    const std::array<std::string, 5> negative_values = {
        "-0",
        "-0.0",
        "-0.00000000",
        "-0.00000001",
        "-42.5",
    };

    for (const char* field : decimal_fields) {
        SCOPED_TRACE(field);

        for (const auto& bad_type : wrong_types) {
            json payload = valid_minimal_order_json();
            payload[field] = bad_type;
            const std::string raw = payload.dump();
            const auto res = parse_order_response_json(raw);
            expect_failure(res, OmsErrorCode::SchemaError, std::string(field), raw);
        }

        for (const auto& bad_num : numeric_errors) {
            json payload = valid_minimal_order_json();
            payload[field] = bad_num;
            const auto obj_res = parse_order_response(payload);
            expect_failure(obj_res, OmsErrorCode::NumericParseError, std::string(field), "");

            if (bad_num.find('\0') == std::string::npos) {
                const std::string raw = payload.dump();
                const auto str_res = parse_order_response_json(raw);
                expect_failure(str_res, OmsErrorCode::NumericParseError, std::string(field), raw);
            }
        }

        for (const auto& neg : negative_values) {
            json payload = valid_minimal_order_json();
            payload[field] = neg;
            const std::string raw = payload.dump();
            const auto res = parse_order_response_json(raw);
            expect_failure(res, OmsErrorCode::ValidationError, std::string(field), raw);
        }
    }
}

TEST(BinanceOmsOrderParserTest, AtomicFailureNeverLeavesEarlierFieldsPopulated) {
    // All 4 earlier fields are valid, only the last field (cummulativeQuoteQty) fails.
    const std::string raw =
        R"({"orderId":77777,"status":"FILLED","executedQty":"1.50000000","clientOrderId":"cid-77777","cummulativeQuoteQty":"-0.0"})";
    const auto res = parse_order_response_json(raw);
    expect_failure(res, OmsErrorCode::ValidationError, "cummulativeQuoteQty", raw);
}

TEST(BinanceOmsOrderParserTest, NumericParsingIsLocaleIndependent) {
    // Include an unavailable locale and a non-comma locale ahead of comma-decimal candidates
    // to prove the guard skips them cleanly and restores state before trying later candidates.
    const std::array<const char*, 10> candidate_locales = {
        "nonexistent_ZZ.UTF-8",
        "C",
        "de_DE.UTF-8",
        "de_DE.utf8",
        "fr_FR.UTF-8",
        "fr_FR.utf8",
        "es_ES.UTF-8",
        "ru_RU.UTF-8",
        "en_DK.UTF-8",
        "en_DK.utf8",
    };

    ScopedLocaleGuard guard;
    for (const char* name : candidate_locales) {
        if (guard.try_activate_comma_decimal(name)) {
            break;
        }
    }

    if (!guard.activated()) {
        GTEST_SKIP() << "No comma-decimal locale installed on this host";
    }

    const auto* conv = std::localeconv();
    ASSERT_NE(conv, nullptr);
    ASSERT_STREQ(conv->decimal_point, ",");

    const std::string valid_dot_raw =
        R"({"orderId":101,"status":"FILLED","executedQty":"0.125","clientOrderId":"locale-ok","cummulativeQuoteQty":"5432.75"})";
    const auto ok_res = parse_order_response_json(valid_dot_raw);
    ASSERT_TRUE(ok_res.success) << (ok_res.error.has_value() ? ok_res.error->message : "");
    EXPECT_DOUBLE_EQ(ok_res.executed_qty, 0.125);
    EXPECT_DOUBLE_EQ(ok_res.cumulative_quote_qty, 5432.75);
    EXPECT_EQ(ok_res.raw_response, valid_dot_raw);

    const std::string comma_raw =
        R"({"orderId":101,"status":"FILLED","executedQty":"0,125","clientOrderId":"locale-bad","cummulativeQuoteQty":"5432.75"})";
    const auto bad_res = parse_order_response_json(comma_raw);
    expect_failure(bad_res, OmsErrorCode::NumericParseError, "executedQty", comma_raw);
}

TEST(BinanceOmsOrderParserPropertyTest, DeterministicRoundtripAndInvariantsOverValidDomain) {
    std::mt19937_64 rng(0x0D0760012026ULL);
    std::uniform_int_distribution<int> len_dist(1, 24);
    std::uniform_int_distribution<int> status_char_dist(0x21, 0x7E);
    std::uniform_int_distribution<int> cid_char_dist(0x20, 0x7E);
    std::uniform_int_distribution<int> extra_dist(0, 3);

    for (int iter = 0; iter < 300; ++iter) {
        const std::int64_t expected_id = generate_positive_order_id(rng, iter);

        std::string expected_status;
        const int status_len = len_dist(rng);
        expected_status.reserve(static_cast<std::size_t>(status_len));
        for (int i = 0; i < status_len; ++i) {
            expected_status.push_back(static_cast<char>(status_char_dist(rng)));
        }

        std::string expected_cid;
        const int cid_len = len_dist(rng);
        expected_cid.reserve(static_cast<std::size_t>(cid_len));
        for (int i = 0; i < cid_len; ++i) {
            expected_cid.push_back(static_cast<char>(cid_char_dist(rng)));
        }

        const std::string exec_str = generate_valid_decimal_string(rng, iter);
        const std::string quote_str = generate_valid_decimal_string(rng, iter + 3);
        const double expected_exec = parse_double_oracle(exec_str);
        const double expected_quote = parse_double_oracle(quote_str);

        json payload = {
            {"orderId", expected_id},
            {"status", expected_status},
            {"executedQty", exec_str},
            {"clientOrderId", expected_cid},
            {"cummulativeQuoteQty", quote_str},
        };
        if (extra_dist(rng) > 0) {
            payload["symbol"] = "BTCUSDT";
            payload["transactTime"] = 1'700'000'000'000LL + iter;
        }

        const std::string raw =
            ((iter % 2 == 0) ? " " : "") + payload.dump() + ((iter % 3 == 0) ? "\n" : "");
        const auto str_res = parse_order_response_json(raw);
        const auto obj_res = parse_order_response(payload);

        ASSERT_TRUE(str_res.success)
            << "iter=" << iter << " exec=" << exec_str << " quote=" << quote_str
            << " err=" << (str_res.error ? str_res.error->message : "");
        ASSERT_TRUE(obj_res.success) << "iter=" << iter;

        EXPECT_EQ(str_res.order_id, expected_id);
        EXPECT_EQ(str_res.status, expected_status);
        EXPECT_EQ(str_res.client_order_id, expected_cid);
        EXPECT_DOUBLE_EQ(str_res.executed_qty, expected_exec);
        EXPECT_DOUBLE_EQ(str_res.cumulative_quote_qty, expected_quote);
        EXPECT_EQ(str_res.raw_response, raw);
        EXPECT_FALSE(str_res.error.has_value());

        EXPECT_EQ(obj_res.order_id, str_res.order_id);
        EXPECT_EQ(obj_res.status, str_res.status);
        EXPECT_EQ(obj_res.client_order_id, str_res.client_order_id);
        EXPECT_DOUBLE_EQ(obj_res.executed_qty, str_res.executed_qty);
        EXPECT_DOUBLE_EQ(obj_res.cumulative_quote_qty, str_res.cumulative_quote_qty);
        EXPECT_TRUE(obj_res.raw_response.empty());

        EXPECT_GT(str_res.order_id, 0);
        EXPECT_TRUE(std::isfinite(str_res.executed_qty));
        EXPECT_GE(str_res.executed_qty, 0.0);
        EXPECT_FALSE(std::signbit(str_res.executed_qty));
        EXPECT_TRUE(std::isfinite(str_res.cumulative_quote_qty));
        EXPECT_GE(str_res.cumulative_quote_qty, 0.0);
        EXPECT_FALSE(std::signbit(str_res.cumulative_quote_qty));
    }
}

TEST(BinanceOmsOrderParserPropertyTest, DeterministicSingleFieldMutationsFailAtomically) {
    std::mt19937_64 rng(0x0D076BAD2026ULL);
    std::uniform_int_distribution<std::int64_t> id_dist(1, std::numeric_limits<std::int64_t>::max());
    std::uniform_int_distribution<int> field_dist(0, 4);
    std::uniform_int_distribution<int> kind_dist(0, 3);
    std::uniform_real_distribution<double> pos_dist(1e-6, 100'000.0);

    const std::array<const char*, 5> fields = {
        "orderId",
        "status",
        "executedQty",
        "clientOrderId",
        "cummulativeQuoteQty",
    };

    const std::array<json, 5> non_string_types = {
        json(123),
        json(12.5),
        json(true),
        json(nullptr),
        json::array({"x"}),
    };

    const std::array<json, 6> non_int_types = {
        json("42"),
        json(42.5),
        json(true),
        json(nullptr),
        json::array({42}),
        json::object({{"v", 42}}),
    };

    const std::array<std::string, 4> utf8_non_ascii = {
        "\xC3\xA9",          // é
        "\xCE\xB1",          // α
        "\xE2\x82\xAC",      // €
        "\xF0\x9F\x9A\x80",  // 🚀
    };

    for (int iter = 0; iter < 400; ++iter) {
        json payload = {
            {"orderId", generate_positive_order_id(rng, iter + 2)},
            {"status", "FILLED"},
            {"executedQty", generate_valid_decimal_string(rng, iter)},
            {"clientOrderId", "cid-prop-" + std::to_string(iter)},
            {"cummulativeQuoteQty", generate_valid_decimal_string(rng, iter + 1)},
        };

        const int target_idx = (iter < 20) ? (iter % 5) : field_dist(rng);
        const char* target_field = fields[static_cast<std::size_t>(target_idx)];
        const int mutation_kind = (iter < 20) ? ((iter / 5) % 4) : kind_dist(rng);

        OmsErrorCode expected_code = OmsErrorCode::SchemaError;
        bool can_dump_json = true;

        if (mutation_kind == 0) {
            // Missing required field -> SchemaError
            payload.erase(target_field);
            expected_code = OmsErrorCode::SchemaError;
        } else if (target_idx == 0) {
            // orderId mutations
            if (mutation_kind == 1) {
                std::uniform_int_distribution<std::size_t> t_dist(0, non_int_types.size() - 1);
                payload["orderId"] = non_int_types[t_dist(rng)];
                expected_code = OmsErrorCode::SchemaError;
            } else if (mutation_kind == 2) {
                // Non-positive int64_t (0, negative, INT64_MIN) -> ValidationError
                const int sub = iter % 3;
                if (sub == 0) {
                    payload["orderId"] = 0;
                } else if (sub == 1) {
                    payload["orderId"] = std::numeric_limits<std::int64_t>::min();
                } else {
                    payload["orderId"] = -id_dist(rng);
                }
                expected_code = OmsErrorCode::ValidationError;
            } else {
                // Unsigned > INT64_MAX -> NumericParseError
                std::uniform_int_distribution<std::uint64_t> over_dist(
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1ULL,
                    std::numeric_limits<std::uint64_t>::max());
                payload["orderId"] = over_dist(rng);
                expected_code = OmsErrorCode::NumericParseError;
            }
        } else if (target_idx == 1 || target_idx == 3) {
            // status (idx 1) or clientOrderId (idx 3) mutations
            if (mutation_kind == 1) {
                std::uniform_int_distribution<std::size_t> t_dist(0, non_string_types.size() - 1);
                payload[target_field] = non_string_types[t_dist(rng)];
                expected_code = OmsErrorCode::SchemaError;
            } else {
                // Invalid ASCII string -> ValidationError
                expected_code = OmsErrorCode::ValidationError;
                const int sub = iter % 5;
                if (sub == 0) {
                    payload[target_field] = "";
                } else if (sub == 1) {
                    // Control character (0x00..0x1F or 0x7F)
                    std::uniform_int_distribution<int> ctrl_dist(0, 0x20);
                    const int c = ctrl_dist(rng);
                    const char bad_char = (c == 0x20) ? '\x7F' : static_cast<char>(c);
                    std::string s = "tok";
                    s.push_back(bad_char);
                    s += "end";
                    payload[target_field] = s;
                } else if (sub == 2) {
                    // Valid UTF-8 non-ASCII token
                    std::uniform_int_distribution<std::size_t> u_dist(0, utf8_non_ascii.size() - 1);
                    payload[target_field] = "pre" + utf8_non_ascii[u_dist(rng)] + "post";
                } else if (sub == 3) {
                    // Raw high byte 0x80..0xFF (tested via parse_order_response directly)
                    std::uniform_int_distribution<int> hi_dist(0x80, 0xFF);
                    std::string s = "raw";
                    s.push_back(static_cast<char>(hi_dist(rng)));
                    payload[target_field] = s;
                    can_dump_json = false;
                } else {
                    // For status: space/whitespace; for clientOrderId: tab/newline control char
                    if (target_idx == 1) {
                        const std::array<const char*, 4> ws = {"NEW ", " NEW", "A B", "\tNEW"};
                        payload[target_field] = ws[static_cast<std::size_t>(iter) % ws.size()];
                    } else {
                        const std::array<const char*, 3> ctrl = {"cid\t1", "cid\n1", "cid\r1"};
                        payload[target_field] = ctrl[static_cast<std::size_t>(iter) % ctrl.size()];
                    }
                }
            }
        } else {
            // executedQty (idx 2) or cummulativeQuoteQty (idx 4) mutations
            if (mutation_kind == 1) {
                std::uniform_int_distribution<std::size_t> t_dist(0, non_string_types.size() - 1);
                payload[target_field] = non_string_types[t_dist(rng)];
                expected_code = OmsErrorCode::SchemaError;
            } else if (mutation_kind == 2) {
                // Malformed decimal string -> NumericParseError
                expected_code = OmsErrorCode::NumericParseError;
                const std::string base = format_double_exact(pos_dist(rng));
                switch (iter % 10) {
                    case 0: payload[target_field] = ""; break;
                    case 1: payload[target_field] = " " + base; break;
                    case 2: payload[target_field] = base + " "; break;
                    case 3: payload[target_field] = "+" + base; break;
                    case 4: payload[target_field] = base + "xyz"; break;
                    case 5: payload[target_field] = "NaN"; break;
                    case 6: payload[target_field] = (iter % 20 < 10) ? "inf" : "-inf"; break;
                    case 7: payload[target_field] = "1e400"; break;
                    case 8: payload[target_field] = "1e-400"; break;
                    default: payload[target_field] = "0x1p4"; break;
                }
            } else {
                // Negative or negative-zero decimal string -> ValidationError
                expected_code = OmsErrorCode::ValidationError;
                const int sub = iter % 4;
                if (sub == 0) {
                    payload[target_field] = "-0";
                } else if (sub == 1) {
                    payload[target_field] = "-0.00000000";
                } else {
                    payload[target_field] = "-" + format_double_exact(pos_dist(rng));
                }
            }
        }

        SCOPED_TRACE(::testing::Message()
                     << "iter=" << iter << " field=" << target_field
                     << " kind=" << mutation_kind);

        const auto obj_res = parse_order_response(payload);
        expect_failure(obj_res, expected_code, std::string(target_field), "");

        if (can_dump_json) {
            const std::string raw = payload.dump();
            const auto str_res = parse_order_response_json(raw);
            expect_failure(str_res, expected_code, std::string(target_field), raw);
        }
    }
}

TEST(BinanceOmsOrderParserPropertyTest, AdversarialRawPayloadsPreserveRawAndFailAtomically) {
    std::mt19937_64 rng(0x0D076ADF2026ULL);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    std::uniform_int_distribution<std::size_t> len_dist(0, 256);

    const std::string valid_raw = valid_minimal_order_json().dump();

    auto verify_adversarial_input = [](std::string_view input, const char* category, std::size_t idx) {
        SCOPED_TRACE(::testing::Message() << "category=" << category << " idx=" << idx);
        OrderResponse res;
        EXPECT_NO_THROW(res = parse_order_response_json(input));
        EXPECT_EQ(res.raw_response, input);

        if (!res.success) {
            expect_default_parsed_fields(res);
            ASSERT_TRUE(res.error.has_value());
            EXPECT_FALSE(res.error->message.empty());
            EXPECT_EQ(res.error->attempts, 0u);
            EXPECT_FALSE(res.error->http_status.has_value());
            EXPECT_FALSE(res.error->exchange_code.has_value());
            EXPECT_FALSE(res.error->http_category.has_value());
            EXPECT_FALSE(res.error->retry_after.has_value());
            EXPECT_FALSE(res.error->rate_limit.has_value());
        } else {
            EXPECT_FALSE(res.error.has_value());
            EXPECT_GT(res.order_id, 0);
            EXPECT_FALSE(res.status.empty());
            EXPECT_FALSE(res.client_order_id.empty());
            EXPECT_TRUE(std::isfinite(res.executed_qty));
            EXPECT_GE(res.executed_qty, 0.0);
            EXPECT_FALSE(std::signbit(res.executed_qty));
            EXPECT_TRUE(std::isfinite(res.cumulative_quote_qty));
            EXPECT_GE(res.cumulative_quote_qty, 0.0);
            EXPECT_FALSE(std::signbit(res.cumulative_quote_qty));
        }
    };

    // 1. Every strict truncation prefix of a valid payload must fail atomically.
    for (std::size_t cut = 0; cut < valid_raw.size(); ++cut) {
        const std::string truncated = valid_raw.substr(0, cut);
        const auto res = parse_order_response_json(truncated);
        expect_failure(res, OmsErrorCode::JsonParseError, std::nullopt, truncated);
    }

    // 2. Deterministic byte-level corruptions of a valid payload.
    for (std::size_t iter = 0; iter < 150; ++iter) {
        std::string corrupted = valid_raw;
        const std::size_t mutations = 1u + (iter % 4u);
        for (std::size_t m = 0; m < mutations; ++m) {
            const int op = static_cast<int>((iter + m) % 3u);
            if (op == 0 && !corrupted.empty()) {
                const std::size_t pos = rng() % corrupted.size();
                corrupted[pos] = static_cast<char>(byte_dist(rng));
            } else if (op == 1 && !corrupted.empty()) {
                const std::size_t pos = rng() % corrupted.size();
                corrupted.erase(pos, 1u);
            } else {
                const std::size_t pos = corrupted.empty() ? 0u : (rng() % (corrupted.size() + 1u));
                corrupted.insert(pos, 1u, static_cast<char>(byte_dist(rng)));
            }
        }
        verify_adversarial_input(corrupted, "corrupted", iter);
    }

    // 3. Arbitrary deterministic byte strings (including NULs and invalid UTF-8).
    for (std::size_t iter = 0; iter < 200; ++iter) {
        const std::size_t len = len_dist(rng);
        std::string raw;
        raw.resize(len);
        for (std::size_t i = 0; i < len; ++i) {
            raw[i] = static_cast<char>(byte_dist(rng));
        }
        verify_adversarial_input(raw, "arbitrary_bytes", iter);
    }
}
