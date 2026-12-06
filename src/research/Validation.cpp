#include "Validation.hpp"

namespace QuantXCore::research::detail {
namespace {

using Code = ResearchErrorCode;
using config::MarketType;

constexpr bool supported_unit(TimestampUnit unit) noexcept {
    switch (unit) {
        case TimestampUnit::Seconds:
        case TimestampUnit::Milliseconds:
        case TimestampUnit::Microseconds:
            return true;
        case TimestampUnit::Unspecified:
            break;
    }
    return false;
}

} // namespace

std::optional<ResearchError> validate_source_spec(const SourceSpec& spec,
                                                  SourceCompleteness completeness) {
    const auto complete = completeness == SourceCompleteness::Complete;
    if (complete && (spec.dataset_id.empty() || spec.source.empty() || spec.symbol.empty())) {
        return ResearchError{Code::InvalidInput, "Dataset ID, source, and symbol are required"};
    }
    if ((complete && spec.symbol != "BTCUSDT") ||
        (spec.market_type != MarketType::Spot && spec.market_type != MarketType::UsdMFutures)) {
        return ResearchError{Code::UnsupportedCombination, "Expected BTCUSDT Spot or USD-M Futures"};
    }
    if (complete ? !supported_unit(spec.timestamp_unit)
                 : (spec.timestamp_unit != TimestampUnit::Unspecified &&
                    !supported_unit(spec.timestamp_unit))) {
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
            if (complete) {
                return ResearchError{Code::InvalidInput, "A supported source environment is required"};
            }
            break;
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

std::optional<ResearchError> validate_metadata(const DatasetMetadata& metadata) {
    if (metadata.normalization_version != 1) {
        return ResearchError{Code::UnsupportedCombination,
                             "Only research normalization version 1 is supported"};
    }
    if (metadata.first_measurement > metadata.last_measurement) {
        return ResearchError{Code::InvalidInput,
                             "Dataset first measurement must not follow last measurement"};
    }
    return validate_source_spec(metadata.source, SourceCompleteness::Compatible);
}

} // namespace QuantXCore::research::detail
