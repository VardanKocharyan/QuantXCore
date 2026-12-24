#include <array>
#include <bit>
#include <charconv>
#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <locale>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/BinanceRestClient.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"

namespace {

using QuantXCore::config::Environment;
using QuantXCore::config::MarketType;
using QuantXCore::config::TradingConfig;
using quantxcore::data::BinanceRestClient;
using quantxcore::data::DepthSnapshotResult;
using quantxcore::data::RestErrorCode;
using quantxcore::execution::BinanceOmsClient;
using quantxcore::execution::OmsErrorCode;
using quantxcore::execution::OrderRequest;
using quantxcore::execution::OrderResponse;
using quantxcore::execution::OrderSide;
using quantxcore::execution::OrderType;
using quantxcore::execution::TimeInForce;
using quantxcore::execution::format_exact_decimal_ascii;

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

    void activate_cpp_locale(const std::locale& target) {
        std::locale::global(target);
        cpp_locale_modified_ = true;
    }

    [[nodiscard]] bool try_activate_comma_decimal(const char* locale_name) {
        restore();
        try {
            const std::locale target(locale_name);
            if (std::setlocale(LC_ALL, locale_name) == nullptr) {
                return false;
            }
            c_locale_modified_ = true;

            activate_cpp_locale(target);

            const auto* conv = std::localeconv();
            const char cpp_decimal =
                std::use_facet<std::numpunct<char>>(std::locale()).decimal_point();
            if (conv == nullptr || conv->decimal_point == nullptr ||
                std::string_view(conv->decimal_point) != "," || cpp_decimal != ',') {
                restore();
                return false;
            }
            return true;
        } catch (const std::exception&) {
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
    }

private:
    std::locale prev_cpp_locale_;
    std::string prev_c_locale_;
    bool cpp_locale_modified_{false};
    bool c_locale_modified_{false};
};

// Pure-integer decimal string for 2^exponent (independent of floating-point formatting).
[[nodiscard]] std::string exact_power_of_two_decimal(int exponent) {
    std::string digits = "1";
    for (int step = 0; step < exponent; ++step) {
        int carry = 0;
        for (auto it = digits.rbegin(); it != digits.rend(); ++it) {
            const int doubled = (*it - '0') * 2 + carry;
            *it = static_cast<char>('0' + (doubled % 10));
            carry = doubled / 10;
        }
        if (carry > 0) {
            digits.insert(digits.begin(), static_cast<char>('0' + carry));
        }
    }
    return digits;
}

void expect_exact_decimal_invariants(double input, const std::string& formatted) {
    ASSERT_FALSE(formatted.empty());
    EXPECT_LE(formatted.size(), 32u);

    std::size_t dot_count = 0;
    std::size_t dot_pos = std::string::npos;
    for (std::size_t i = 0; i < formatted.size(); ++i) {
        const char c = formatted[i];
        const bool ok_char = (c >= '0' && c <= '9') || c == '.';
        ASSERT_TRUE(ok_char) << "Unexpected char in formatted decimal: " << formatted;
        if (c == '.') {
            ++dot_count;
            dot_pos = i;
        }
    }
    EXPECT_LE(dot_count, 1u);
    if (dot_count == 1u) {
        EXPECT_GT(dot_pos, 0u);
        EXPECT_LT(dot_pos + 1u, formatted.size());
        EXPECT_LE(formatted.size() - dot_pos - 1u, 8u);
    }

    double roundtrip = 0.0;
    const auto [ptr, ec] = std::from_chars(
        formatted.data(), formatted.data() + formatted.size(), roundtrip, std::chars_format::fixed);
    ASSERT_EQ(ec, std::errc{}) << "Roundtrip parse failed for: " << formatted;
    ASSERT_EQ(ptr, formatted.data() + formatted.size());
    EXPECT_EQ(std::bit_cast<std::uint64_t>(roundtrip), std::bit_cast<std::uint64_t>(input));
}

void expect_pre_network_oms_validation_error(const OrderResponse& res,
                                             std::string_view expected_field,
                                             std::string_view secret_canary = "canary-secret") {
    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_TRUE(res.client_order_id.empty());
    EXPECT_TRUE(res.status.empty());
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 0.0);
    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, OmsErrorCode::ValidationError);
    EXPECT_EQ(res.error->field, expected_field);
    EXPECT_EQ(res.error->attempts, 0u);
    EXPECT_FALSE(res.error->http_status.has_value());
    EXPECT_FALSE(res.error->exchange_code.has_value());
    EXPECT_FALSE(res.error->http_category.has_value());
    EXPECT_FALSE(res.error->retry_after.has_value());
    EXPECT_FALSE(res.error->rate_limit.has_value());
    EXPECT_FALSE(res.error->message.empty());
    EXPECT_EQ(res.raw_response, res.error->message);
    EXPECT_EQ(res.error->message.find(secret_canary), std::string::npos);
}

void expect_pre_network_rest_validation_error(const DepthSnapshotResult& res,
                                              std::string_view expected_field) {
    ASSERT_TRUE(res.has_error());
    EXPECT_FALSE(res.ok());
    const auto& err = res.error();
    EXPECT_EQ(err.code, RestErrorCode::ValidationError);
    EXPECT_EQ(err.field, expected_field);
    EXPECT_EQ(err.attempts, 0u);
    EXPECT_FALSE(err.http_status.has_value());
    EXPECT_FALSE(err.exchange_code.has_value());
    EXPECT_FALSE(err.http_category.has_value());
    EXPECT_FALSE(err.retry_after.has_value());
    EXPECT_FALSE(err.rate_limit.has_value());
    EXPECT_FALSE(err.message.empty());
}

OrderRequest make_valid_limit_order() {
    OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = OrderSide::BUY;
    req.type = OrderType::LIMIT;
    req.quantity = 0.00125;
    req.price = 43000.5;
    req.time_in_force = TimeInForce::GTC;
    req.client_order_id = "qxc-ord_001.v1";
    return req;
}

} // namespace

TEST(ExactDecimalFormatterTest, AcceptsRepresentativeValidValuesWithoutRoundingOrTruncation) {
    struct Case {
        double value;
        std::string_view expected;
    };

    const std::array<Case, 12> cases = {{
        {1e-8, "0.00000001"},
        {2e-8, "0.00000002"},
        {0.00000123, "0.00000123"},
        {0.1, "0.1"},
        {0.25, "0.25"},
        {0.12345678, "0.12345678"},
        {1.0, "1"},
        {43000.5, "43000.5"},
        {43000.12345678, "43000.12345678"},
        {1000000.0, "1000000"},
        {9007199254740992.0, "9007199254740992"},  // 2^53 (no arbitrary 2^53 ceiling)
        {9007199254740994.0, "9007199254740994"},  // 2^53 + 2
    }};

    for (const auto& entry : cases) {
        const auto formatted = format_exact_decimal_ascii(entry.value);
        ASSERT_TRUE(formatted.has_value()) << "Expected acceptance for " << entry.expected;
        EXPECT_EQ(*formatted, entry.expected);
        expect_exact_decimal_invariants(entry.value, *formatted);
    }
}

TEST(ExactDecimalFormatterTest, Enforces1e31And1e32FormattedLengthBoundaries) {
    auto measure_fixed_length = [](double value) -> std::string {
        std::array<char, 64> buf{};
        const auto [ptr, ec] =
            std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::fixed);
        EXPECT_EQ(ec, std::errc{});
        return std::string(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
    };

    // 1e31 in IEEE-754 binary64 formats with fixed std::to_chars within <= 32 ASCII characters
    // (on libstdc++, 1e31 == 9999999999999999635896294965248, 31 chars) -> accepted.
    const std::string raw_1e31 = measure_fixed_length(1e31);
    EXPECT_LE(raw_1e31.size(), 32u);
    const auto formatted_1e31 = format_exact_decimal_ascii(1e31);
    ASSERT_TRUE(formatted_1e31.has_value());
    EXPECT_EQ(*formatted_1e31, raw_1e31);
    expect_exact_decimal_invariants(1e31, *formatted_1e31);

    // 9e31 formats with fixed std::to_chars at exactly 32 ASCII characters -> accepted.
    const std::string raw_9e31 = measure_fixed_length(9e31);
    EXPECT_EQ(raw_9e31.size(), 32u);
    const auto formatted_9e31 = format_exact_decimal_ascii(9e31);
    ASSERT_TRUE(formatted_9e31.has_value());
    EXPECT_EQ(formatted_9e31->size(), 32u);
    EXPECT_EQ(*formatted_9e31, raw_9e31);
    expect_exact_decimal_invariants(9e31, *formatted_9e31);

    // The largest IEEE-754 double strictly below 1e32 has a 32-character fixed representation.
    const double below_1e32 = std::nextafter(1e32, 0.0);
    const std::string raw_below_1e32 = measure_fixed_length(below_1e32);
    EXPECT_EQ(raw_below_1e32.size(), 32u);
    const auto formatted_below_1e32 = format_exact_decimal_ascii(below_1e32);
    ASSERT_TRUE(formatted_below_1e32.has_value());
    EXPECT_EQ(formatted_below_1e32->size(), 32u);
    EXPECT_EQ(*formatted_below_1e32, raw_below_1e32);
    expect_exact_decimal_invariants(below_1e32, *formatted_below_1e32);

    // 1e32 formats as 33 ASCII characters -> must be rejected.
    const std::string raw_1e32 = measure_fixed_length(1e32);
    EXPECT_EQ(raw_1e32.size(), 33u);
    EXPECT_FALSE(format_exact_decimal_ascii(1e32).has_value());
    EXPECT_FALSE(format_exact_decimal_ascii(std::nextafter(1e32, 1e33)).has_value());
    EXPECT_FALSE(format_exact_decimal_ascii(1e33).has_value());
    EXPECT_FALSE(format_exact_decimal_ascii(1e100).has_value());
    EXPECT_FALSE(format_exact_decimal_ascii(std::numeric_limits<double>::max()).has_value());
}

TEST(ExactDecimalFormatterTest, RejectsNonPositiveNonFiniteUnderflowAndExcessFractionalPrecision) {
    const std::array<double, 18> rejected = {
        0.0,
        -0.0,
        -1e-8,
        -1.0,
        -1e31,
        std::numeric_limits<double>::quiet_NaN(),
        -std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::signaling_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::denorm_min(),
        std::numeric_limits<double>::min(),
        1e-9,
        std::nextafter(1e-8, 0.0),
        std::nextafter(1e-8, 1.0),  // > 8 fractional digits
        0.123456789,                // 9 fractional digits
        1.000000001,                // 9 fractional digits
        0.1 + 0.2,                  // 0.30000000000000004 (17 fractional digits)
    };

    for (const double value : rejected) {
        EXPECT_FALSE(format_exact_decimal_ascii(value).has_value())
            << "Expected rejection for double value";
    }
}

TEST(ExactDecimalFormatterTest, LocaleIndependentFormattingAndHmacUnderCustomCppCommaLocale) {
    struct CommaThousandsFacet final : std::numpunct<char> {
    protected:
        char do_decimal_point() const override { return ','; }
        char do_thousands_sep() const override { return '.'; }
        std::string do_grouping() const override { return "\3"; }
    };

    const char initial_decimal =
        std::use_facet<std::numpunct<char>>(std::locale()).decimal_point();

    {
        ScopedLocaleGuard locale_guard;
        locale_guard.activate_cpp_locale(
            std::locale(std::locale::classic(), new CommaThousandsFacet()));

        ASSERT_EQ(std::use_facet<std::numpunct<char>>(std::locale()).decimal_point(), ',');
        ASSERT_EQ(std::use_facet<std::numpunct<char>>(std::locale()).thousands_sep(), '.');

        const auto formatted = format_exact_decimal_ascii(43000.12345678);
        ASSERT_TRUE(formatted.has_value());
        EXPECT_EQ(*formatted, "43000.12345678");
        expect_exact_decimal_invariants(43000.12345678, *formatted);

        const std::string secret = "NhqMzO6wJg8M19SCFvtltZ2fc5y41M20RkyTOtTxA0dnhOEZEYgAeMfdT6p3cnwY";
        const std::string query =
            "symbol=LTCBTC&side=BUY&type=LIMIT&timeInForce=GTC&quantity=1&price=0.1&timestamp=1499827319559";
        EXPECT_EQ(BinanceOmsClient::hmac_sha256(secret, query),
                  "02cdc70b7c570b64a2f683339c2f48c77a678489a1346c42f0b0ca0e0e2c82a0");
    }

    // Verify RAII restoration on normal exit.
    EXPECT_EQ(std::use_facet<std::numpunct<char>>(std::locale()).decimal_point(), initial_decimal);

    // Verify exception-safe RAII restoration when unwinding out of scope.
    try {
        ScopedLocaleGuard locale_guard;
        locale_guard.activate_cpp_locale(
            std::locale(std::locale::classic(), new CommaThousandsFacet()));
        ASSERT_EQ(std::use_facet<std::numpunct<char>>(std::locale()).decimal_point(), ',');
        throw std::runtime_error("simulated assertion/exception unwind");
    } catch (const std::runtime_error&) {
    }

    EXPECT_EQ(std::use_facet<std::numpunct<char>>(std::locale()).decimal_point(), initial_decimal);
}

TEST(ExactDecimalFormatterTest, LocaleIndependentFormattingAndHmacUnderCommaDecimalLocale) {
    ScopedLocaleGuard locale_guard;
    const std::array<const char*, 4> candidates = {
        "de_DE.UTF-8",
        "fr_FR.UTF-8",
        "es_ES.UTF-8",
        "it_IT.UTF-8",
    };

    bool activated = false;
    for (const char* loc : candidates) {
        if (locale_guard.try_activate_comma_decimal(loc)) {
            activated = true;
            break;
        }
    }
    if (!activated) {
        GTEST_SKIP() << "No comma-decimal locale installed on this host";
    }

    const auto formatted = format_exact_decimal_ascii(43000.12345678);
    ASSERT_TRUE(formatted.has_value());
    EXPECT_EQ(*formatted, "43000.12345678");
    expect_exact_decimal_invariants(43000.12345678, *formatted);

    // Official Binance HMAC-SHA256 vector must also remain locale-independent.
    const std::string secret = "NhqMzO6wJg8M19SCFvtltZ2fc5y41M20RkyTOtTxA0dnhOEZEYgAeMfdT6p3cnwY";
    const std::string query =
        "symbol=LTCBTC&side=BUY&type=LIMIT&timeInForce=GTC&quantity=1&price=0.1&timestamp=1499827319559";
    EXPECT_EQ(BinanceOmsClient::hmac_sha256(secret, query),
              "02cdc70b7c570b64a2f683339c2f48c77a678489a1346c42f0b0ca0e0e2c82a0");
}

TEST(ExactDecimalFormatterPropertyTest, CanonicalDecimalsExactAcceptanceAndIndependentInvariants) {
    std::mt19937_64 rng(0xD3C1A4100762ULL);

    // 1. Canonical positive decimal strings with <= 15 significant digits and 1..8 fractional digits.
    // By IEEE-754 binary64 decimal round-trip guarantees (<= 15 significant digits), every such
    // canonical string parses to a distinct double whose exact shortest fixed representation MUST
    // equal the original canonical string (no std::to_chars oracle!).
    std::uniform_int_distribution<std::size_t> int_digits_dist(1, 7);
    std::uniform_int_distribution<std::size_t> frac_digits_dist(1, 8);
    std::uniform_int_distribution<int> digit_dist(0, 9);
    std::uniform_int_distribution<int> nonzero_digit_dist(1, 9);

    for (int iter = 0; iter < 500; ++iter) {
        const std::size_t frac_digits = frac_digits_dist(rng);
        const bool zero_int_part = (iter % 4 == 0);
        const std::size_t int_digits = zero_int_part ? 1 : int_digits_dist(rng);

        std::string canonical;
        if (zero_int_part) {
            canonical.push_back('0');
        } else {
            canonical.push_back(static_cast<char>('0' + nonzero_digit_dist(rng)));
            for (std::size_t i = 1; i < int_digits; ++i) {
                canonical.push_back(static_cast<char>('0' + digit_dist(rng)));
            }
        }
        canonical.push_back('.');
        for (std::size_t i = 0; i + 1 < frac_digits; ++i) {
            canonical.push_back(static_cast<char>('0' + digit_dist(rng)));
        }
        canonical.push_back(static_cast<char>('0' + nonzero_digit_dist(rng)));

        double value = 0.0;
        const auto [ptr, ec] = std::from_chars(
            canonical.data(), canonical.data() + canonical.size(), value, std::chars_format::fixed);
        ASSERT_EQ(ec, std::errc{});
        ASSERT_EQ(ptr, canonical.data() + canonical.size());

        const auto actual = format_exact_decimal_ascii(value);
        ASSERT_TRUE(actual.has_value()) << "Expected acceptance for canonical=" << canonical;
        EXPECT_EQ(*actual, canonical);
        expect_exact_decimal_invariants(value, *actual);

        // Determinism & idempotence on reparsed value.
        EXPECT_EQ(format_exact_decimal_ascii(value), actual);
        double reparsed = 0.0;
        const auto [rptr, rec] = std::from_chars(
            actual->data(), actual->data() + actual->size(), reparsed, std::chars_format::fixed);
        ASSERT_EQ(rec, std::errc{});
        ASSERT_EQ(rptr, actual->data() + actual->size());
        EXPECT_EQ(format_exact_decimal_ascii(reparsed), actual);
    }

    // 2. Exact binary64 integers in [1, 2^53] must always be accepted and equal std::to_string(n).
    std::uniform_int_distribution<std::uint64_t> int_dist(1ULL, (1ULL << 53U));
    for (int iter = 0; iter < 300; ++iter) {
        const std::uint64_t n = int_dist(rng);
        const double value = static_cast<double>(n);
        const auto actual = format_exact_decimal_ascii(value);
        ASSERT_TRUE(actual.has_value()) << "Expected acceptance for integer n=" << n;
        EXPECT_EQ(*actual, std::to_string(n));
        expect_exact_decimal_invariants(value, *actual);
    }

    // 3. Exact powers of two above 2^53: 2^53..2^106 (<= 32 digits) must be accepted and match
    // pure-integer big-int doubling; 2^107..2^140 (>= 33 digits) must be rejected.
    for (int exp = 53; exp <= 140; ++exp) {
        const double value = std::ldexp(1.0, exp);
        const std::string expected_digits = exact_power_of_two_decimal(exp);
        const auto actual = format_exact_decimal_ascii(value);
        if (expected_digits.size() <= 32u) {
            ASSERT_TRUE(actual.has_value()) << "Expected acceptance for 2^" << exp;
            EXPECT_EQ(*actual, expected_digits);
            expect_exact_decimal_invariants(value, *actual);
        } else {
            EXPECT_FALSE(actual.has_value()) << "Expected rejection for 2^" << exp;
        }
    }

    // 4. Independent rejection properties: values with 9 fractional digits (k * 1e-9, k % 10 != 0),
    // values in (0, 1e-8), non-positive values, and values >= 1e32 must all be rejected.
    std::uniform_int_distribution<std::uint64_t> nano_dist(1, 999'999'999ULL);
    for (int iter = 0; iter < 200; ++iter) {
        std::uint64_t k = nano_dist(rng);
        if (k % 10ULL == 0ULL) {
            ++k;
        }
        EXPECT_FALSE(format_exact_decimal_ascii(static_cast<double>(k) * 1e-9).has_value())
            << "Expected rejection for 9-fractional-digit value k=" << k;
    }

    std::uniform_real_distribution<double> tiny_exp_dist(-300.0, -8.0001);
    std::uniform_real_distribution<double> huge_exp_dist(32.0, 300.0);
    for (int iter = 0; iter < 200; ++iter) {
        const double tiny = std::pow(10.0, tiny_exp_dist(rng));
        const double huge = std::pow(10.0, huge_exp_dist(rng));
        EXPECT_FALSE(format_exact_decimal_ascii(tiny).has_value());
        EXPECT_FALSE(format_exact_decimal_ascii(-tiny).has_value());
        EXPECT_FALSE(format_exact_decimal_ascii(huge).has_value());
        EXPECT_FALSE(format_exact_decimal_ascii(-huge).has_value());
    }

    // 5. Independent invariant & bit-exact roundtrip check over arbitrary log-uniform doubles.
    std::uniform_real_distribution<double> wide_exp_dist(-12.0, 35.0);
    for (int iter = 0; iter < 500; ++iter) {
        const double value = std::pow(10.0, wide_exp_dist(rng));
        const auto actual = format_exact_decimal_ascii(value);
        if (actual.has_value()) {
            EXPECT_GE(value, 1e-8);
            EXPECT_LT(value, 1e32);
            expect_exact_decimal_invariants(value, *actual);
        }
    }
}

TEST(BinanceRestRequestValidationTest, RejectsInvalidSymbolsBeforeNetworkAccess) {
    BinanceRestClient spot_client(TradingConfig{MarketType::Spot, Environment::SpotTestnet});
    BinanceRestClient futures_client(
        TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet});

    const std::vector<std::string> invalid_symbols = {
        "",
        "btcusdt",
        "BtcUsdt",
        "BTC USDT",
        " BTCUSDT",
        "BTCUSDT ",
        "BTCUSDT\r\n",
        "BTCUSDT\nX-Injected: 1",
        "BTCUSDT&limit=5",
        "BTCUSDT?limit=5",
        "BTCUSDT#frag",
        "BTC/USDT",
        "BTC%20USDT",
        "BTC.USDT",
        "BTC=USDT",
        std::string(33, 'A'),
        std::string("BTC\0USDT", 8),
        "BTC\x7FUSDT",
        "BTC\xC3\xA9USDT",
    };

    for (const auto& sym : invalid_symbols) {
        expect_pre_network_rest_validation_error(
            spot_client.fetch_order_book_snapshot(sym, 100), "symbol");
        expect_pre_network_rest_validation_error(
            futures_client.fetch_order_book_snapshot(sym, 100), "symbol");
    }
}

TEST(BinanceRestRequestValidationTest, DistinguishesSpotAndFuturesDepthLimits) {
    BinanceRestClient spot_client(TradingConfig{MarketType::Spot, Environment::SpotTestnet});
    BinanceRestClient spot_custom_client("api.binance.com", "443", "/api/v3/depth");
    BinanceRestClient futures_client(
        TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet});
    BinanceRestClient futures_custom_client("fapi.binance.com", "443", "/fapi/v1/depth");

    const std::array<int, 7> invalid_spot_limits = {
        std::numeric_limits<int>::min(),
        -100,
        -1,
        0,
        5001,
        10000,
        std::numeric_limits<int>::max(),
    };
    for (const int limit : invalid_spot_limits) {
        expect_pre_network_rest_validation_error(
            spot_client.fetch_order_book_snapshot("BTCUSDT", limit), "limit");
        expect_pre_network_rest_validation_error(
            spot_custom_client.fetch_order_book_snapshot("BTCUSDT", limit), "limit");
    }

    // Values valid for Spot (e.g. 1, 7, 25, 5000) must be rejected for USD-M Futures.
    const std::array<int, 14> invalid_futures_limits = {
        std::numeric_limits<int>::min(),
        -5,
        0,
        1,
        4,
        6,
        7,
        15,
        25,
        99,
        101,
        501,
        1001,
        5000,
    };
    for (const int limit : invalid_futures_limits) {
        expect_pre_network_rest_validation_error(
            futures_client.fetch_order_book_snapshot("BTCUSDT", limit), "limit");
        expect_pre_network_rest_validation_error(
            futures_custom_client.fetch_order_book_snapshot("BTCUSDT", limit), "limit");
    }
}

TEST(BinanceOmsRequestValidationTest, RejectsInvalidPlaceOrderFieldsBeforeNetworkAccess) {
    BinanceOmsClient client(
        "canary-key",
        "canary-secret",
        TradingConfig{MarketType::Spot, Environment::SpotTestnet});

    // Invalid symbols.
    const std::vector<std::string> bad_symbols = {
        "",
        "btcusdt",
        "BTC USDT",
        "BTCUSDT&side=SELL",
        "BTCUSDT\r\n",
        std::string(33, 'B'),
    };
    for (const std::string& sym : bad_symbols) {
        auto req = make_valid_limit_order();
        req.symbol = sym;
        expect_pre_network_oms_validation_error(client.place_order(req), "symbol");
    }

    // Invalid side enum.
    {
        auto req = make_valid_limit_order();
        req.side = static_cast<OrderSide>(99);
        expect_pre_network_oms_validation_error(client.place_order(req), "side");
    }

    // Invalid type enum.
    {
        auto req = make_valid_limit_order();
        req.type = static_cast<OrderType>(-1);
        expect_pre_network_oms_validation_error(client.place_order(req), "type");
    }

    // Invalid quantities (non-positive, non-finite, < 1e-8, > 8 fractional digits, > 32 chars).
    const std::array<double, 10> bad_quantities = {
        0.0,
        -0.0,
        -0.5,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        1e-9,
        0.123456789,
        0.1 + 0.2,
        1e32,
    };
    for (const double qty : bad_quantities) {
        auto req = make_valid_limit_order();
        req.quantity = qty;
        expect_pre_network_oms_validation_error(client.place_order(req), "quantity");
    }

    // Invalid LIMIT prices.
    for (const double price : bad_quantities) {
        auto req = make_valid_limit_order();
        req.price = price;
        expect_pre_network_oms_validation_error(client.place_order(req), "price");
    }

    // Invalid LIMIT time_in_force.
    {
        auto req = make_valid_limit_order();
        req.time_in_force = static_cast<TimeInForce>(42);
        expect_pre_network_oms_validation_error(client.place_order(req), "time_in_force");
    }

    // Invalid MARKET prices (must be +0.0).
    for (const double market_price : {
             -0.0,
             1e-8,
             43000.0,
             -1.0,
             std::numeric_limits<double>::quiet_NaN(),
             std::numeric_limits<double>::infinity(),
         }) {
        auto req = make_valid_limit_order();
        req.type = OrderType::MARKET;
        req.price = market_price;
        expect_pre_network_oms_validation_error(client.place_order(req), "price");
    }

    // Invalid client_order_id values.
    const std::vector<std::string> bad_cids = {
        "cid&quantity=999",
        "cid with space",
        "cid/slash",
        "cid:colon",
        "cid?query",
        "cid\r\n",
        std::string(37, 'x'),
    };
    for (const std::string& cid : bad_cids) {
        auto req = make_valid_limit_order();
        req.client_order_id = cid;
        expect_pre_network_oms_validation_error(client.place_order(req), "client_order_id");
    }
}

TEST(BinanceOmsRequestValidationTest, RejectsInvalidCancelAndQueryOrderInputsBeforeNetworkAccess) {
    BinanceOmsClient client(
        "canary-key",
        "canary-secret",
        TradingConfig{MarketType::Spot, Environment::SpotTestnet});

    const std::vector<std::string> bad_symbols = {
        "",
        "btcusdt",
        "BTCUSDT&orderId=1",
        "BTC/USDT",
        std::string(33, 'Z'),
    };
    for (const std::string& sym : bad_symbols) {
        expect_pre_network_oms_validation_error(client.cancel_order(sym, 42), "symbol");
        expect_pre_network_oms_validation_error(client.query_order(sym, 42), "symbol");
    }

    for (const std::int64_t bad_id : {std::int64_t{0}, std::int64_t{-1}, std::numeric_limits<std::int64_t>::min()}) {
        expect_pre_network_oms_validation_error(client.cancel_order("BTCUSDT", bad_id), "order_id");
        expect_pre_network_oms_validation_error(client.query_order("BTCUSDT", bad_id), "order_id");
    }
}

TEST(BinanceOmsRequestValidationTest, PreservesMd075UnsupportedMarketPrecedenceOverValidationErrors) {
    const std::array<TradingConfig, 2> futures_configs = {{
        {MarketType::UsdMFutures, Environment::FuturesTestnet},
        {MarketType::UsdMFutures, Environment::Production},
    }};

    OrderRequest invalid_req;
    invalid_req.symbol = "bad symbol&inject=1";
    invalid_req.side = static_cast<OrderSide>(99);
    invalid_req.type = static_cast<OrderType>(99);
    invalid_req.quantity = std::numeric_limits<double>::quiet_NaN();
    invalid_req.price = -1.0;
    invalid_req.client_order_id = "bad/cid\r\n";

    for (const auto& cfg : futures_configs) {
        BinanceOmsClient client("canary-key", "canary-secret", cfg);

        const auto place_res = client.place_order(invalid_req);
        const auto cancel_res = client.cancel_order("bad symbol", 0);
        const auto query_res = client.query_order("", -5);
        const auto balance_res = client.get_account_balance("");

        ASSERT_TRUE(balance_res.has_error());
        EXPECT_EQ(balance_res.error().code, OmsErrorCode::UnsupportedMarket);
        EXPECT_EQ(balance_res.error().field, "market_type");
        EXPECT_EQ(balance_res.error().attempts, 0u);

        for (const auto& res : {place_res, cancel_res, query_res}) {
            EXPECT_FALSE(res.success);
            ASSERT_TRUE(res.error.has_value());
            EXPECT_EQ(res.error->code, OmsErrorCode::UnsupportedMarket);
            EXPECT_EQ(res.error->field, "market_type");
            EXPECT_EQ(res.error->attempts, 0u);
            EXPECT_EQ(res.raw_response, res.error->message);
        }
    }
}

TEST(BinanceOmsRequestValidationTest, RejectsInvalidApiKeysAndEmptySecretWithoutExposingCredentials) {
    const std::string secret_canary = "super-secret-canary-98765";
    const std::vector<std::string> bad_api_keys = {
        "",
        "   ",
        "\t",
        "key with space",
        "key\r\nX-Injected: evil",
        "key\nX-Injected: evil",
        "key\rX-Injected: evil",
        std::string("key\0hidden", 10),
        "key\x01" "ctrl",
        "key\x1F" "ctrl",
        "key\x7F" "del",
        "key\xC3\xA9" "utf8",
    };

    const auto req = make_valid_limit_order();
    for (const std::string& bad_key : bad_api_keys) {
        BinanceOmsClient client(
            bad_key,
            secret_canary,
            TradingConfig{MarketType::Spot, Environment::SpotTestnet});

        const auto place_res = client.place_order(req);
        const auto cancel_res = client.cancel_order("BTCUSDT", 42);
        const auto query_res = client.query_order("BTCUSDT", 42);
        const auto balance_res = client.get_account_balance("USDT");

        for (const auto& res : {place_res, cancel_res, query_res}) {
            expect_pre_network_oms_validation_error(res, "api_key", secret_canary);
            if (!bad_key.empty()) {
                EXPECT_EQ(res.error->message.find(bad_key), std::string::npos);
            }
            EXPECT_EQ(res.error->message.find("X-Injected"), std::string::npos);
        }

        ASSERT_TRUE(balance_res.has_error());
        EXPECT_EQ(balance_res.error().code, OmsErrorCode::ValidationError);
        EXPECT_EQ(balance_res.error().field, "api_key");
        EXPECT_EQ(balance_res.error().attempts, 0u);
        EXPECT_EQ(balance_res.error().message.find(secret_canary), std::string::npos);
        if (!bad_key.empty()) {
            EXPECT_EQ(balance_res.error().message.find(bad_key), std::string::npos);
        }
        EXPECT_EQ(balance_res.error().message.find("X-Injected"), std::string::npos);
    }

    // Empty API secret must also fail closed without leaking the API key.
    {
        const std::string key_canary = "canary-api-key-12345";
        BinanceOmsClient client(
            key_canary,
            "",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet});

        const auto place_res = client.place_order(req);
        const auto cancel_res = client.cancel_order("BTCUSDT", 42);
        const auto query_res = client.query_order("BTCUSDT", 42);
        const auto balance_res = client.get_account_balance("USDT");

        for (const auto& res : {place_res, cancel_res, query_res}) {
            expect_pre_network_oms_validation_error(res, "api_secret", key_canary);
        }
        ASSERT_TRUE(balance_res.has_error());
        EXPECT_EQ(balance_res.error().code, OmsErrorCode::ValidationError);
        EXPECT_EQ(balance_res.error().field, "api_secret");
        EXPECT_EQ(balance_res.error().attempts, 0u);
        EXPECT_EQ(balance_res.error().message.find(key_canary), std::string::npos);
    }
}

TEST(BinanceOmsRequestValidationTest, UnsupportedMarketTakesPrecedenceOverInvalidCredentials) {
    const std::array<TradingConfig, 2> futures_configs = {{
        {MarketType::UsdMFutures, Environment::FuturesTestnet},
        {MarketType::UsdMFutures, Environment::Production},
    }};

    const auto req = make_valid_limit_order();
    for (const auto& cfg : futures_configs) {
        BinanceOmsClient client("bad-key\r\nX-Injected: 1", "", cfg);

        const auto place_res = client.place_order(req);
        const auto cancel_res = client.cancel_order("BTCUSDT", 42);
        const auto query_res = client.query_order("BTCUSDT", 42);
        const auto balance_res = client.get_account_balance("USDT");

        ASSERT_TRUE(balance_res.has_error());
        EXPECT_EQ(balance_res.error().code, OmsErrorCode::UnsupportedMarket);
        EXPECT_EQ(balance_res.error().field, "market_type");
        EXPECT_EQ(balance_res.error().attempts, 0u);
        EXPECT_EQ(balance_res.error().message.find("bad-key"), std::string::npos);

        for (const auto& res : {place_res, cancel_res, query_res}) {
            EXPECT_FALSE(res.success);
            ASSERT_TRUE(res.error.has_value());
            EXPECT_EQ(res.error->code, OmsErrorCode::UnsupportedMarket);
            EXPECT_EQ(res.error->field, "market_type");
            EXPECT_EQ(res.error->attempts, 0u);
            EXPECT_EQ(res.error->message.find("bad-key"), std::string::npos);
            EXPECT_EQ(res.raw_response, res.error->message);
        }
    }
}
