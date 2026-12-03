#pragma once

#include <cstddef>
#include <cstdint>

#include "QuantXCore/research/Returns.hpp"

namespace QuantXCore::research {

struct GbmFit {
    DatasetMetadata metadata;
    Duration max_age{};
    Timestamp as_of{};              // Inclusive cutoff supplied by the caller.
    Timestamp calibration_start{};  // Start of the first included increment.
    Timestamp calibration_end{};    // End of the last included increment.
    std::size_t return_count{};
    double log_drift_per_year{};
    double volatility_per_sqrt_year{};
    std::uint32_t model_version{1};
};

// Fit a constant log-price drift and volatility by maximum likelihood, using
// 365-day years. Include only returns ending at or before as_of. log_returns
// verifies that the observations were available at their respective sample times.
// Require at least two finite returns from ordered, nonoverlapping intervals.
// Gaps contribute no elapsed time.
// Zero volatility is valid. Invalid selected increments carry their input index.
[[nodiscard]] Result<GbmFit> fit_gbm(const ReturnSeries& series, Timestamp as_of);

} // namespace QuantXCore::research
