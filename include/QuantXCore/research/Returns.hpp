#pragma once

#include <chrono>
#include <ratio>
#include <vector>

#include "QuantXCore/research/Observations.hpp"

namespace QuantXCore::research {

struct LogReturn {
    Timestamp start_time{};
    Timestamp end_time{};
    Duration elapsed{};  // Signed microseconds, positive for every computed return.
    double log_return{};  // Dimensionless natural log of the endpoint price ratio.

    // Research time convention: one year is exactly 365 days.
    [[nodiscard]] double elapsed_years() const noexcept {
        using Year = std::chrono::duration<double, std::ratio<31'536'000>>;
        return Year{elapsed}.count();
    }
};

struct ReturnSeries {
    DatasetMetadata metadata;
    Duration max_age{};
    std::vector<LogReturn> returns;
};

// Compute one return per adjacent pair of strictly increasing sample times.
// Requires at least two samples with finite positive prices and observations
// that were available and within max_age at their respective sample times.
// Irregular intervals and fresh carried-forward samples are allowed.
// Errors from a sample or its preceding interval carry that sample's index.
[[nodiscard]] Result<ReturnSeries> log_returns(const PriceSeries& prices);

} // namespace QuantXCore::research
