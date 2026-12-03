#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <variant>

#include <gtest/gtest.h>

#include "QuantXCore/research/Observations.hpp"

namespace {

using namespace QuantXCore::research;
using QuantXCore::config::MarketType;
using QuantXCore::data::BookTickerEvent;
using QuantXCore::data::DepthEvent;
using QuantXCore::data::MarketEvent;
using QuantXCore::data::TradeEvent;
using Code = ResearchErrorCode;

template <class Series>
concept CanBorrowObservations = requires(Series&& series) {
    std::forward<Series>(series).observations();
};

template <class Series>
concept CanBorrowMetadata = requires(Series&& series) {
    std::forward<Series>(series).metadata();
};

static_assert(CanBorrowObservations<ObservationSeries&>);
static_assert(CanBorrowObservations<const ObservationSeries&>);
static_assert(!CanBorrowObservations<ObservationSeries>);
static_assert(!CanBorrowObservations<const ObservationSeries>);
static_assert(CanBorrowMetadata<ObservationSeries&>);
static_assert(CanBorrowMetadata<const ObservationSeries&>);
static_assert(!CanBorrowMetadata<ObservationSeries>);
static_assert(!CanBorrowMetadata<const ObservationSeries>);

constexpr Timestamp micros(std::int64_t value) { return Timestamp{Duration{value}}; }

SourceSpec trade_spec() {
    return {
        .dataset_id = "btc-spot-trades-fixture",
        .source = "fixture/aggTrades",
        .symbol = "BTCUSDT",
        .market_type = MarketType::Spot,
        .environment = SourceEnvironment::Synthetic,
        .price_kind = PriceKind::Trade,
        .timestamp_unit = TimestampUnit::Microseconds,
        .measurement_clock = MeasurementClock::Exchange,
        .availability_policy = AvailabilityPolicy::RequireReceiveTime,
    };
}

SourceObservation trade(std::int64_t measured, std::optional<std::int64_t> received,
                        double price, std::optional<std::uint64_t> id = std::nullopt) {
    return {
        .symbol = "BTCUSDT",
        .stream = "aggTrade",
        .value = TradePrice{.price = price},
        .trade_time = measured,
        .receive_time = received,
        .source_id = id,
    };
}

template <class T>
void expect_error(const Result<T>& result, Code code, std::optional<std::size_t> index = {}) {
    const auto* error = std::get_if<ResearchError>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code) << error->message;
    EXPECT_EQ(error->index, index) << error->message;
}

TEST(ResearchTimestampTest, UsesDeclaredUnitsAndPreservesSignedTimes) {
    EXPECT_EQ(std::get<Timestamp>(to_timestamp(-2, TimestampUnit::Seconds)), micros(-2'000'000));
    EXPECT_EQ(std::get<Timestamp>(to_timestamp(1'700'000'000'123, TimestampUnit::Milliseconds)),
              micros(1'700'000'000'123'000));
    EXPECT_EQ(std::get<Timestamp>(to_timestamp(1'735'689'600'123'456, TimestampUnit::Microseconds)),
              micros(1'735'689'600'123'456));
    expect_error(to_timestamp(0, TimestampUnit::Unspecified), Code::InvalidInput);
}

TEST(ResearchTimestampTest, ChecksBothOverflowBoundsBeforeScaling) {
    constexpr auto min = std::numeric_limits<std::int64_t>::min();
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    EXPECT_EQ(std::get<Timestamp>(to_timestamp(min, TimestampUnit::Microseconds)), micros(min));
    EXPECT_EQ(std::get<Timestamp>(to_timestamp(max, TimestampUnit::Microseconds)), micros(max));
    EXPECT_EQ(std::get<Timestamp>(to_timestamp(min / 1'000, TimestampUnit::Milliseconds)),
              micros((min / 1'000) * 1'000));
    EXPECT_EQ(std::get<Timestamp>(to_timestamp(max / 1'000, TimestampUnit::Milliseconds)),
              micros((max / 1'000) * 1'000));
    expect_error(to_timestamp(min / 1'000 - 1, TimestampUnit::Milliseconds), Code::NumericalFailure);
    expect_error(to_timestamp(max / 1'000 + 1, TimestampUnit::Milliseconds), Code::NumericalFailure);
}

TEST(ResearchNormalizationTest, TypedTradePreservesExchangeAndReceiveProvenance) {
    auto spec = trade_spec();
    spec.timestamp_unit = TimestampUnit::Milliseconds;
    const std::array<MarketEvent, 1> events{TradeEvent{
        .symbol = "BTCUSDT", .event_time_ms = 51, .trade_time_ms = 50, .received_time_ms = 53,
        .price = 43'500, .quantity = 0.25, .is_buyer_maker = true, .aggregate_trade_id = 7,
        .first_trade_id = 700, .last_trade_id = 702,
    }};

    const auto result = normalize(events, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(result));
    const auto& series = std::get<ObservationSeries>(result);
    ASSERT_EQ(series.observations().size(), 1u);
    const auto& row = series.observations().front();
    EXPECT_EQ(row.measurement_time, micros(50'000));
    EXPECT_EQ(row.availability_time, micros(53'000));
    EXPECT_EQ(row.trade_time, micros(50'000));
    EXPECT_EQ(row.event_time, micros(51'000));
    EXPECT_EQ(row.receive_time, micros(53'000));
    EXPECT_EQ(row.source_id, 7u);
    EXPECT_EQ(row.stream, "aggTrade");
    const auto& value = std::get<TradePrice>(row.source_value);
    EXPECT_EQ(value.is_buyer_maker, true);
    EXPECT_EQ(value.first_trade_id, 700u);
    EXPECT_EQ(value.last_trade_id, 702u);
    EXPECT_EQ(value.quantity, 0.25);
    EXPECT_DOUBLE_EQ(row.price, 43'500);
}

TEST(ResearchNormalizationTest, ArchiveRequiresAnExplicitAvailabilityAssumption) {
    const std::array rows{trade(100, std::nullopt, 42'000), trade(101, 104, 42'001)};
    auto spec = trade_spec();
    expect_error(normalize(rows, spec), Code::MissingData, 0u);

    spec.availability_policy = AvailabilityPolicy::AssumeAvailableAtMeasurement;
    const auto result = normalize(rows, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(result));
    const auto& series = std::get<ObservationSeries>(result);
    EXPECT_EQ(series.metadata().source.availability_policy, spec.availability_policy);
    EXPECT_EQ(series.observations()[0].availability_time, micros(100));
    EXPECT_FALSE(series.observations()[0].receive_time);
    EXPECT_EQ(series.observations()[1].availability_time, micros(104));
}

TEST(ResearchNormalizationTest, ReceiptClockMustBeSelectedForAnUntimestampedSpotQuote) {
    auto spec = trade_spec();
    spec.timestamp_unit = TimestampUnit::Milliseconds;
    spec.price_kind = PriceKind::QuoteMidpoint;
    const std::array<MarketEvent, 1> events{BookTickerEvent{
        .symbol = "BTCUSDT", .event_time_ms = std::nullopt, .received_time_ms = 53,
        .bid_price = 43'500, .bid_quantity = 0.25, .ask_price = 43'502, .ask_quantity = 0.5,
        .update_id = 123,
    }};
    expect_error(normalize(events, spec), Code::MissingData, 0u);

    spec.measurement_clock = MeasurementClock::Receipt;
    const auto result = normalize(events, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(result));
    const auto& row = std::get<ObservationSeries>(result).observations()[0];
    EXPECT_EQ(row.measurement_time, micros(53'000));
    EXPECT_EQ(row.availability_time, micros(53'000));
    EXPECT_FALSE(row.event_time);
    EXPECT_EQ(row.source_id, 123u);
    EXPECT_DOUBLE_EQ(row.price, 43'501);

    spec.market_type = MarketType::UsdMFutures;
    expect_error(normalize(events, spec), Code::UnsupportedCombination);
}

TEST(ResearchNormalizationTest, RejectsTimestampedSpotQuoteInReceiptClockSeries) {
    auto spec = trade_spec();
    spec.timestamp_unit = TimestampUnit::Milliseconds;
    spec.price_kind = PriceKind::QuoteMidpoint;
    spec.measurement_clock = MeasurementClock::Receipt;
    const std::array<MarketEvent, 1> events{BookTickerEvent{
        .symbol = "BTCUSDT", .event_time_ms = 100, .received_time_ms = 130,
        .bid_price = 43'500, .bid_quantity = 0.25, .ask_price = 43'502, .ask_quantity = 0.5,
        .update_id = 123,
    }};
    expect_error(normalize(events, spec), Code::UnsupportedCombination, 0u);

    spec.measurement_clock = MeasurementClock::Exchange;
    const auto normalized = normalize(events, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(normalized));
    const auto& series = std::get<ObservationSeries>(normalized);
    expect_error(sample_asof(series, std::array{micros(130'000)}, Duration{10'000}), Code::StaleData, 0u);
}

TEST(ResearchNormalizationTest, ExchangeClockQuoteUsesEventTimeAndSafeMidpoint) {
    auto spec = trade_spec();
    spec.price_kind = PriceKind::QuoteMidpoint;
    constexpr auto max = std::numeric_limits<double>::max();
    std::array rows{SourceObservation{
        .symbol = "BTCUSDT", .stream = "bookTicker", .value = BestBidAsk{max / 2, max},
        .event_time = 11, .receive_time = 13,
    }};
    const auto result = normalize(rows, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(result));
    const auto& row = std::get<ObservationSeries>(result).observations()[0];
    EXPECT_EQ(row.measurement_time, micros(11));
    EXPECT_EQ(row.availability_time, micros(13));
    EXPECT_DOUBLE_EQ(row.price, max * 0.75);

    rows[0].value = BestBidAsk{101, 100};
    expect_error(normalize(rows, spec), Code::InvalidInput, 0u);
}

TEST(ResearchNormalizationTest, MarkPricesRequireFuturesAndDistinctProvenance) {
    auto spec = trade_spec();
    spec.price_kind = PriceKind::FuturesMark;
    const std::array rows{SourceObservation{
        .symbol = "BTCUSDT", .stream = "markPrice", .value = FuturesMark{42'100},
        .event_time = 11, .receive_time = 13,
    }};
    expect_error(normalize(rows, spec), Code::UnsupportedCombination);

    spec.market_type = MarketType::UsdMFutures;
    spec.environment = SourceEnvironment::SpotTestnet;
    expect_error(normalize(rows, spec), Code::UnsupportedCombination);
    spec.environment = SourceEnvironment::FuturesTestnet;
    const auto result = normalize(rows, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(result));
    const auto& series = std::get<ObservationSeries>(result);
    EXPECT_EQ(series.metadata().source.environment, SourceEnvironment::FuturesTestnet);
    EXPECT_EQ(series.metadata().source.price_kind, PriceKind::FuturesMark);
    EXPECT_DOUBLE_EQ(series.observations()[0].price, 42'100);
    const std::array trades{trade(11, 13, 42'100)};
    expect_error(normalize(trades, spec), Code::UnsupportedCombination, 0u);
}

TEST(ResearchNormalizationTest, SortsAndDeduplicatesOnlyWithinAnIdentifiedStream) {
    auto spec = trade_spec();
    std::array rows{trade(10, 15, 110, 1), trade(2, 3, 100), trade(10, 12, 110, 1),
                    trade(10, 12, 111, 1), trade(10, 12, 110), trade(10, 12, 110),
                    trade(10, 12, 110, 1)};
    rows[3].stream = "second-feed";
    const auto result = normalize(rows, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(result));
    const auto& series = std::get<ObservationSeries>(result);
    const auto observations = series.observations();
    ASSERT_EQ(observations.size(), 5u);
    EXPECT_EQ(observations[0].source_ordinal, 1u);
    EXPECT_EQ(observations[1].source_ordinal, 2u);
    EXPECT_EQ(observations[1].receive_time, micros(12));
    EXPECT_EQ(observations[2].source_ordinal, 3u);
    EXPECT_EQ(observations[3].source_ordinal, 4u);
    EXPECT_EQ(observations[4].source_ordinal, 5u);
    EXPECT_EQ(series.metadata().first_measurement, micros(2));
    EXPECT_EQ(series.metadata().last_measurement, micros(10));
    EXPECT_EQ(series.metadata().normalization_version, 1u);

    spec.dataset_id.clear();
    rows[3].stream.clear();
    EXPECT_EQ(series.metadata().source.dataset_id, "btc-spot-trades-fixture");
    EXPECT_EQ(series.metadata().source.source, "fixture/aggTrades");
    EXPECT_EQ(observations[2].stream, "second-feed");
}

TEST(ResearchNormalizationTest, DeduplicationPrefersEarliestRecordedReceiptInEitherInputOrder) {
    auto spec = trade_spec();
    spec.availability_policy = AvailabilityPolicy::AssumeAvailableAtMeasurement;
    const auto archive = trade(100, std::nullopt, 110, 1);
    const auto later_receipt = trade(100, 130, 110, 1);
    const auto first_receipt = trade(100, 120, 110, 1);
    const std::array sequences{
        std::array{archive, later_receipt, first_receipt},
        std::array{first_receipt, later_receipt, archive},
    };
    for (const auto& rows : sequences) {
        const auto normalized = normalize(rows, spec);
        ASSERT_TRUE(std::holds_alternative<ObservationSeries>(normalized));
        const auto observations = std::get<ObservationSeries>(normalized).observations();
        ASSERT_EQ(observations.size(), 1u);
        EXPECT_EQ(observations[0].measurement_time, micros(100));
        EXPECT_EQ(observations[0].receive_time, micros(120));
        EXPECT_EQ(observations[0].availability_time, micros(120));
    }
}

TEST(ResearchNormalizationTest, RejectsConflictingDuplicatesAndUnscopedIds) {
    const auto spec = trade_spec();
    std::array rows{trade(10, 11, 100, 0), trade(10, 12, 101, 0)};
    expect_error(normalize(rows, spec), Code::InvalidInput, 1u);
    rows[1] = rows[0];
    rows[1].trade_time = 9;
    expect_error(normalize(rows, spec), Code::InvalidInput, 1u);
    rows[0].stream.clear();
    expect_error(normalize(rows, spec), Code::InvalidInput, 0u);
}

TEST(ResearchNormalizationTest, ReportsMissingImpossibleOrOverflowingTimestamps) {
    auto spec = trade_spec();
    std::array rows{trade(10, 12, 100)};
    rows[0].event_time = 10;
    rows[0].trade_time.reset();
    expect_error(normalize(rows, spec), Code::MissingData, 0u);
    rows[0].trade_time = 13;
    expect_error(normalize(rows, spec), Code::InvalidInput, 0u);
    spec.timestamp_unit = TimestampUnit::Milliseconds;
    rows[0].trade_time = 10;
    rows[0].event_time = std::numeric_limits<std::int64_t>::max();
    expect_error(normalize(rows, spec), Code::NumericalFailure, 0u);
}

TEST(ResearchNormalizationTest, RejectsBadPricesSymbolsAndDatasetMetadata) {
    auto spec = trade_spec();
    std::array rows{trade(10, 11, 100), trade(11, 12, 100)};
    for (double bad_price : {0.0, -1.0, std::numeric_limits<double>::infinity(),
                             std::numeric_limits<double>::quiet_NaN()}) {
        rows[1].value = TradePrice{.price = bad_price};
        expect_error(normalize(rows, spec), Code::InvalidInput, 1u);
    }
    rows[1].value = TradePrice{.price = 100};
    rows[1].symbol = "ETHUSDT";
    expect_error(normalize(rows, spec), Code::InvalidInput, 1u);
    expect_error(normalize(std::span<const SourceObservation>{}, spec), Code::MissingData);
    spec.environment = SourceEnvironment::Unspecified;
    expect_error(normalize(rows, spec), Code::InvalidInput);
    spec.environment = SourceEnvironment::Synthetic;
    spec.source.clear();
    expect_error(normalize(rows, spec), Code::InvalidInput);
}

TEST(ResearchNormalizationTest, TypedMarketEventsRejectOtherUnitsAndDepth) {
    auto spec = trade_spec();
    const std::array<MarketEvent, 1> events{DepthEvent{}};
    expect_error(normalize(events, spec), Code::InvalidInput);
    spec.timestamp_unit = TimestampUnit::Milliseconds;
    expect_error(normalize(events, spec), Code::UnsupportedCombination, 0u);
}

TEST(ResearchSamplingTest, UsesOnlyAvailableObservationsAndBreaksMeasurementTiesByOrdinal) {
    const std::array rows{trade(2, 2, 100), trade(8, 12, 120), trade(8, 9, 130),
                          trade(8, 11, 140), trade(3, 12, 105)};
    const auto normalized = normalize(rows, trade_spec());
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(normalized));
    const auto& series = std::get<ObservationSeries>(normalized);

    const std::array grid{micros(2), micros(8), micros(9), micros(10), micros(11), micros(12)};
    const auto result = sample_asof(series, grid, Duration{6});
    ASSERT_TRUE(std::holds_alternative<PriceSeries>(result));
    const auto& sampled = std::get<PriceSeries>(result);
    ASSERT_EQ(sampled.samples.size(), grid.size());
    const std::array<std::size_t, 6> ordinals{0, 0, 2, 2, 3, 3};
    for (std::size_t index = 0; index < grid.size(); ++index) {
        EXPECT_EQ(sampled.samples[index].sample_time, grid[index]);
        EXPECT_EQ(sampled.samples[index].observation.source_ordinal, ordinals[index]);
    }
    EXPECT_EQ(sampled.samples[2].observation.measurement_time, micros(8));
    EXPECT_EQ(sampled.samples[2].observation.availability_time, micros(9));
    EXPECT_EQ(sampled.metadata.source.dataset_id, series.metadata().source.dataset_id);
    EXPECT_EQ(sampled.max_age, Duration{6});
}

TEST(ResearchSamplingTest, DeduplicatedObservationIsUnavailableBeforeItsRecordedReceipt) {
    auto spec = trade_spec();
    spec.availability_policy = AvailabilityPolicy::AssumeAvailableAtMeasurement;
    const std::array rows{trade(90, 90, 100, 1), trade(100, std::nullopt, 110, 2),
                          trade(100, 120, 110, 2)};
    const auto normalized = normalize(rows, spec);
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(normalized));
    const auto& series = std::get<ObservationSeries>(normalized);

    const std::array grid{micros(100), micros(119), micros(120)};
    const auto result = sample_asof(series, grid, Duration{30});
    ASSERT_TRUE(std::holds_alternative<PriceSeries>(result));
    const auto& samples = std::get<PriceSeries>(result).samples;
    ASSERT_EQ(samples.size(), grid.size());
    EXPECT_EQ(samples[0].observation.source_id, 1u);
    EXPECT_EQ(samples[1].observation.source_id, 1u);
    EXPECT_EQ(samples[2].observation.source_id, 2u);
    EXPECT_EQ(samples[2].observation.receive_time, micros(120));
}

TEST(ResearchSamplingTest, ReportsMissingAndStaleDataAtTheGridIndex) {
    const std::array rows{trade(2, 4, 100), trade(5, 10, 120)};
    const auto normalized = normalize(rows, trade_spec());
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(normalized));
    const auto& series = std::get<ObservationSeries>(normalized);

    expect_error(sample_asof(series, std::array{micros(3)}, Duration{10}), Code::MissingData, 0u);
    expect_error(sample_asof(series, std::array{micros(4), micros(7)}, Duration{4}), Code::StaleData, 1u);
    expect_error(sample_asof(series, std::array{micros(4), micros(4)}, Duration{4}), Code::InvalidInput, 1u);
    expect_error(sample_asof(series, std::array{micros(4)}, Duration{-1}), Code::InvalidInput);
    expect_error(sample_asof(series, {}, Duration{4}), Code::MissingData);
}

TEST(ResearchSamplingTest, ComputesAgeAcrossTheFullSignedTimestampRange) {
    constexpr auto min = std::numeric_limits<std::int64_t>::min();
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    const auto normalized = normalize(std::array{trade(min, min, 100)}, trade_spec());
    ASSERT_TRUE(std::holds_alternative<ObservationSeries>(normalized));
    const auto& series = std::get<ObservationSeries>(normalized);

    EXPECT_TRUE(std::holds_alternative<PriceSeries>(sample_asof(series, std::array{micros(-1)}, Duration{max})));
    expect_error(sample_asof(series, std::array{micros(max)}, Duration{max}), Code::StaleData, 0u);
}

} // namespace
