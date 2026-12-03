#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <random>
#include <variant>

#include <gtest/gtest.h>

#include "QuantXCore/research/Returns.hpp"

namespace {

using namespace QuantXCore::research;
using Code = ResearchErrorCode;

constexpr auto binary64_fraction_bits = std::numeric_limits<double>::digits - 1;
constexpr auto min_normal_exponent = std::numeric_limits<double>::min_exponent - 1;
constexpr auto min_binary_exponent = min_normal_exponent - binary64_fraction_bits;
constexpr auto max_binary_exponent = std::numeric_limits<double>::max_exponent - 1;
constexpr auto binary_exponent_count = max_binary_exponent - min_binary_exponent + 1;

constexpr Timestamp micros(std::int64_t value) { return Timestamp{Duration{value}}; }

PriceSample sample_at(Timestamp time, double price) {
    return {time, Observation{.measurement_time = time, .availability_time = time, .price = price,
                              .stream = {}, .source_value = TradePrice{.price = price},
                              .trade_time = time, .event_time = {}, .receive_time = time, .source_id = {}}};
}

void expect_error(const Result<ReturnSeries>& result, Code code,
                  std::optional<std::size_t> index = {}) {
    const auto* error = std::get_if<ResearchError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code) << error->message;
    EXPECT_EQ(error->index, index) << error->message;
}

Result<ReturnSeries> returns_for(std::initializer_list<PriceSample> samples) {
    PriceSeries prices{};
    prices.samples = samples;
    return log_returns(prices);
}

int binary_exponent(std::uint64_t bits) {
    return min_binary_exponent + static_cast<int>(bits % binary_exponent_count);
}

double binary_price(int exponent, std::uint64_t fraction) {
    // Subnormals have fewer available fraction bits. Build the integer
    // significand directly so every generated price is represented exactly.
    const auto available_bits = std::min(binary64_fraction_bits, exponent - min_binary_exponent);
    const auto leading_bit = std::uint64_t{1} << available_bits;
    const auto significand = leading_bit | (fraction & (leading_bit - 1));
    return std::ldexp(static_cast<double>(significand), exponent - available_bits);
}

long double reference_log_return(double start, double end) {
    int start_exponent{};
    int end_exponent{};
    const auto start_fraction = std::frexp(static_cast<long double>(start), &start_exponent);
    const auto end_fraction = std::frexp(static_cast<long double>(end), &end_exponent);
    // Only divide bounded fractions. Account for the remaining power of two separately.
    return std::log(end_fraction / start_fraction) + (end_exponent - start_exponent) * std::log(2.0L);
}

TEST(ResearchReturnsTest, PreservesIrregularSampleIntervalsAndFreshCarryForward) {
    const SourceSpec spec{
        .dataset_id = "btc-spot-returns-fixture", .source = "fixture/aggTrades", .symbol = "BTCUSDT",
        .environment = SourceEnvironment::Synthetic, .timestamp_unit = TimestampUnit::Microseconds,
    };
    const std::array rows{
        SourceObservation{"BTCUSDT", "aggTrade", TradePrice{100.0}, 2, {}, 3},
        SourceObservation{"BTCUSDT", "aggTrade", TradePrice{110.0}, 8, {}, 11},
        SourceObservation{"BTCUSDT", "aggTrade", TradePrice{99.0}, 14, {}, 17},
    };
    const auto observations = normalize(rows, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(observations));
    const std::array grid{micros(3), micros(7), micros(12), micros(18)};
    const auto prices = sample_asof(std::get<ObservationSeries>(observations), grid, Duration{5});
    ASSERT_TRUE(std::holds_alternative<PriceSeries>(prices));
    const auto result = log_returns(std::get<PriceSeries>(prices));
    ASSERT_TRUE(std::holds_alternative<ReturnSeries>(result));
    const auto& series = std::get<ReturnSeries>(result);
    ASSERT_EQ(series.returns.size(), 3u);
    EXPECT_EQ(series.metadata.source.dataset_id, spec.dataset_id);
    EXPECT_EQ(series.metadata.source.environment, spec.environment);
    EXPECT_EQ(series.metadata.first_measurement, micros(2));
    EXPECT_EQ(series.metadata.last_measurement, micros(14));
    EXPECT_EQ(series.max_age, Duration{5});

    const std::array expected_values{0.0, std::log(1.1), std::log(0.9)};
    for (std::size_t index = 0; index < series.returns.size(); ++index) {
        const auto& increment = series.returns[index];
        EXPECT_EQ(increment.start_time, grid[index]);
        EXPECT_EQ(increment.end_time, grid[index + 1]);
        EXPECT_EQ(increment.elapsed, Duration{4 + static_cast<Duration::rep>(index)});
        EXPECT_NEAR(increment.log_return, expected_values[index], 1e-15);
    }
    EXPECT_DOUBLE_EQ(series.returns[0].log_return, 0.0);
}

TEST(ResearchReturnsTest, RequiresTwoSamplesAndAcceptsOneIncrement) {
    PriceSeries prices{};
    expect_error(log_returns(prices), Code::MissingData);
    prices.samples.push_back(sample_at(micros(0), 100));
    expect_error(log_returns(prices), Code::MissingData);
    prices.samples.push_back(sample_at(micros(31'536'000'000'000), 200));
    const auto result = log_returns(prices);
    ASSERT_TRUE(std::holds_alternative<ReturnSeries>(result));
    const auto& returns = std::get<ReturnSeries>(result).returns;
    ASSERT_EQ(returns.size(), 1u);
    EXPECT_DOUBLE_EQ(returns[0].elapsed_years(), 1.0);
    EXPECT_DOUBLE_EQ(returns[0].log_return, std::log(2.0));
}

TEST(ResearchReturnsTest, RejectsNonIncreasingSampleTimes) {
    PriceSeries prices{};
    prices.samples = {sample_at(micros(1), 100), sample_at(micros(3), 110), sample_at(micros(3), 120)};
    expect_error(log_returns(prices), Code::InvalidInput, 2u);
    prices.samples[2] = sample_at(micros(2), 120);
    expect_error(log_returns(prices), Code::InvalidInput, 2u);
}

TEST(ResearchReturnsTest, RejectsInvalidPricesAtEitherEndpoint) {
    constexpr auto infinity = std::numeric_limits<double>::infinity();
    constexpr auto nan = std::numeric_limits<double>::quiet_NaN();
    for (const auto invalid : {0.0, -0.0, -1.0, infinity, -infinity, nan}) {
        for (std::size_t index = 0; index < 2; ++index) {
            PriceSeries prices{};
            prices.samples = {sample_at(micros(0), 100), sample_at(micros(1), 110)};
            prices.samples[index].observation.price = invalid;
            expect_error(log_returns(prices), Code::InvalidInput, index);
        }
    }
}

TEST(ResearchReturnsTest, RejectsUnavailableStaleAndInconsistentSamples) {
    PriceSeries prices{};
    prices.samples = {sample_at(micros(1), 100), sample_at(micros(3), 110)};
    auto& observation = prices.samples[1].observation;

    observation.availability_time = micros(4);
    expect_error(log_returns(prices), Code::MissingData, 1u);
    observation.availability_time = micros(2);
    expect_error(log_returns(prices), Code::InvalidInput, 1u);
    observation.measurement_time = micros(2);
    expect_error(log_returns(prices), Code::StaleData, 1u);

    prices.max_age = Duration{-1};
    expect_error(log_returns(prices), Code::InvalidInput);

    prices.max_age = Duration::max();
    prices.samples = {sample_at(Timestamp::max() - Duration{1}, 100), sample_at(Timestamp::max(), 110)};
    prices.samples[1].observation.measurement_time = Timestamp::min();
    expect_error(log_returns(prices), Code::StaleData, 1u);
}

TEST(ResearchReturnsTest, ChecksIntervalOverflowAndPreservesMicrosecondPrecision) {
    PriceSeries prices{};
    prices.samples = {sample_at(Timestamp::min(), 100), sample_at(micros(-1), 110),
                      sample_at(micros(0), 120)};
    const auto largest = log_returns(prices);
    ASSERT_TRUE(std::holds_alternative<ReturnSeries>(largest));
    const auto& returns = std::get<ReturnSeries>(largest).returns;
    ASSERT_EQ(returns.size(), 2u);
    EXPECT_EQ(returns[0].elapsed, Duration::max());
    EXPECT_EQ(returns[1].elapsed, Duration{1});

    prices.samples = {sample_at(Timestamp::max() - Duration{1}, 100), sample_at(Timestamp::max(), 110)};
    const auto smallest = log_returns(prices);
    ASSERT_TRUE(std::holds_alternative<ReturnSeries>(smallest));
    const auto& short_returns = std::get<ReturnSeries>(smallest).returns;
    ASSERT_EQ(short_returns.size(), 1u);
    EXPECT_EQ(short_returns.front().elapsed, Duration{1});

    prices.samples = {sample_at(Timestamp::min(), 100), sample_at(micros(0), 110)};
    expect_error(log_returns(prices), Code::NumericalFailure, 1u);
    prices.samples[1] = sample_at(Timestamp::max(), 110);
    expect_error(log_returns(prices), Code::NumericalFailure, 1u);
}

TEST(ResearchReturnsTest, PreservesTheSignAndMagnitudeOfAdjacentLargePrices) {
    const auto price = std::ldexp(1.0, 1000);
    const auto next = std::nextafter(price, std::numeric_limits<double>::infinity());
    PriceSeries prices{};
    prices.samples = {sample_at(micros(0), price), sample_at(micros(1), next), sample_at(micros(2), price)};
    const auto result = log_returns(prices);
    ASSERT_TRUE(std::holds_alternative<ReturnSeries>(result));
    const auto& returns = std::get<ReturnSeries>(result).returns;
    ASSERT_EQ(returns.size(), 2u);
    constexpr auto epsilon = std::numeric_limits<double>::epsilon();
    EXPECT_NEAR(returns[0].log_return, epsilon, epsilon * epsilon);
    EXPECT_NEAR(returns[1].log_return, -epsilon, epsilon * epsilon);
}

TEST(ResearchReturnsTest, MatchesAnalyticReturnsAcrossBinary64Exponents) {
    for (auto start = min_binary_exponent; start <= max_binary_exponent; ++start) {
        const auto end = min_binary_exponent + max_binary_exponent - start;
        SCOPED_TRACE(start);
        PriceSeries prices{};
        prices.samples = {sample_at(micros(0), std::ldexp(1.0, start)),
                          sample_at(micros(1), std::ldexp(1.0, end))};
        const auto result = log_returns(prices);
        ASSERT_TRUE(std::holds_alternative<ReturnSeries>(result));
        const auto& returns = std::get<ReturnSeries>(result).returns;
        ASSERT_EQ(returns.size(), 1u);
        // Powers of two give a closed-form oracle even where the price ratio overflows.
        EXPECT_NEAR(returns.front().log_return, (end - start) * std::log(2.0), 4e-13);
    }
}

TEST(ResearchReturnsTest, IsInvariantUnderExactPowerOfTwoScaling) {
    std::mt19937_64 bits{0x1fc3};
    constexpr auto infinity = std::numeric_limits<double>::infinity();
    // Generate the small prices first so scaling subnormals toward one is exact.
    // Leave room at the top of the range to double the start price.
    for (auto exponent = min_binary_exponent; exponent <= max_binary_exponent - 2; ++exponent) {
        const auto start = binary_price(exponent, bits());
        const auto doubled = 2.0 * start;
        const std::array ends{std::nextafter(start, infinity), std::nextafter(doubled, 0.0),
                              doubled, std::nextafter(doubled, infinity)};
        for (std::size_t index = 0; index < ends.size(); ++index) {
            SCOPED_TRACE(::testing::Message() << "start exponent " << exponent << ", endpoint case " << index);
            const auto end = ends[index];
            const auto unscaled = returns_for({sample_at(micros(0), start), sample_at(micros(1), end)});
            const auto scaled = returns_for({sample_at(micros(0), std::ldexp(start, -exponent)),
                                             sample_at(micros(1), std::ldexp(end, -exponent))});
            ASSERT_TRUE(std::holds_alternative<ReturnSeries>(unscaled));
            ASSERT_TRUE(std::holds_alternative<ReturnSeries>(scaled));
            const auto& unscaled_returns = std::get<ReturnSeries>(unscaled).returns;
            const auto& scaled_returns = std::get<ReturnSeries>(scaled).returns;
            ASSERT_EQ(unscaled_returns.size(), 1u);
            ASSERT_EQ(scaled_returns.size(), 1u);
            const auto expected = scaled_returns.front().log_return;
            EXPECT_EQ(expected > 0.0, end > start);
            // Relative tolerance also checks the adjacent-price cases near zero.
            EXPECT_NEAR(unscaled_returns.front().log_return, expected, std::abs(expected) * 3e-13);
        }
    }
}

TEST(ResearchReturnsTest, AdjacentReturnsComposeToTheEndpointReturn) {
    std::mt19937_64 bits{0x75c1};
    for (auto exponent = min_binary_exponent; exponent <= max_binary_exponent; ++exponent) {
        const auto middle_exponent = exponent % 2 == 0 ? exponent : binary_exponent(bits());
        const auto end_exponent = binary_exponent(bits());
        const auto start = sample_at(micros(-7), binary_price(exponent, bits()));
        const auto middle = sample_at(micros(2), binary_price(middle_exponent, bits()));
        const std::array end_prices{binary_price(end_exponent, bits()), start.observation.price};
        for (std::size_t index = 0; index < end_prices.size(); ++index) {
            SCOPED_TRACE(::testing::Message() << "start exponent " << exponent << ", endpoint case " << index);
            const auto end = sample_at(micros(21), end_prices[index]);
            const auto split = returns_for({start, middle, end});
            const auto direct = returns_for({start, end});
            ASSERT_TRUE(std::holds_alternative<ReturnSeries>(split));
            ASSERT_TRUE(std::holds_alternative<ReturnSeries>(direct));
            const auto& parts = std::get<ReturnSeries>(split).returns;
            const auto& whole = std::get<ReturnSeries>(direct).returns;
            ASSERT_EQ(parts.size(), 2u);
            ASSERT_EQ(whole.size(), 1u);
            EXPECT_EQ(parts[0].elapsed + parts[1].elapsed, whole.front().elapsed);
            // The two legs can be large with opposite signs, even for a round trip.
            EXPECT_NEAR(parts[0].log_return + parts[1].log_return, whole.front().log_return, 6e-13);
        }
    }
}

TEST(ResearchReturnsTest, MatchesReferenceForVariedBinary64Significands) {
    std::mt19937_64 bits{0x4f9b};
    for (auto exponent = min_binary_exponent; exponent <= max_binary_exponent; ++exponent) {
        const std::array<std::uint64_t, 3> fractions{0, bits(), std::numeric_limits<std::uint64_t>::max()};
        for (const auto fraction : fractions) {
            const auto end_exponent = binary_exponent(bits());
            SCOPED_TRACE(::testing::Message() << "start exponent " << exponent << ", fraction bits " << fraction
                                              << ", end exponent " << end_exponent);
            const auto start = binary_price(exponent, fraction);
            const auto end = binary_price(end_exponent, bits());
            const auto result = returns_for({sample_at(micros(0), start), sample_at(micros(1), end)});
            ASSERT_TRUE(std::holds_alternative<ReturnSeries>(result));
            const auto& returns = std::get<ReturnSeries>(result).returns;
            ASSERT_EQ(returns.size(), 1u);
            EXPECT_NEAR(returns.front().log_return, static_cast<double>(reference_log_return(start, end)), 4e-13);
        }
    }
}

} // namespace
