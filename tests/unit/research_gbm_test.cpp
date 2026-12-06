#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <optional>
#include <variant>

#include <gtest/gtest.h>

#include "QuantXCore/research/Gbm.hpp"

namespace {

using namespace QuantXCore::research;
using Code = ResearchErrorCode;

constexpr Duration year = std::chrono::days{365};

ReturnSeries two_returns(Duration first, Duration second, double first_return, double second_return) {
    const auto start = Timestamp{};
    const auto middle = start + first;
    return {{}, {}, {{start, middle, first, first_return},
                     {middle, middle + second, second, second_return}}};
}

void expect_error(const Result<GbmFit>& result, Code code,
                  std::optional<std::size_t> index = {}) {
    const auto* error = std::get_if<ResearchError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code) << error->message;
    EXPECT_EQ(error->index, index) << error->message;
    EXPECT_FALSE(error->message.empty());
}

TEST(ResearchGbmTest, FitsEqualIntervalsWithMaximumLikelihoodVariance) {
    const auto result = fit_gbm(two_returns(year, year, -0.25, 0.5), Timestamp::max());
    const auto* fit = std::get_if<GbmFit>(&result);
    ASSERT_NE(fit, nullptr);
    // Log drift is 1/8, and each centered return has magnitude 3/8.
    EXPECT_DOUBLE_EQ(fit->log_drift_per_year, 0.125);
    EXPECT_DOUBLE_EQ(fit->volatility_per_sqrt_year, 0.375);
}

TEST(ResearchGbmTest, FitsUnequalIntervalsUsingObservedTime) {
    auto series = two_returns(year, 4 * year, 0.375, 0.25);
    // A gap between increments does not contribute to the fitted time.
    series.returns[1].start_time += year;
    series.returns[1].end_time += year;
    const auto result = fit_gbm(series, Timestamp::max());
    const auto* fit = std::get_if<GbmFit>(&result);
    ASSERT_NE(fit, nullptr);
    // The log drift is 1/8. Residuals are +1/4 and -1/4 over one and four years.
    EXPECT_DOUBLE_EQ(fit->log_drift_per_year, 0.125);
    EXPECT_DOUBLE_EQ(fit->volatility_per_sqrt_year, std::sqrt(0.0390625));
}

TEST(ResearchGbmTest, FitsReturnsProducedByResearchPipeline) {
    const SourceSpec spec{
        .dataset_id = "gbm-fixture", .source = "fixture/aggTrades", .symbol = "BTCUSDT",
        .environment = SourceEnvironment::Synthetic, .timestamp_unit = TimestampUnit::Microseconds,
    };
    const std::array rows{
        SourceObservation{"BTCUSDT", "aggTrade", TradePrice{100.0}, 0, {}, 0},
        SourceObservation{"BTCUSDT", "aggTrade", TradePrice{200.0}, 1, {}, 1},
        SourceObservation{"BTCUSDT", "aggTrade", TradePrice{100.0}, 5, {}, 5},
    };
    const auto normalized = normalize(rows, spec);
    const auto* observations = std::get_if<ObservationSeries>(&normalized);
    ASSERT_NE(observations, nullptr);
    const std::array grid{Timestamp{Duration{0}}, Timestamp{Duration{1}}, Timestamp{Duration{5}}};
    const auto sampled = sample_asof(*observations, grid, Duration{2});
    const auto* prices = std::get_if<PriceSeries>(&sampled);
    ASSERT_NE(prices, nullptr);
    const auto computed = log_returns(*prices);
    const auto* returns = std::get_if<ReturnSeries>(&computed);
    ASSERT_NE(returns, nullptr);
    const auto result = fit_gbm(*returns, grid.back());
    const auto* fit = std::get_if<GbmFit>(&result);
    ASSERT_NE(fit, nullptr);

    // Returns cancel. The variance is the mean of the squared returns per year.
    const auto expected_sigma = std::log(2.0) * std::sqrt(0.625 * year.count());
    EXPECT_NEAR(fit->volatility_per_sqrt_year, expected_sigma, expected_sigma * 1e-14);
    EXPECT_DOUBLE_EQ(fit->log_drift_per_year, 0.0);
    EXPECT_EQ(fit->metadata.source.dataset_id, spec.dataset_id);
    EXPECT_EQ(fit->metadata.source.measurement_clock, spec.measurement_clock);
    EXPECT_EQ(fit->metadata.source.availability_policy, spec.availability_policy);
    EXPECT_EQ(fit->max_age, Duration{2});
    EXPECT_EQ(fit->model_version, 1u);
}

TEST(ResearchGbmTest, IncludesCutoffEndpointAndIgnoresLaterReturns) {
    auto series = two_returns(year, 4 * year, 0.375, 0.25);
    const auto cutoff = Timestamp{5 * year};
    series.returns.push_back({cutoff, cutoff + year, year, std::numeric_limits<double>::quiet_NaN()});

    const auto result = fit_gbm(series, cutoff);
    const auto* fit = std::get_if<GbmFit>(&result);
    ASSERT_NE(fit, nullptr);
    EXPECT_EQ(fit->return_count, 2u);
    EXPECT_EQ(fit->as_of, cutoff);
    EXPECT_EQ(fit->calibration_start, Timestamp{});
    EXPECT_EQ(fit->calibration_end, cutoff);
    EXPECT_DOUBLE_EQ(fit->log_drift_per_year, 0.125);
    EXPECT_DOUBLE_EQ(fit->volatility_per_sqrt_year, std::sqrt(0.0390625));

    const auto between_samples = cutoff + Duration{1};
    const auto later_cutoff = fit_gbm(series, between_samples);
    const auto* later_fit = std::get_if<GbmFit>(&later_cutoff);
    ASSERT_NE(later_fit, nullptr);
    EXPECT_EQ(later_fit->as_of, between_samples);
    EXPECT_EQ(later_fit->calibration_end, cutoff);

    expect_error(fit_gbm(series, cutoff - Duration{1}), Code::MissingData);
    expect_error(fit_gbm(series, cutoff + year), Code::InvalidInput, 2u);
}

TEST(ResearchGbmTest, ScalesCoefficientsWhenElapsedTimesAreRescaled) {
    const auto base = fit_gbm(two_returns(Duration{3}, Duration{7}, -0.1, 0.15), Timestamp::max());
    const auto* original = std::get_if<GbmFit>(&base);
    ASSERT_NE(original, nullptr);
    for (const auto scale : {2, 17, 1000, 1'000'000}) {
        SCOPED_TRACE(scale);
        const auto result = fit_gbm(two_returns(Duration{3 * scale}, Duration{7 * scale}, -0.1, 0.15),
                                    Timestamp::max());
        const auto* fit = std::get_if<GbmFit>(&result);
        ASSERT_NE(fit, nullptr);
        EXPECT_NEAR(fit->log_drift_per_year * scale, original->log_drift_per_year,
                    std::abs(original->log_drift_per_year) * 1e-14);
        EXPECT_NEAR(fit->volatility_per_sqrt_year * std::sqrt(scale), original->volatility_per_sqrt_year,
                    original->volatility_per_sqrt_year * 1e-14);
    }
}

TEST(ResearchGbmTest, AllowsDeterministicReturnsAndNegativeLogDrift) {
    const auto result = fit_gbm(two_returns(Duration{1}, Duration{3}, -0.125, -0.375), Timestamp::max());
    const auto* fit = std::get_if<GbmFit>(&result);
    ASSERT_NE(fit, nullptr);
    EXPECT_DOUBLE_EQ(fit->log_drift_per_year, -0.125 * year.count());
    EXPECT_DOUBLE_EQ(fit->volatility_per_sqrt_year, 0.0);
}

TEST(ResearchGbmTest, RequiresAtLeastTwoReturns) {
    expect_error(fit_gbm({}, Timestamp::max()), Code::MissingData);
    auto series = two_returns(year, year, 0.0, 0.0);
    series.returns.pop_back();
    expect_error(fit_gbm(series, Timestamp::max()), Code::MissingData);
}

TEST(ResearchGbmTest, RejectsNonfiniteReturnsWithIndex) {
    constexpr auto infinity = std::numeric_limits<double>::infinity();
    constexpr auto nan = std::numeric_limits<double>::quiet_NaN();
    for (const auto invalid : {infinity, -infinity, nan}) {
        auto series = two_returns(year, year, 0.0, invalid);
        expect_error(fit_gbm(series, Timestamp::max()), Code::InvalidInput, 1u);
    }
}

TEST(ResearchGbmTest, RejectsInvalidOrOverlappingIntervalsWithIndex) {
    auto series = two_returns(year, year, 0.0, 0.0);
    auto& last = series.returns.back();
    last.elapsed = Duration::zero();
    expect_error(fit_gbm(series, Timestamp::max()), Code::InvalidInput, 1u);
    last.elapsed = Duration{-1};
    expect_error(fit_gbm(series, Timestamp::max()), Code::InvalidInput, 1u);
    last.elapsed = Duration{1};
    expect_error(fit_gbm(series, Timestamp::max()), Code::InvalidInput, 1u);
    last.end_time = Timestamp{};
    expect_error(fit_gbm(series, Timestamp::max()), Code::InvalidInput, 1u);
    last.start_time = Timestamp{};
    last.end_time = Timestamp{year};
    last.elapsed = year;
    expect_error(fit_gbm(series, Timestamp::max()), Code::InvalidInput, 1u);
}

TEST(ResearchGbmTest, ChecksExtremeTimestampSpansWithoutSignedOverflow) {
    const auto middle = Timestamp{Duration{-1}};
    const ReturnSeries series{{}, {}, {{Timestamp::min(), middle, Duration::max(), 0.0},
                                       {middle, Timestamp{}, Duration{1}, 0.0}}};
    const auto result = fit_gbm(series, Timestamp::max());
    const auto* fit = std::get_if<GbmFit>(&result);
    ASSERT_NE(fit, nullptr);
    EXPECT_DOUBLE_EQ(fit->log_drift_per_year, 0.0);
    EXPECT_DOUBLE_EQ(fit->volatility_per_sqrt_year, 0.0);

    auto invalid = series;
    invalid.returns[0].end_time = Timestamp::max();
    expect_error(fit_gbm(invalid, Timestamp::max()), Code::InvalidInput, 0u);
}

TEST(ResearchGbmTest, ReportsUnrepresentableParameters) {
    constexpr auto max = std::numeric_limits<double>::max();
    expect_error(fit_gbm(two_returns(Duration{1}, Duration{1}, max, -max), Timestamp::max()), Code::NumericalFailure);
    expect_error(fit_gbm(two_returns(Duration{1}, Duration{1}, max, max), Timestamp::max()), Code::NumericalFailure);
}

TEST(ResearchGbmTest, RejectsInconsistentSeriesProvenanceWithoutAnIndex) {
    using QuantXCore::config::MarketType;
    const auto valid = two_returns(year, year, -0.25, 0.5);
    ASSERT_TRUE(std::holds_alternative<GbmFit>(fit_gbm(valid, Timestamp::max())));

    auto negative_age = valid;
    negative_age.max_age = Duration{-1};
    expect_error(fit_gbm(negative_age, Timestamp::max()), Code::InvalidInput);

    for (const std::uint32_t version : {0u, 2u}) {
        auto bad = valid;
        bad.metadata.normalization_version = version;
        expect_error(fit_gbm(bad, Timestamp::max()), Code::UnsupportedCombination);
    }

    auto inverted_coverage = valid;
    inverted_coverage.metadata.first_measurement = Timestamp{Duration{2}};
    inverted_coverage.metadata.last_measurement = Timestamp{Duration{1}};
    expect_error(fit_gbm(inverted_coverage, Timestamp::max()), Code::InvalidInput);

    auto spot_mark = valid;
    spot_mark.metadata.source.price_kind = PriceKind::FuturesMark;
    expect_error(fit_gbm(spot_mark, Timestamp::max()), Code::UnsupportedCombination);

    auto futures_spot_testnet = valid;
    futures_spot_testnet.metadata.source.market_type = MarketType::UsdMFutures;
    futures_spot_testnet.metadata.source.environment = SourceEnvironment::SpotTestnet;
    expect_error(fit_gbm(futures_spot_testnet, Timestamp::max()), Code::UnsupportedCombination);

    auto futures_mark = valid;
    futures_mark.metadata.source.market_type = MarketType::UsdMFutures;
    futures_mark.metadata.source.price_kind = PriceKind::FuturesMark;
    futures_mark.metadata.source.environment = SourceEnvironment::FuturesTestnet;
    EXPECT_TRUE(std::holds_alternative<GbmFit>(fit_gbm(futures_mark, Timestamp::max())));

    // Series-level provenance is checked before any increment is selected.
    auto invalid_and_late = negative_age;
    invalid_and_late.returns[1].log_return = std::numeric_limits<double>::quiet_NaN();
    expect_error(fit_gbm(invalid_and_late, Timestamp::max()), Code::InvalidInput);
}

} // namespace
