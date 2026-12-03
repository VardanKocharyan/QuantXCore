#include "QuantXCore/research/Observations.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <string_view>
#include <tuple>
#include <utility>

namespace QuantXCore::research {
namespace {

using Code = ResearchErrorCode;
using config::MarketType;

constexpr std::int64_t microseconds_per_unit(TimestampUnit unit) noexcept {
    switch (unit) {
        case TimestampUnit::Seconds: return 1'000'000;
        case TimestampUnit::Milliseconds: return 1'000;
        case TimestampUnit::Microseconds: return 1;
        case TimestampUnit::Unspecified: return 0;
    }
    return 0;
}

std::optional<ResearchError> validate_source_spec(const SourceSpec& spec) {
    if (spec.dataset_id.empty() || spec.source.empty() || spec.symbol.empty()) {
        return ResearchError{Code::InvalidInput, "Dataset ID, source, and symbol are required"};
    }
    if (spec.symbol != "BTCUSDT" ||
        (spec.market_type != MarketType::Spot && spec.market_type != MarketType::UsdMFutures)) {
        return ResearchError{Code::UnsupportedCombination, "Expected BTCUSDT Spot or USD-M Futures"};
    }
    if (microseconds_per_unit(spec.timestamp_unit) == 0) {
        return ResearchError{Code::InvalidInput, "A supported source timestamp unit is required"};
    }
    if (spec.availability_policy != AvailabilityPolicy::RequireReceiveTime &&
        spec.availability_policy != AvailabilityPolicy::AssumeAvailableAtMeasurement) {
        return ResearchError{Code::InvalidInput, "Unknown availability policy"};
    }

    switch (spec.environment) {
        case SourceEnvironment::Production:
        case SourceEnvironment::Synthetic:
            break;
        case SourceEnvironment::SpotTestnet:
            if (spec.market_type != MarketType::Spot) {
                return ResearchError{Code::UnsupportedCombination, "Spot Testnet requires Spot data"};
            }
            break;
        case SourceEnvironment::FuturesTestnet:
            if (spec.market_type != MarketType::UsdMFutures) {
                return ResearchError{Code::UnsupportedCombination, "Futures Testnet requires Futures data"};
            }
            break;
        case SourceEnvironment::Unspecified:
        default:
            return ResearchError{Code::InvalidInput, "A supported source environment is required"};
    }

    switch (spec.price_kind) {
        case PriceKind::Trade:
        case PriceKind::QuoteMidpoint:
            break;
        case PriceKind::FuturesMark:
            if (spec.market_type != MarketType::UsdMFutures) {
                return ResearchError{Code::UnsupportedCombination, "Mark prices require Futures data"};
            }
            break;
        default:
            return ResearchError{Code::InvalidInput, "Unknown price kind"};
    }
    if (spec.measurement_clock == MeasurementClock::Receipt) {
        if (spec.market_type != MarketType::Spot || spec.price_kind != PriceKind::QuoteMidpoint) {
            return ResearchError{Code::UnsupportedCombination, "Receipt-clock series require Spot quotes"};
        }
    } else if (spec.measurement_clock != MeasurementClock::Exchange) {
        return ResearchError{Code::InvalidInput, "Unknown measurement clock"};
    }
    return std::nullopt;
}

bool positive_price(double price) noexcept {
    return std::isfinite(price) && price > 0.0;
}

bool valid_quantity(std::optional<double> quantity) noexcept {
    return !quantity || (std::isfinite(*quantity) && *quantity >= 0.0);
}

Result<double> normalize_price(const ObservationValue& value, PriceKind kind, std::size_t index) {
    if (const auto* trade = std::get_if<TradePrice>(&value); trade && kind == PriceKind::Trade) {
        if (!positive_price(trade->price) || !valid_quantity(trade->quantity) ||
            (trade->first_trade_id && trade->last_trade_id &&
             *trade->first_trade_id > *trade->last_trade_id)) {
            return ResearchError{Code::InvalidInput, "Invalid trade price, quantity, or ID range", index};
        }
        return trade->price;
    }
    if (const auto* quote = std::get_if<BestBidAsk>(&value); quote && kind == PriceKind::QuoteMidpoint) {
        if (!positive_price(quote->bid) || !positive_price(quote->ask) || quote->bid > quote->ask ||
            !valid_quantity(quote->bid_quantity) || !valid_quantity(quote->ask_quantity)) {
            return ResearchError{Code::InvalidInput, "Invalid or crossed best bid/ask", index};
        }
        return std::midpoint(quote->bid, quote->ask);
    }
    if (const auto* mark = std::get_if<FuturesMark>(&value); mark && kind == PriceKind::FuturesMark) {
        if (!positive_price(mark->price)) {
            return ResearchError{Code::InvalidInput, "Invalid Futures mark price", index};
        }
        return mark->price;
    }
    return ResearchError{Code::UnsupportedCombination, "Observation does not match the dataset price kind", index};
}

Result<Observation> normalize_observation(const SourceObservation& row, const SourceSpec& spec,
                                          std::size_t index) {
    if (row.symbol != spec.symbol) {
        return ResearchError{Code::InvalidInput, "Observation symbol differs from the dataset symbol", index};
    }
    if (row.source_id && row.stream.empty()) {
        return ResearchError{Code::InvalidInput, "A source ID requires its stream scope", index};
    }

    auto price = normalize_price(row.value, spec.price_kind, index);
    if (auto* error = std::get_if<ResearchError>(&price)) {
        return std::move(*error);
    }

    Observation result{
        .measurement_time = {},
        .availability_time = {},
        .price = std::get<double>(price),
        .source_ordinal = index,
        .stream = row.stream,
        .source_value = row.value,
        .trade_time = {},
        .event_time = {},
        .receive_time = {},
        .source_id = row.source_id,
    };
    const std::array times{
        std::pair{row.trade_time, &result.trade_time},
        std::pair{row.event_time, &result.event_time},
        std::pair{row.receive_time, &result.receive_time},
    };
    for (const auto& [source_time, timestamp] : times) {
        if (source_time) {
            auto converted = to_timestamp(*source_time, spec.timestamp_unit);
            if (auto* error = std::get_if<ResearchError>(&converted)) {
                error->index = index;
                return std::move(*error);
            }
            *timestamp = std::get<Timestamp>(converted);
        }
    }

    auto measurement = result.event_time;
    if (spec.measurement_clock == MeasurementClock::Receipt) {
        if (result.event_time) {
            return ResearchError{Code::UnsupportedCombination,
                                 "Timestamped quotes require the exchange clock", index};
        }
        measurement = result.receive_time;
    } else if (spec.price_kind == PriceKind::Trade) {
        measurement = result.trade_time;
    }
    if (!measurement) {
        return ResearchError{Code::MissingData, "Measurement time is missing for the configured clock and price kind", index};
    }
    if (!result.receive_time && spec.availability_policy == AvailabilityPolicy::RequireReceiveTime) {
        return ResearchError{Code::MissingData, "Receive time is required by the availability policy", index};
    }
    result.measurement_time = *measurement;
    result.availability_time = result.receive_time.value_or(*measurement);
    if (result.availability_time < result.measurement_time) {
        return ResearchError{Code::InvalidInput, "Availability precedes measurement", index};
    }
    return result;
}

bool same_source_record(const Observation& left, const Observation& right) {
    return left.trade_time == right.trade_time && left.event_time == right.event_time &&
           left.source_value == right.source_value;
}

} // namespace

Result<Timestamp> to_timestamp(std::int64_t value, TimestampUnit unit) {
    const auto factor = microseconds_per_unit(unit);
    if (factor == 0) {
        return ResearchError{Code::InvalidInput, "A supported source timestamp unit is required"};
    }
    if (value > std::numeric_limits<std::int64_t>::max() / factor ||
        value < std::numeric_limits<std::int64_t>::min() / factor) {
        return ResearchError{Code::NumericalFailure, "Timestamp is outside the signed microsecond range"};
    }
    return Timestamp{Duration{value * factor}};
}

ObservationSeries::ObservationSeries(DatasetMetadata metadata, std::vector<Observation> observations)
    : metadata_(std::move(metadata)), observations_(std::move(observations)) {}

Result<ObservationSeries> normalize(std::span<const SourceObservation> source, const SourceSpec& spec) {
    if (auto error = validate_source_spec(spec)) {
        return std::move(*error);
    }
    if (source.empty()) {
        return ResearchError{Code::MissingData, "Source dataset is empty"};
    }

    std::vector<Observation> observations;
    observations.reserve(source.size());
    std::map<std::pair<std::string_view, std::uint64_t>, std::size_t> seen;
    for (std::size_t index = 0; index < source.size(); ++index) {
        const auto& row = source[index];
        auto converted = normalize_observation(row, spec, index);
        if (auto* error = std::get_if<ResearchError>(&converted)) {
            return std::move(*error);
        }
        auto& observation = std::get<Observation>(converted);
        if (row.source_id) {
            const auto [entry, inserted] = seen.try_emplace({row.stream, *row.source_id}, observations.size());
            if (!inserted) {
                auto& retained = observations[entry->second];
                if (!same_source_record(retained, observation)) {
                    return ResearchError{Code::InvalidInput, "Conflicting observations share a stream and source ID", index};
                }
                if (observation.receive_time &&
                    (!retained.receive_time || *observation.receive_time < *retained.receive_time)) {
                    retained = std::move(observation);
                }
                continue;
            }
        }
        observations.push_back(std::move(observation));
    }

    std::sort(observations.begin(), observations.end(), [](const auto& left, const auto& right) {
        return std::tie(left.measurement_time, left.source_ordinal) <
               std::tie(right.measurement_time, right.source_ordinal);
    });
    DatasetMetadata metadata{spec, observations.front().measurement_time, observations.back().measurement_time};
    return ObservationSeries{std::move(metadata), std::move(observations)};
}

Result<ObservationSeries> normalize(std::span<const data::MarketEvent> source, const SourceSpec& spec) {
    if (spec.timestamp_unit != TimestampUnit::Milliseconds) {
        return ResearchError{Code::InvalidInput, "Typed market events require Unix milliseconds"};
    }

    std::vector<SourceObservation> rows;
    rows.reserve(source.size());
    for (std::size_t index = 0; index < source.size(); ++index) {
        if (const auto* trade = std::get_if<data::TradeEvent>(&source[index])) {
            rows.push_back({
                .symbol = trade->symbol,
                .stream = "aggTrade",
                .value = TradePrice{trade->price, trade->quantity, trade->is_buyer_maker,
                                    trade->first_trade_id, trade->last_trade_id},
                .trade_time = trade->trade_time_ms,
                .event_time = trade->event_time_ms,
                .receive_time = trade->received_time_ms,
                .source_id = trade->aggregate_trade_id,
            });
        } else if (const auto* quote = std::get_if<data::BookTickerEvent>(&source[index])) {
            rows.push_back({
                .symbol = quote->symbol,
                .stream = "bookTicker",
                .value = BestBidAsk{quote->bid_price, quote->ask_price, quote->bid_quantity, quote->ask_quantity},
                .event_time = quote->event_time_ms,
                .receive_time = quote->received_time_ms,
                .source_id = quote->update_id,
            });
        } else {
            return ResearchError{Code::UnsupportedCombination, "Market depth is not a price observation", index};
        }
    }
    return normalize(rows, spec);
}

} // namespace QuantXCore::research
