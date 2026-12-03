#include "QuantXCore/research/Returns.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "TimeDifference.hpp"

namespace QuantXCore::research {
namespace {

double log_price_ratio(double start, double end) {
    const auto change = end - start;
    // Nearby prices can have identical rounded logs. Their difference is exact
    // within a factor of two, and the relative change is safe to divide here.
    if (std::abs(change) <= std::min(start, end)) {
        return std::log1p(change / start);
    }
    // The ratio of widely separated finite prices can overflow or underflow.
    return std::log(end) - std::log(start);
}

} // namespace

Result<ReturnSeries> log_returns(const PriceSeries& prices) {
    using Code = ResearchErrorCode;
    if (prices.max_age < Duration::zero()) {
        return ResearchError{Code::InvalidInput, "Max age must be nonnegative"};
    }
    if (prices.samples.size() < 2) {
        return ResearchError{Code::MissingData, "At least two price samples are required"};
    }

    ReturnSeries result{prices.metadata, prices.max_age, {}};
    result.returns.reserve(prices.samples.size() - 1);
    for (std::size_t index = 0; index < prices.samples.size(); ++index) {
        const auto& sample = prices.samples[index];
        const auto& observation = sample.observation;
        if (!std::isfinite(observation.price) || observation.price <= 0.0) {
            return ResearchError{Code::InvalidInput, "Sample price must be finite and positive", index};
        }
        if (observation.availability_time < observation.measurement_time) {
            return ResearchError{Code::InvalidInput, "Availability precedes measurement", index};
        }
        if (observation.availability_time > sample.sample_time) {
            return ResearchError{Code::MissingData, "Observation is unavailable at the sample time", index};
        }
        const auto age = detail::elapsed_microseconds(observation.measurement_time, sample.sample_time);
        if (age > static_cast<std::uint64_t>(prices.max_age.count())) {
            return ResearchError{Code::StaleData, "Sample observation exceeds max age", index};
        }
        if (index == 0) {
            continue;
        }

        const auto& previous = prices.samples[index - 1];
        if (sample.sample_time <= previous.sample_time) {
            return ResearchError{Code::InvalidInput, "Sample times must be strictly increasing", index};
        }
        const auto elapsed = detail::elapsed_microseconds(previous.sample_time, sample.sample_time);
        if (elapsed > static_cast<std::uint64_t>(Duration::max().count())) {
            return ResearchError{Code::NumericalFailure, "Return interval exceeds the signed microsecond range", index};
        }
        const auto value = log_price_ratio(previous.observation.price, observation.price);
        if (!std::isfinite(value)) {
            return ResearchError{Code::NumericalFailure, "Log return is not finite", index};
        }
        result.returns.push_back({previous.sample_time, sample.sample_time,
                                  Duration{static_cast<Duration::rep>(elapsed)}, value});
    }
    return result;
}

} // namespace QuantXCore::research
