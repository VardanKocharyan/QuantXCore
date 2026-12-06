#include "QuantXCore/research/Gbm.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include "TimeDifference.hpp"
#include "Validation.hpp"

namespace QuantXCore::research {

Result<GbmFit> fit_gbm(const ReturnSeries& series, Timestamp as_of) {
    using Code = ResearchErrorCode;
    // Reject provenance that simulate_path would later refuse, so every fit
    // returned here can seed a path.
    if (auto error = detail::validate_metadata(series.metadata)) {
        return std::move(*error);
    }
    if (series.max_age < Duration::zero()) {
        return ResearchError{Code::InvalidInput, "Max age must be nonnegative"};
    }
    auto count = std::size_t{0};
    auto calibration_start = Timestamp{};
    auto calibration_end = Timestamp{};
    auto total_return = 0.0L;
    auto total_microseconds = 0.0L;
    for (std::size_t index = 0; index < series.returns.size(); ++index) {
        const auto& increment = series.returns[index];
        if (increment.end_time > as_of) {
            continue;
        }
        if (!std::isfinite(increment.log_return)) {
            return ResearchError{Code::InvalidInput, "Log return must be finite", index};
        }
        if (increment.elapsed <= Duration::zero() || increment.end_time <= increment.start_time) {
            return ResearchError{Code::InvalidInput, "Return interval must be positive", index};
        }
        const auto elapsed = detail::elapsed_microseconds(increment.start_time, increment.end_time);
        if (elapsed != static_cast<std::uint64_t>(increment.elapsed.count())) {
            return ResearchError{Code::InvalidInput, "Elapsed time does not match return endpoints", index};
        }
        if (count > 0 && increment.start_time < calibration_end) {
            return ResearchError{Code::InvalidInput, "Return intervals must be ordered and nonoverlapping", index};
        }
        if (count == 0) {
            calibration_start = increment.start_time;
        }
        calibration_end = increment.end_time;
        ++count;
        total_return += increment.log_return;
        total_microseconds += elapsed;
    }
    if (count < 2) {
        return ResearchError{Code::MissingData, "GBM calibration requires at least two log returns by the cutoff"};
    }

    // Center the returns in microseconds before converting the fitted rates to
    // years. This avoids rounding each irregular interval to binary64 years.
    const auto drift_per_microsecond = total_return / total_microseconds;
    auto squared_residuals = 0.0L;
    for (const auto& increment : series.returns) {
        if (increment.end_time <= as_of) {
            const auto microseconds = static_cast<long double>(increment.elapsed.count());
            const auto residual = increment.log_return - drift_per_microsecond * microseconds;
            squared_residuals += residual * residual / microseconds;
        }
    }

    constexpr long double microseconds_per_year =
        std::chrono::duration_cast<Duration>(std::chrono::days{365}).count();
    const auto log_drift = drift_per_microsecond * microseconds_per_year;
    const auto variance = (squared_residuals / count) * microseconds_per_year;
    const auto volatility = std::sqrt(variance);
    constexpr auto max_parameter = std::numeric_limits<double>::max();
    if (!std::isfinite(log_drift) || std::abs(log_drift) > max_parameter ||
        !std::isfinite(volatility) || volatility > max_parameter) {
        return ResearchError{Code::NumericalFailure, "GBM parameters are outside the finite double range"};
    }

    return GbmFit{
        .metadata = series.metadata,
        .max_age = series.max_age,
        .as_of = as_of,
        .calibration_start = calibration_start,
        .calibration_end = calibration_end,
        .return_count = count,
        .log_drift_per_year = static_cast<double>(log_drift),
        .volatility_per_sqrt_year = static_cast<double>(volatility),
    };
}

} // namespace QuantXCore::research
