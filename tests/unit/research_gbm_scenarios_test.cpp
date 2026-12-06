#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "QuantXCore/research/GbmScenarios.hpp"

namespace {

using namespace QuantXCore::research;
using Code = ResearchErrorCode;
using QuantXCore::config::MarketType;

constexpr Duration year = std::chrono::days{365};

GbmFit make_fit(double drift = 0.125, double volatility = 0.5) {
    auto fit = GbmFit{};
    fit.metadata.source.symbol = "BTCUSDT";
    fit.calibration_start = Timestamp{-2 * year};
    fit.calibration_end = Timestamp{};
    fit.as_of = Timestamp{};
    fit.return_count = 2;
    fit.log_drift_per_year = drift;
    fit.volatility_per_sqrt_year = volatility;
    return fit;
}

ObservationValue value_for(PriceKind kind, double price) {
    switch (kind) {
        case PriceKind::Trade: return TradePrice{price};
        case PriceKind::QuoteMidpoint: return BestBidAsk{price, price};
        case PriceKind::FuturesMark: return FuturesMark{price};
    }
    return TradePrice{price};
}

PriceAnchor make_anchor(const GbmFit& fit, double price = 100.0) {
    auto anchor = PriceAnchor{fit.metadata, {}};
    anchor.sample.sample_time = fit.as_of;
    anchor.sample.observation.measurement_time = fit.as_of;
    anchor.sample.observation.availability_time = fit.as_of;
    anchor.sample.observation.price = price;
    anchor.sample.observation.source_value = value_for(fit.metadata.source.price_kind, price);
    return anchor;
}

void expect_error(const Result<PricePath>& result, Code code,
                  std::optional<std::size_t> index = {}) {
    const auto* error = std::get_if<ResearchError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code) << error->message;
    EXPECT_EQ(error->index, index) << error->message;
    EXPECT_FALSE(error->message.empty());
}

void expect_code(const Result<PricePath>& result, Code code) {
    const auto* error = std::get_if<ResearchError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code) << error->message;
}

TEST(ResearchGbmScenariosTest, UsesCalibratedFitAndPreservesRunProvenance) {
    const auto middle = Timestamp{year};
    const auto cutoff = middle + year;
    auto series = PriceSeries{};
    series.metadata.source.dataset_id = "calibration";
    series.metadata.source.source = "fixture/aggTrades";
    series.metadata.source.symbol = "BTCUSDT";
    series.metadata.source.environment = SourceEnvironment::Synthetic;
    series.metadata.source.availability_policy = AvailabilityPolicy::AssumeAvailableAtMeasurement;
    for (const auto time : {Timestamp{}, middle, cutoff}) {
        auto sample = PriceSample{};
        sample.sample_time = time;
        sample.observation.measurement_time = time;
        sample.observation.availability_time = time;
        sample.observation.price = 100.0;
        sample.observation.source_value = TradePrice{100.0};
        series.samples.push_back(sample);
    }
    const auto returns_result = log_returns(series);
    const auto* returns = std::get_if<ReturnSeries>(&returns_result);
    ASSERT_NE(returns, nullptr);
    const auto fit_result = fit_gbm(*returns, cutoff);
    const auto* fit = std::get_if<GbmFit>(&fit_result);
    ASSERT_NE(fit, nullptr);
    auto anchor = PriceAnchor{series.metadata, series.samples.back()};
    anchor.metadata.source.dataset_id = "anchor";
    anchor.sample.observation.source_ordinal = 7;
    const std::array future{cutoff + Duration{1}};
    const auto result = simulate_path(*fit, anchor, future, RngSpec{42}, 13);
    const auto* path = std::get_if<PricePath>(&result);
    ASSERT_NE(path, nullptr);
    EXPECT_EQ(path->fit.metadata.source.dataset_id, "calibration");
    EXPECT_EQ(path->fit.metadata.source.source, series.metadata.source.source);
    EXPECT_EQ(path->fit.metadata.source.environment, SourceEnvironment::Synthetic);
    EXPECT_EQ(path->fit.metadata.source.availability_policy, series.metadata.source.availability_policy);
    EXPECT_EQ(path->fit.calibration_start, Timestamp{});
    EXPECT_EQ(path->fit.calibration_end, cutoff);
    EXPECT_EQ(path->fit.as_of, cutoff);
    EXPECT_EQ(path->fit.model_version, fit->model_version);
    EXPECT_EQ(path->anchor.metadata.source.dataset_id, "anchor");
    EXPECT_EQ(path->anchor.sample.observation.source_ordinal, 7u);
    EXPECT_EQ(path->rng_spec.seed, 42u);
    EXPECT_EQ(path->rng_spec.version, 1u);
    EXPECT_EQ(path->path_id, 13u);
    ASSERT_EQ(path->points.size(), 2u);
    EXPECT_EQ(path->points.front().time, cutoff);
    EXPECT_EQ(path->points.front().price, 100.0);
    EXPECT_EQ(path->points.back().time, future.back());
    EXPECT_EQ(path->points.back().price, 100.0);
}

TEST(ResearchGbmScenariosTest, UsesCalibratedUsdMFuturesMarkPriceAndPreservesProvenance) {
    using QuantXCore::config::MarketType;
    const SourceSpec calibration_spec{
        .dataset_id = "btcusdt-usdm-mark-calibration",
        .source = "fixture/usdm/markPrice",
        .symbol = "BTCUSDT",
        .market_type = MarketType::UsdMFutures,
        .environment = SourceEnvironment::FuturesTestnet,
        .price_kind = PriceKind::FuturesMark,
        .timestamp_unit = TimestampUnit::Microseconds,
        .measurement_clock = MeasurementClock::Exchange,
        .availability_policy = AvailabilityPolicy::RequireReceiveTime,
    };
    const auto t0 = std::int64_t{0};
    const auto t1 = year.count();
    const auto t2 = (2 * year).count();
    const std::array calibration_rows{
        SourceObservation{"BTCUSDT", "markPrice@1s", FuturesMark{40'000.0}, {}, t0, t0 + 10},
        SourceObservation{"BTCUSDT", "markPrice@1s", FuturesMark{50'000.0}, {}, t1, t1 + 10},
        SourceObservation{"BTCUSDT", "markPrice@1s", FuturesMark{45'000.0}, {}, t2, t2 + 10},
    };
    const auto normalized = normalize(calibration_rows, calibration_spec);
    const auto* observations = std::get_if<ObservationSeries>(&normalized);
    ASSERT_NE(observations, nullptr);

    const std::array calibration_grid{
        Timestamp{Duration{t0 + 10}},
        Timestamp{Duration{t1 + 10}},
        Timestamp{Duration{t2 + 10}},
    };
    const auto sampled = sample_asof(*observations, calibration_grid, Duration{100});
    const auto* prices = std::get_if<PriceSeries>(&sampled);
    ASSERT_NE(prices, nullptr);

    const auto computed = log_returns(*prices);
    const auto* returns = std::get_if<ReturnSeries>(&computed);
    ASSERT_NE(returns, nullptr);

    const auto cutoff = calibration_grid.back();
    const auto fit_result = fit_gbm(*returns, cutoff);
    const auto* fit = std::get_if<GbmFit>(&fit_result);
    ASSERT_NE(fit, nullptr);
    // Two one-year returns, ln(50/40) and ln(45/50): the drift is their mean per
    // year, and the volatility is half their distance per sqrt(year).
    const auto first_return = std::log(1.25);
    const auto second_return = std::log(0.9);
    EXPECT_EQ(fit->return_count, 2u);
    EXPECT_NEAR(fit->log_drift_per_year, (first_return + second_return) / 2, 1e-12);
    EXPECT_NEAR(fit->volatility_per_sqrt_year, std::abs(first_return - second_return) / 2, 1e-12);
    ASSERT_GT(fit->log_drift_per_year, 0.0);
    ASSERT_GT(fit->volatility_per_sqrt_year, 0.0);

    auto anchor_spec = calibration_spec;
    anchor_spec.dataset_id = "btcusdt-usdm-mark-anchor";
    const auto anchor_event = t2 + 50;
    const auto anchor_receive = t2 + 60;
    const std::array anchor_rows{
        SourceObservation{"BTCUSDT", "markPrice@1s", FuturesMark{45'500.0}, {}, anchor_event, anchor_receive},
    };
    const auto anchor_normalized = normalize(anchor_rows, anchor_spec);
    const auto* anchor_obs = std::get_if<ObservationSeries>(&anchor_normalized);
    ASSERT_NE(anchor_obs, nullptr);
    const std::array anchor_grid{Timestamp{Duration{anchor_receive}}};
    const auto anchor_sampled = sample_asof(*anchor_obs, anchor_grid, Duration{100});
    const auto* anchor_series = std::get_if<PriceSeries>(&anchor_sampled);
    ASSERT_NE(anchor_series, nullptr);
    const auto anchor = PriceAnchor{anchor_series->metadata, anchor_series->samples.front()};

    const std::array future{
        anchor.sample.sample_time + year / 4,
        anchor.sample.sample_time + year,
    };
    constexpr auto rng_spec = RngSpec{99};
    constexpr std::uint64_t path_id = 7;
    const auto result = simulate_path(*fit, anchor, future, rng_spec, path_id);
    const auto* path = std::get_if<PricePath>(&result);
    ASSERT_NE(path, nullptr);

    EXPECT_EQ(path->fit.metadata.source.dataset_id, calibration_spec.dataset_id);
    EXPECT_EQ(path->fit.metadata.source.source, calibration_spec.source);
    EXPECT_EQ(path->fit.metadata.source.symbol, "BTCUSDT");
    EXPECT_EQ(path->fit.metadata.source.market_type, MarketType::UsdMFutures);
    EXPECT_EQ(path->fit.metadata.source.environment, SourceEnvironment::FuturesTestnet);
    EXPECT_EQ(path->fit.metadata.source.price_kind, PriceKind::FuturesMark);
    EXPECT_EQ(path->fit.max_age, Duration{100});
    EXPECT_EQ(path->fit.calibration_start, calibration_grid.front());
    EXPECT_EQ(path->fit.calibration_end, cutoff);
    EXPECT_EQ(path->fit.as_of, cutoff);
    EXPECT_EQ(path->fit.return_count, 2u);
    EXPECT_EQ(path->fit.model_version, 1u);

    EXPECT_EQ(path->anchor.metadata.source.dataset_id, anchor_spec.dataset_id);
    EXPECT_EQ(path->anchor.metadata.source.market_type, MarketType::UsdMFutures);
    EXPECT_EQ(path->anchor.metadata.source.price_kind, PriceKind::FuturesMark);
    EXPECT_TRUE(std::holds_alternative<FuturesMark>(path->anchor.sample.observation.source_value));
    EXPECT_EQ(path->rng_spec.seed, 99u);
    EXPECT_EQ(path->rng_spec.version, 1u);
    EXPECT_EQ(path->path_id, path_id);

    ASSERT_EQ(path->points.size(), future.size() + 1);
    EXPECT_EQ(path->points.front().time, anchor.sample.sample_time);
    EXPECT_DOUBLE_EQ(path->points.front().price, 45'500.0);
    for (std::size_t step = 0; step < future.size(); ++step) {
        const auto& point = path->points[step + 1];
        EXPECT_EQ(point.time, future[step]);
        EXPECT_TRUE(std::isfinite(point.price));
        EXPECT_GT(point.price, 0.0);
        EXPECT_NE(point.price, path->points[step].price);
    }

    const auto replay = simulate_path(*fit, anchor, future, rng_spec, path_id);
    const auto* replayed = std::get_if<PricePath>(&replay);
    ASSERT_NE(replayed, nullptr);
    ASSERT_EQ(replayed->points.size(), path->points.size());
    for (std::size_t idx = 0; idx < path->points.size(); ++idx) {
        EXPECT_EQ(replayed->points[idx].time, path->points[idx].time);
        EXPECT_EQ(replayed->points[idx].price, path->points[idx].price);
    }

    auto wrong_basis = anchor;
    wrong_basis.metadata.source.price_kind = PriceKind::Trade;
    expect_error(simulate_path(*fit, wrong_basis, future, rng_spec, path_id), Code::UnsupportedCombination, 0u);

    auto wrong_market = anchor;
    wrong_market.metadata.source.market_type = MarketType::Spot;
    wrong_market.metadata.source.environment = SourceEnvironment::SpotTestnet;
    wrong_market.metadata.source.price_kind = PriceKind::Trade;
    expect_error(simulate_path(*fit, wrong_market, future, rng_spec, path_id), Code::UnsupportedCombination, 0u);

    // A Testnet-calibrated fit cannot seed a Production-anchored path.
    auto production_anchor = anchor;
    production_anchor.metadata.source.environment = SourceEnvironment::Production;
    expect_error(simulate_path(*fit, production_anchor, future, rng_spec, path_id),
                 Code::UnsupportedCombination, 0u);

    // The anchor is 10 microseconds old and the fit allows 100.
    auto stale_anchor = anchor;
    stale_anchor.sample.observation.measurement_time =
        anchor.sample.sample_time - Duration{101};
    expect_error(simulate_path(*fit, stale_anchor, future, rng_spec, path_id), Code::StaleData, 0u);
}

TEST(ResearchGbmScenariosTest, UsesRngV1WordOrderAndExactIrregularTransitions) {
    const auto fit = make_fit();
    const auto anchor = make_anchor(fit);
    constexpr auto seed = RngSpec{0x0123456789abcdef};
    constexpr std::uint64_t path_id = 0xfedcba9876543210;
    const std::array future{Timestamp{year / 4}, Timestamp{year / 2}, Timestamp{year}};
    // Independently computed from the first six mt19937_64 words for this seed and path ID.
    const std::array expected_shocks{0.14532611698142625, -0.6078456529191076, -1.0247501916073516};
    const std::array elapsed_years{0.25, 0.25, 0.5};
    const auto result = simulate_path(fit, anchor, future, seed, path_id);
    const auto* path = std::get_if<PricePath>(&result);
    ASSERT_NE(path, nullptr);
    ASSERT_EQ(path->points.size(), future.size() + 1);
    for (std::size_t step = 0; step < future.size(); ++step) {
        SCOPED_TRACE(step);
        const auto& point = path->points[step + 1];
        const auto dt = elapsed_years[step];
        const auto increment = std::log(point.price / path->points[step].price);
        EXPECT_EQ(point.time, future[step]);
        EXPECT_NEAR(increment, 0.125 * dt + 0.5 * std::sqrt(dt) * expected_shocks[step], 1e-14);
    }
}

TEST(ResearchGbmScenariosTest, ReplaysPathsIndependentlyOfCallOrderAndGridLength) {
    const auto fit = make_fit();
    const auto anchor = make_anchor(fit);
    constexpr auto seed = RngSpec{77};
    constexpr auto other_seed = RngSpec{seed.seed + (std::uint64_t{1} << 32)};
    constexpr auto other_id = std::uint64_t{1} << 32;
    const std::array future{Timestamp{year}, Timestamp{2 * year}, Timestamp{3 * year}};
    const auto result = simulate_path(fit, anchor, future, seed, 0);
    const auto other_path = simulate_path(fit, anchor, future, seed, other_id);
    const auto other_seed_path = simulate_path(fit, anchor, future, other_seed, 0);
    const auto replay = simulate_path(fit, anchor, future, seed, 0);
    const auto prefix = simulate_path(fit, anchor, std::span{future}.first(2), seed, 0);
    const auto* path = std::get_if<PricePath>(&result);
    ASSERT_NE(path, nullptr);
    ASSERT_TRUE(std::holds_alternative<PricePath>(other_path));
    ASSERT_TRUE(std::holds_alternative<PricePath>(other_seed_path));
    ASSERT_TRUE(std::holds_alternative<PricePath>(replay));
    ASSERT_TRUE(std::holds_alternative<PricePath>(prefix));
    const auto& replayed = std::get<PricePath>(replay).points;
    const auto& prefix_points = std::get<PricePath>(prefix).points;
    ASSERT_EQ(path->points.size(), 4u);
    ASSERT_EQ(replayed.size(), 4u);
    ASSERT_EQ(prefix_points.size(), 3u);
    EXPECT_NE(path->points[1].price, std::get<PricePath>(other_path).points.at(1).price);
    EXPECT_NE(path->points[1].price, std::get<PricePath>(other_seed_path).points.at(1).price);
    for (std::size_t point = 0; point < replayed.size(); ++point) {
        EXPECT_EQ(path->points[point].price, replayed[point].price);
        EXPECT_EQ(path->points[point].time, replayed[point].time);
    }
    for (std::size_t point = 0; point < prefix_points.size(); ++point) {
        EXPECT_EQ(path->points[point].price, prefix_points[point].price);
        EXPECT_EQ(path->points[point].time, prefix_points[point].time);
    }
}

TEST(ResearchGbmScenariosTest, PreservesPathUnderCompensatingTimeAndParameterScaling) {
    auto inputs = std::mt19937_64{271828};
    for (int trial = 0; trial < 128; ++trial) {
        SCOPED_TRACE(trial);
        const auto fit = make_fit((static_cast<double>(inputs() % 201) - 100.0) / 100.0,
                                  static_cast<double>(inputs() % 101) / 100.0);
        const auto anchor = make_anchor(fit, static_cast<double>(1 + inputs() % 100'000));
        const auto root_scale = static_cast<int>(2 + inputs() % 15);
        const auto scale = root_scale * root_scale;
        const auto seed = RngSpec{inputs()};
        const auto path_id = inputs();
        auto scaled_fit = fit;
        scaled_fit.log_drift_per_year /= scale;
        scaled_fit.volatility_per_sqrt_year /= root_scale;
        std::array<Timestamp, 5> future{};
        std::array<Timestamp, 5> scaled_future{};
        auto offset = Duration::zero();
        for (std::size_t step = 0; step < future.size(); ++step) {
            offset += Duration{static_cast<Duration::rep>(1 + inputs() % year.count())};
            future[step] = anchor.sample.sample_time + offset;
            scaled_future[step] = anchor.sample.sample_time + offset * scale;
        }
        const auto result = simulate_path(fit, anchor, future, seed, path_id);
        const auto scaled = simulate_path(scaled_fit, anchor, scaled_future, seed, path_id);
        const auto* path = std::get_if<PricePath>(&result);
        const auto* scaled_path = std::get_if<PricePath>(&scaled);
        ASSERT_NE(path, nullptr);
        ASSERT_NE(scaled_path, nullptr);
        ASSERT_EQ(path->points.size(), future.size() + 1);
        ASSERT_EQ(scaled_path->points.size(), path->points.size());
        for (std::size_t point = 1; point < path->points.size(); ++point) {
            const auto price = path->points[point].price;
            ASSERT_TRUE(std::isfinite(price));
            ASSERT_GT(price, 0.0);
            EXPECT_NEAR(scaled_path->points[point].price, price, price * 1e-13);
        }
    }
}

TEST(ResearchGbmScenariosTest, AcceptsAnchorOnlyAndZeroVolatilityWithNegativeDrift) {
    const auto fit = make_fit(-0.5, 0.0);
    auto anchor = make_anchor(fit);
    // Observed a year after the cutoff, so the observation is fresh at its sample time.
    anchor.sample.sample_time += year;
    anchor.sample.observation.measurement_time += year;
    anchor.sample.observation.availability_time += year;
    const auto empty = simulate_path(fit, anchor, {}, RngSpec{0}, 0);
    const auto* only_anchor = std::get_if<PricePath>(&empty);
    ASSERT_NE(only_anchor, nullptr);
    ASSERT_EQ(only_anchor->points.size(), 1u);
    EXPECT_EQ(only_anchor->points.front().time, anchor.sample.sample_time);
    EXPECT_EQ(only_anchor->points.front().price, anchor.sample.observation.price);

    const std::array future{anchor.sample.sample_time + year / 4, anchor.sample.sample_time + 2 * year};
    const auto result = simulate_path(fit, anchor, future, RngSpec{0}, 0);
    const auto* path = std::get_if<PricePath>(&result);
    ASSERT_NE(path, nullptr);
    ASSERT_EQ(path->points.size(), 3u);
    EXPECT_DOUBLE_EQ(path->points[1].price, 100.0 * std::exp(-0.125));
    EXPECT_DOUBLE_EQ(path->points[2].price, 100.0 * std::exp(-1.0));
}

TEST(ResearchGbmScenariosTest, RejectsMismatchedAnchorAndInvalidTimes) {
    const auto fit = make_fit();
    const auto anchor = make_anchor(fit);
    constexpr auto seed = RngSpec{0};
    auto invalid = anchor;
    invalid.metadata.source.symbol = "ETHUSDT";
    expect_error(simulate_path(fit, invalid, {}, seed, 0), Code::UnsupportedCombination, 0u);
    invalid = anchor;
    invalid.metadata.source.market_type = QuantXCore::config::MarketType::UsdMFutures;
    expect_error(simulate_path(fit, invalid, {}, seed, 0), Code::UnsupportedCombination, 0u);
    invalid = anchor;
    invalid.metadata.source.price_kind = PriceKind::QuoteMidpoint;
    expect_error(simulate_path(fit, invalid, {}, seed, 0), Code::UnsupportedCombination, 0u);
    invalid = anchor;
    invalid.sample.sample_time -= Duration{1};
    expect_error(simulate_path(fit, invalid, {}, seed, 0), Code::InvalidInput, 0u);
    invalid = anchor;
    invalid.sample.observation.availability_time += Duration{1};
    expect_error(simulate_path(fit, invalid, {}, seed, 0), Code::MissingData, 0u);
    invalid.sample.observation.measurement_time += Duration{2};
    expect_error(simulate_path(fit, invalid, {}, seed, 0), Code::InvalidInput, 0u);

    const std::array at_anchor{anchor.sample.sample_time};
    const std::array before_anchor{anchor.sample.sample_time - Duration{1}};
    const std::array duplicate{Timestamp{year}, Timestamp{year}};
    const std::array decreasing{Timestamp{2 * year}, Timestamp{year}};
    expect_error(simulate_path(fit, anchor, at_anchor, seed, 0), Code::InvalidInput, 1u);
    expect_error(simulate_path(fit, anchor, before_anchor, seed, 0), Code::InvalidInput, 1u);
    expect_error(simulate_path(fit, anchor, duplicate, seed, 0), Code::InvalidInput, 2u);
    expect_error(simulate_path(fit, anchor, decreasing, seed, 0), Code::InvalidInput, 2u);
}

TEST(ResearchGbmScenariosTest, RejectsInvalidPricesParametersAndRngVersion) {
    constexpr auto infinity = std::numeric_limits<double>::infinity();
    constexpr auto nan = std::numeric_limits<double>::quiet_NaN();
    constexpr auto seed = RngSpec{0};
    const auto fit = make_fit();
    const auto anchor = make_anchor(fit);
    for (const auto price : {0.0, -1.0, infinity, -infinity, nan}) {
        expect_error(simulate_path(fit, make_anchor(fit, price), {}, seed, 0), Code::InvalidInput, 0u);
    }
    for (const auto coefficient : {infinity, -infinity, nan}) {
        expect_error(simulate_path(make_fit(coefficient, 0.0), anchor, {}, seed, 0), Code::InvalidInput);
        expect_error(simulate_path(make_fit(0.0, coefficient), anchor, {}, seed, 0), Code::InvalidInput);
    }
    expect_error(simulate_path(make_fit(0.0, -0.1), anchor, {}, seed, 0), Code::InvalidInput);
    expect_error(simulate_path(fit, anchor, {}, RngSpec{0, 2}, 0), Code::UnsupportedCombination);
}

TEST(ResearchGbmScenariosTest, RejectsInconsistentCalibrationAndMetadataProvenance) {
    using QuantXCore::config::MarketType;
    constexpr auto seed = RngSpec{0};
    const auto base_fit = make_fit();
    const auto base_anchor = make_anchor(base_fit);

    // Model version provenance.
    for (const std::uint32_t bad_version : {0u, 2u}) {
        auto bad = base_fit;
        bad.model_version = bad_version;
        expect_error(simulate_path(bad, base_anchor, {}, seed, 0), Code::UnsupportedCombination);
    }

    // Negative max age, and fewer than two returns (the code fit_gbm uses).
    {
        auto bad = base_fit;
        bad.max_age = Duration{-1};
        expect_error(simulate_path(bad, base_anchor, {}, seed, 0), Code::InvalidInput);
    }
    for (const std::size_t bad_count : {std::size_t{0}, std::size_t{1}}) {
        auto bad = base_fit;
        bad.return_count = bad_count;
        expect_error(simulate_path(bad, base_anchor, {}, seed, 0), Code::MissingData);
    }

    // Calibration window ordering, span vs return_count, and cutoff consistency.
    {
        auto equal_window = base_fit;
        equal_window.calibration_start = equal_window.calibration_end;
        expect_error(simulate_path(equal_window, base_anchor, {}, seed, 0), Code::InvalidInput);

        auto inverted_window = base_fit;
        inverted_window.calibration_start = inverted_window.calibration_end + Duration{1};
        expect_error(simulate_path(inverted_window, base_anchor, {}, seed, 0), Code::InvalidInput);

        auto too_short_window = base_fit;
        too_short_window.calibration_start = too_short_window.calibration_end - Duration{1};
        too_short_window.return_count = 2;
        expect_error(simulate_path(too_short_window, base_anchor, {}, seed, 0), Code::InvalidInput);

        auto past_cutoff = base_fit;
        past_cutoff.calibration_end = past_cutoff.as_of + Duration{1};
        expect_error(simulate_path(past_cutoff, base_anchor, {}, seed, 0), Code::InvalidInput);

        // Exact boundary: span == return_count microseconds is accepted; one less is rejected.
        auto exact_window = base_fit;
        exact_window.calibration_start = exact_window.calibration_end - Duration{2};
        exact_window.return_count = 2;
        EXPECT_TRUE(std::holds_alternative<PricePath>(simulate_path(exact_window, base_anchor, {}, seed, 0)));

        auto three_in_two = exact_window;
        three_in_two.return_count = 3;
        expect_error(simulate_path(three_in_two, base_anchor, {}, seed, 0), Code::InvalidInput);
    }

    // Dataset metadata and SourceSpec internal consistency on fit (even when anchor matches).
    for (const std::uint32_t bad_norm : {0u, 2u}) {
        auto bad = base_fit;
        bad.metadata.normalization_version = bad_norm;
        expect_error(simulate_path(bad, make_anchor(bad), {}, seed, 0), Code::UnsupportedCombination);
    }
    {
        auto inverted_coverage = base_fit;
        inverted_coverage.metadata.first_measurement = Timestamp{Duration{10}};
        inverted_coverage.metadata.last_measurement = Timestamp{Duration{9}};
        expect_error(simulate_path(inverted_coverage, make_anchor(inverted_coverage), {}, seed, 0),
                     Code::InvalidInput);

        auto spot_mark = base_fit;
        spot_mark.metadata.source.market_type = MarketType::Spot;
        spot_mark.metadata.source.price_kind = PriceKind::FuturesMark;
        expect_error(simulate_path(spot_mark, make_anchor(spot_mark), {}, seed, 0), Code::UnsupportedCombination);

        auto spot_futures_testnet = base_fit;
        spot_futures_testnet.metadata.source.market_type = MarketType::Spot;
        spot_futures_testnet.metadata.source.environment = SourceEnvironment::FuturesTestnet;
        expect_error(simulate_path(spot_futures_testnet, make_anchor(spot_futures_testnet), {}, seed, 0),
                     Code::UnsupportedCombination);

        auto futures_spot_testnet = base_fit;
        futures_spot_testnet.metadata.source.market_type = MarketType::UsdMFutures;
        futures_spot_testnet.metadata.source.environment = SourceEnvironment::SpotTestnet;
        expect_error(simulate_path(futures_spot_testnet, make_anchor(futures_spot_testnet), {}, seed, 0),
                     Code::UnsupportedCombination);

        auto receipt_trade = base_fit;
        receipt_trade.metadata.source.measurement_clock = MeasurementClock::Receipt;
        expect_error(simulate_path(receipt_trade, make_anchor(receipt_trade), {}, seed, 0),
                     Code::UnsupportedCombination);

        auto futures_receipt_quote = base_fit;
        futures_receipt_quote.metadata.source.market_type = MarketType::UsdMFutures;
        futures_receipt_quote.metadata.source.price_kind = PriceKind::QuoteMidpoint;
        futures_receipt_quote.metadata.source.measurement_clock = MeasurementClock::Receipt;
        expect_error(simulate_path(futures_receipt_quote, make_anchor(futures_receipt_quote), {}, seed, 0),
                     Code::UnsupportedCombination);
    }

    // Internally inconsistent anchor metadata carries index 0.
    {
        auto bad_anchor = base_anchor;
        bad_anchor.metadata.normalization_version = 2;
        expect_error(simulate_path(base_fit, bad_anchor, {}, seed, 0), Code::UnsupportedCombination, 0u);

        bad_anchor = base_anchor;
        bad_anchor.metadata.first_measurement = Timestamp{Duration{5}};
        bad_anchor.metadata.last_measurement = Timestamp{Duration{4}};
        expect_error(simulate_path(base_fit, bad_anchor, {}, seed, 0), Code::InvalidInput, 0u);

        // Identity fields are optional, but must still match the fit.
        bad_anchor = base_anchor;
        bad_anchor.metadata.source.symbol.clear();
        expect_error(simulate_path(base_fit, bad_anchor, {}, seed, 0), Code::UnsupportedCombination, 0u);

        bad_anchor = base_anchor;
        bad_anchor.metadata.source.environment = SourceEnvironment::FuturesTestnet;
        expect_error(simulate_path(base_fit, bad_anchor, {}, seed, 0), Code::UnsupportedCombination, 0u);

        bad_anchor = base_anchor;
        bad_anchor.metadata.source.measurement_clock = MeasurementClock::Receipt;
        expect_error(simulate_path(base_fit, bad_anchor, {}, seed, 0), Code::UnsupportedCombination, 0u);
    }
}

TEST(ResearchGbmScenariosTest, EnforcesAnchorFreshnessAtTheMaxAgeBoundary) {
    constexpr auto seed = RngSpec{0};
    for (const auto max_age : {Duration{0}, Duration{1}, Duration{1'000}, year}) {
        SCOPED_TRACE(max_age.count());
        auto fit = make_fit();
        fit.max_age = max_age;
        auto anchor = make_anchor(fit);
        anchor.sample.sample_time = fit.as_of + year;
        anchor.sample.observation.availability_time = anchor.sample.sample_time;
        anchor.sample.observation.measurement_time = anchor.sample.sample_time - max_age;
        EXPECT_TRUE(std::holds_alternative<PricePath>(simulate_path(fit, anchor, {}, seed, 0)));
        anchor.sample.observation.measurement_time -= Duration{1};
        expect_error(simulate_path(fit, anchor, {}, seed, 0), Code::StaleData, 0u);
    }

    // The age can span the whole unsigned range without wrapping.
    auto fit = make_fit();
    fit.calibration_start = Timestamp::min();
    fit.calibration_end = Timestamp::min() + Duration{2};
    fit.as_of = fit.calibration_end;
    fit.max_age = Duration::max();
    auto anchor = make_anchor(fit);
    anchor.sample.sample_time = Timestamp::max();
    anchor.sample.observation.measurement_time = Timestamp::min();
    anchor.sample.observation.availability_time = Timestamp::min();
    expect_error(simulate_path(fit, anchor, {}, seed, 0), Code::StaleData, 0u);
    anchor.sample.observation.measurement_time = Timestamp::max() - Duration::max();
    anchor.sample.observation.availability_time = anchor.sample.observation.measurement_time;
    EXPECT_TRUE(std::holds_alternative<PricePath>(simulate_path(fit, anchor, {}, seed, 0)));
}

bool environment_fits_market(MarketType market, SourceEnvironment environment) {
    switch (environment) {
        case SourceEnvironment::SpotTestnet: return market == MarketType::Spot;
        case SourceEnvironment::FuturesTestnet: return market == MarketType::UsdMFutures;
        default: return true;
    }
}

TEST(ResearchGbmScenariosTest, RejectsMixingMarketsEnvironmentsAndPriceKindsBetweenFitAndAnchor) {
    constexpr std::array markets{MarketType::Spot, MarketType::UsdMFutures};
    constexpr std::array environments{SourceEnvironment::Unspecified, SourceEnvironment::Production,
                                      SourceEnvironment::SpotTestnet, SourceEnvironment::FuturesTestnet,
                                      SourceEnvironment::Synthetic};
    auto accepted = 0;
    for (const auto market : markets) {
        for (const auto fit_environment : environments) {
            for (const auto anchor_environment : environments) {
                SCOPED_TRACE(testing::Message() << static_cast<int>(market) << '/'
                             << static_cast<int>(fit_environment) << '/'
                             << static_cast<int>(anchor_environment));
                auto fit = make_fit();
                fit.metadata.source.market_type = market;
                fit.metadata.source.environment = fit_environment;
                auto anchor = make_anchor(fit);
                anchor.metadata.source.environment = anchor_environment;
                const auto result = simulate_path(fit, anchor, {}, RngSpec{0}, 0);
                if (fit_environment == anchor_environment && environment_fits_market(market, fit_environment)) {
                    EXPECT_TRUE(std::holds_alternative<PricePath>(result));
                    ++accepted;
                } else {
                    expect_code(result, Code::UnsupportedCombination);
                }
            }
        }
    }
    // Per market: Unspecified, Production, Synthetic and its own Testnet.
    EXPECT_EQ(accepted, 8);

    // The observation must carry the value type of the dataset's price kind.
    auto mark_fit = make_fit();
    mark_fit.metadata.source.market_type = MarketType::UsdMFutures;
    mark_fit.metadata.source.price_kind = PriceKind::FuturesMark;
    auto trade_valued_mark = make_anchor(mark_fit);
    trade_valued_mark.sample.observation.source_value = TradePrice{100.0};
    expect_error(simulate_path(mark_fit, trade_valued_mark, {}, RngSpec{0}, 0), Code::UnsupportedCombination, 0u);
    const auto trade_fit = make_fit();
    auto mark_valued_trade = make_anchor(trade_fit);
    mark_valued_trade.sample.observation.source_value = FuturesMark{100.0};
    expect_error(simulate_path(trade_fit, mark_valued_trade, {}, RngSpec{0}, 0), Code::UnsupportedCombination, 0u);

    // Dataset identity, source, availability policy and clock may differ.
    auto quote_fit = make_fit();
    quote_fit.metadata.source.price_kind = PriceKind::QuoteMidpoint;
    auto other_dataset = make_anchor(quote_fit);
    other_dataset.metadata.source.dataset_id = "other";
    other_dataset.metadata.source.source = "elsewhere";
    other_dataset.metadata.source.availability_policy = AvailabilityPolicy::AssumeAvailableAtMeasurement;
    other_dataset.metadata.source.measurement_clock = MeasurementClock::Receipt;
    EXPECT_TRUE(std::holds_alternative<PricePath>(simulate_path(quote_fit, other_dataset, {}, RngSpec{0}, 0)));
}

// Written from the documented compatibility rules, independently of the validator.
bool contract_allows(const SourceSpec& spec) {
    const auto futures = spec.market_type == MarketType::UsdMFutures;
    return environment_fits_market(spec.market_type, spec.environment) &&
           (futures || spec.price_kind != PriceKind::FuturesMark) &&
           (spec.measurement_clock == MeasurementClock::Exchange ||
            (!futures && spec.price_kind == PriceKind::QuoteMidpoint));
}

TEST(ResearchGbmScenariosTest, SharesOneCompatibilityMatrixAcrossNormalizeFitAndPath) {
    constexpr std::array markets{MarketType::Spot, MarketType::UsdMFutures};
    constexpr std::array environments{SourceEnvironment::Unspecified, SourceEnvironment::Production,
                                      SourceEnvironment::SpotTestnet, SourceEnvironment::FuturesTestnet,
                                      SourceEnvironment::Synthetic};
    constexpr std::array kinds{PriceKind::Trade, PriceKind::QuoteMidpoint, PriceKind::FuturesMark};
    constexpr std::array clocks{MeasurementClock::Exchange, MeasurementClock::Receipt};
    auto accepted = 0;
    auto rejected = 0;
    for (const auto market : markets) {
        for (const auto environment : environments) {
            for (const auto kind : kinds) {
                for (const auto clock : clocks) {
                    auto spec = SourceSpec{};
                    spec.dataset_id = "matrix";
                    spec.source = "fixture/matrix";
                    spec.symbol = "BTCUSDT";
                    spec.market_type = market;
                    spec.environment = environment;
                    spec.price_kind = kind;
                    spec.timestamp_unit = TimestampUnit::Microseconds;
                    spec.measurement_clock = clock;
                    SCOPED_TRACE(testing::Message()
                                 << static_cast<int>(market) << '/' << static_cast<int>(environment)
                                 << '/' << static_cast<int>(kind) << '/' << static_cast<int>(clock));

                    const auto series = ReturnSeries{
                        DatasetMetadata{spec}, Duration{},
                        {{Timestamp{}, Timestamp{year}, year, 0.1},
                         {Timestamp{year}, Timestamp{2 * year}, year, -0.1}}};
                    const auto fit_result = fit_gbm(series, Timestamp{2 * year});
                    auto manual = make_fit();
                    manual.metadata = series.metadata;
                    manual.as_of = Timestamp{2 * year};
                    manual.calibration_start = Timestamp{};
                    manual.calibration_end = manual.as_of;
                    const auto path = simulate_path(manual, make_anchor(manual), {}, RngSpec{0}, 0);
                    // Normalization reports an empty dataset only for a valid declaration.
                    const auto normalized = normalize(std::span<const SourceObservation>{}, spec);
                    const auto* normalize_error = std::get_if<ResearchError>(&normalized);
                    ASSERT_NE(normalize_error, nullptr);

                    if (contract_allows(spec)) {
                        EXPECT_TRUE(std::holds_alternative<GbmFit>(fit_result));
                        EXPECT_TRUE(std::holds_alternative<PricePath>(path));
                        if (environment == SourceEnvironment::Unspecified) {
                            // Only ingestion requires a declared environment.
                            EXPECT_EQ(normalize_error->code, Code::InvalidInput);
                        } else {
                            EXPECT_EQ(normalize_error->code, Code::MissingData);
                        }
                        ++accepted;
                    } else {
                        const auto* fit_error = std::get_if<ResearchError>(&fit_result);
                        ASSERT_NE(fit_error, nullptr);
                        EXPECT_EQ(fit_error->code, Code::UnsupportedCombination);
                        expect_code(path, Code::UnsupportedCombination);
                        // Ingestion checks the declared environment before the combination.
                        EXPECT_EQ(normalize_error->code, environment == SourceEnvironment::Unspecified
                                                             ? Code::InvalidInput
                                                             : Code::UnsupportedCombination);
                        ++rejected;
                    }
                }
            }
        }
    }
    EXPECT_GT(accepted, 0);
    EXPECT_GT(rejected, 0);
}

TEST(ResearchGbmScenariosTest, RoundTripsRandomNormalizedDatasetsThroughFitAndPath) {
    constexpr auto max_age = Duration{5};
    constexpr auto min_step = std::chrono::duration_cast<Duration>(std::chrono::hours{1}).count();
    auto inputs = std::mt19937_64{20261205};
    const auto below = [&inputs](std::uint64_t bound) { return inputs() % bound; };
    auto futures_trials = 0;
    auto mark_trials = 0;
    auto receipt_trials = 0;
    auto assumed_availability_trials = 0;
    for (int trial = 0; trial < 96; ++trial) {
        SCOPED_TRACE(trial);
        // Draw a valid declaration directly rather than filtering invalid ones.
        const auto futures = below(2) == 1;
        auto spec = SourceSpec{};
        spec.dataset_id = "property";
        spec.source = "fixture/property";
        spec.symbol = "BTCUSDT";
        spec.market_type = futures ? MarketType::UsdMFutures : MarketType::Spot;
        const std::array environments{SourceEnvironment::Production, SourceEnvironment::Synthetic,
                                      futures ? SourceEnvironment::FuturesTestnet : SourceEnvironment::SpotTestnet};
        spec.environment = environments[below(environments.size())];
        const std::array kinds{PriceKind::Trade, PriceKind::QuoteMidpoint,
                               futures ? PriceKind::FuturesMark : PriceKind::Trade};
        spec.price_kind = kinds[below(kinds.size())];
        const auto receipt = !futures && spec.price_kind == PriceKind::QuoteMidpoint && below(2) == 1;
        const auto assumed = below(2) == 1;
        spec.measurement_clock = receipt ? MeasurementClock::Receipt : MeasurementClock::Exchange;
        spec.timestamp_unit = TimestampUnit::Microseconds;
        spec.availability_policy = assumed ? AvailabilityPolicy::AssumeAvailableAtMeasurement
                                           : AvailabilityPolicy::RequireReceiveTime;
        futures_trials += futures;
        mark_trials += spec.price_kind == PriceKind::FuturesMark;
        receipt_trials += receipt;
        assumed_availability_trials += assumed;

        // Irregular measurements with gaps, bounded receive lags and positive prices.
        const auto count = std::size_t{4} + below(9);
        std::vector<SourceObservation> rows;
        std::vector<Timestamp> grid;
        auto measurement = static_cast<std::int64_t>(below(1'000'000)) - 500'000;
        auto price = static_cast<double>(1 + below(100'000));
        for (std::size_t index = 0; index < count; ++index) {
            measurement += min_step + static_cast<std::int64_t>(below(static_cast<std::uint64_t>(year.count() / 4)));
            const auto lag = (receipt || assumed) ? std::int64_t{0} : static_cast<std::int64_t>(below(6));
            price *= 0.5 + static_cast<double>(below(1001)) / 1000.0;
            SourceObservation row;
            row.symbol = "BTCUSDT";
            row.stream = "property";
            switch (spec.price_kind) {
                case PriceKind::Trade:
                    row.value = TradePrice{price};
                    row.trade_time = measurement;
                    break;
                case PriceKind::QuoteMidpoint:
                    row.value = BestBidAsk{price, price * 1.0001};
                    if (!receipt) {
                        row.event_time = measurement;
                    }
                    break;
                case PriceKind::FuturesMark:
                    row.value = FuturesMark{price};
                    row.event_time = measurement;
                    break;
            }
            if (receipt) {
                row.receive_time = measurement;
            } else if (!assumed) {
                row.receive_time = measurement + lag;
            }
            rows.push_back(std::move(row));
            grid.push_back(Timestamp{Duration{measurement + lag}});
        }

        const auto normalized = normalize(rows, spec);
        const auto* observations = std::get_if<ObservationSeries>(&normalized);
        ASSERT_NE(observations, nullptr);
        const auto sampled = sample_asof(*observations, grid, max_age);
        const auto* prices = std::get_if<PriceSeries>(&sampled);
        ASSERT_NE(prices, nullptr);
        const auto computed = log_returns(*prices);
        const auto* returns = std::get_if<ReturnSeries>(&computed);
        ASSERT_NE(returns, nullptr);

        // Calibrate on the first cutoff_index returns, ignoring any later ones.
        const auto cutoff_index = std::size_t{2} + below(count - 2);
        auto as_of = grid[cutoff_index];
        if (cutoff_index + 1 < count) {
            const auto gap = (grid[cutoff_index + 1] - grid[cutoff_index]).count();
            as_of += Duration{static_cast<Duration::rep>(below(static_cast<std::uint64_t>(gap)))};
        }
        const auto fit_result = fit_gbm(*returns, as_of);
        const auto* fit = std::get_if<GbmFit>(&fit_result);
        ASSERT_NE(fit, nullptr);
        EXPECT_EQ(fit->return_count, cutoff_index);
        EXPECT_EQ(fit->calibration_start, grid.front());
        EXPECT_EQ(fit->calibration_end, grid[cutoff_index]);
        EXPECT_EQ(fit->as_of, as_of);
        EXPECT_EQ(fit->max_age, max_age);
        EXPECT_TRUE(std::isfinite(fit->log_drift_per_year));
        EXPECT_TRUE(std::isfinite(fit->volatility_per_sqrt_year));
        EXPECT_GE(fit->volatility_per_sqrt_year, 0.0);

        // Anchor on a later observed sample from the same dataset.
        const auto first_anchor = (as_of == grid[cutoff_index]) ? cutoff_index : cutoff_index + 1;
        const auto anchor_index = first_anchor + below(count - first_anchor);
        const auto anchor = PriceAnchor{prices->metadata, prices->samples[anchor_index]};
        std::vector<Timestamp> future;
        auto when = anchor.sample.sample_time;
        for (auto steps = below(5); steps > 0; --steps) {
            when += Duration{static_cast<Duration::rep>(1 + below(static_cast<std::uint64_t>(year.count())))};
            future.push_back(when);
        }
        const auto result = simulate_path(*fit, anchor, future, RngSpec{inputs()}, inputs());
        const auto* path = std::get_if<PricePath>(&result);
        ASSERT_NE(path, nullptr);
        ASSERT_EQ(path->points.size(), future.size() + 1);
        EXPECT_EQ(path->points.front().time, anchor.sample.sample_time);
        EXPECT_EQ(path->points.front().price, anchor.sample.observation.price);
        for (std::size_t point = 0; point < path->points.size(); ++point) {
            EXPECT_TRUE(std::isfinite(path->points[point].price));
            EXPECT_GT(path->points[point].price, 0.0);
            if (point > 0) {
                EXPECT_EQ(path->points[point].time, future[point - 1]);
            }
        }
        EXPECT_EQ(path->fit.metadata.source.environment, spec.environment);
        EXPECT_EQ(path->anchor.metadata.source.price_kind, spec.price_kind);
    }
    // The generator must exercise every branch, or the property would be vacuous.
    EXPECT_GT(futures_trials, 15);
    EXPECT_GT(mark_trials, 8);
    EXPECT_GT(receipt_trials, 4);
    EXPECT_GT(assumed_availability_trials, 15);
}

TEST(ResearchGbmScenariosTest, HandlesExtremeTimestampIntervalsAndFlatPrices) {
    auto fit = make_fit(0.0, 0.0);
    fit.calibration_start = Timestamp::min();
    fit.calibration_end = Timestamp::min() + Duration{2};
    fit.as_of = fit.calibration_end;
    const std::array future{Timestamp::max()};
    for (const auto price : {std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::max()}) {
        const auto result = simulate_path(fit, make_anchor(fit, price), future, RngSpec{0}, 0);
        const auto* path = std::get_if<PricePath>(&result);
        ASSERT_NE(path, nullptr);
        ASSERT_EQ(path->points.size(), 2u);
        EXPECT_EQ(path->points.back().time, future.back());
        EXPECT_EQ(path->points.back().price, price);
    }

    fit.log_drift_per_year = 1e-6;
    const auto result = simulate_path(fit, make_anchor(fit, 1.0), future, RngSpec{0}, 0);
    const auto* path = std::get_if<PricePath>(&result);
    ASSERT_NE(path, nullptr);
    const auto span_years =
        static_cast<double>(std::numeric_limits<std::uint64_t>::max() - 2) / year.count();
    EXPECT_NEAR(path->points.back().price, std::exp(1e-6 * span_years), 1e-14);
}

TEST(ResearchGbmScenariosTest, HandlesLargeLogChangesWhenThePriceIsRepresentable) {
    const std::array future{Timestamp{year}};
    for (const auto drift : {-800.0, 800.0}) {
        const auto fit = make_fit(drift, 0.0);
        const auto price = (drift > 0.0) ? 1e-300 : 1e300;
        const auto result = simulate_path(fit, make_anchor(fit, price), future, RngSpec{0}, 0);
        const auto* path = std::get_if<PricePath>(&result);
        ASSERT_NE(path, nullptr);
        const auto expected_log_price = std::log(price) + drift;
        EXPECT_NEAR(std::log(path->points.back().price), expected_log_price, 1e-12);
    }
}

TEST(ResearchGbmScenariosTest, RejectsPriceOverflowAndUnderflowAtTheOffendingPoint) {
    const std::array future{Timestamp{year}, Timestamp{2 * year}};
    for (const auto drift : {-500.0, 500.0}) {
        const auto fit = make_fit(drift, 0.0);
        expect_error(simulate_path(fit, make_anchor(fit), future, RngSpec{0}, 0), Code::NumericalFailure, 2u);
    }
}

} // namespace
