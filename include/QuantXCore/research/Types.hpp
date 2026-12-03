#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ratio>
#include <string>
#include <variant>

#include "QuantXCore/config/TradingConfig.hpp"

namespace QuantXCore::research {

using Duration = std::chrono::duration<std::int64_t, std::micro>;
using Timestamp = std::chrono::sys_time<Duration>;

enum class TimestampUnit { Unspecified, Seconds, Milliseconds, Microseconds };
enum class PriceKind { Trade, QuoteMidpoint, FuturesMark };
// The receipt clock is for Spot quotes without an exchange event time.
enum class MeasurementClock { Exchange, Receipt };
// The assumption supplies availability when an observation has no recorded receipt.
enum class AvailabilityPolicy { RequireReceiveTime, AssumeAvailableAtMeasurement };
enum class SourceEnvironment { Unspecified, Production, SpotTestnet, FuturesTestnet, Synthetic };

enum class ResearchErrorCode {
    InvalidInput,
    UnsupportedCombination,
    MissingData,
    StaleData,
    NumericalFailure,
};

struct ResearchError {
    ResearchErrorCode code{ResearchErrorCode::InvalidInput};
    std::string message;
    std::optional<std::size_t> index{};  // Zero-based source row, grid point, or sample.
};

template <class T>
using Result = std::variant<T, ResearchError>;

// Converts a signed Unix timestamp to microseconds using the declared unit.
[[nodiscard]] Result<Timestamp> to_timestamp(std::int64_t value, TimestampUnit unit);

struct SourceSpec {
    std::string dataset_id;
    std::string source;  // Feed, archive, or other artifact reference.
    std::string symbol;
    config::MarketType market_type{config::MarketType::Spot};
    SourceEnvironment environment{SourceEnvironment::Unspecified};
    PriceKind price_kind{PriceKind::Trade};
    TimestampUnit timestamp_unit{TimestampUnit::Unspecified};
    MeasurementClock measurement_clock{MeasurementClock::Exchange};
    AvailabilityPolicy availability_policy{AvailabilityPolicy::RequireReceiveTime};
};

struct DatasetMetadata {
    SourceSpec source;
    Timestamp first_measurement{};
    Timestamp last_measurement{};  // Inclusive coverage of the retained observations.
    std::uint32_t normalization_version{1};
};

} // namespace QuantXCore::research
