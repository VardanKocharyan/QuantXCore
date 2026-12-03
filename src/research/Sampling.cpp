#include "QuantXCore/research/Observations.hpp"

#include <algorithm>
#include <cstdint>
#include <tuple>
#include <vector>

namespace QuantXCore::research {

Result<PriceSeries> sample_asof(const ObservationSeries& series, std::span<const Timestamp> grid,
                                Duration max_age) {
    using Code = ResearchErrorCode;
    if (max_age < Duration::zero()) {
        return ResearchError{Code::InvalidInput, "Max age must be nonnegative"};
    }
    if (grid.empty()) {
        return ResearchError{Code::MissingData, "Sampling grid is empty"};
    }
    for (std::size_t index = 1; index < grid.size(); ++index) {
        if (grid[index] <= grid[index - 1]) {
            return ResearchError{Code::InvalidInput, "Sampling grid must be strictly increasing", index};
        }
    }

    std::vector<const Observation*> by_availability;
    by_availability.reserve(series.observations().size());
    for (const auto& observation : series.observations()) {
        by_availability.push_back(&observation);
    }
    std::sort(by_availability.begin(), by_availability.end(), [](const auto* left, const auto* right) {
        return left->availability_time < right->availability_time;
    });

    PriceSeries prices{series.metadata(), max_age, {}};
    prices.samples.reserve(grid.size());
    auto next = by_availability.begin();
    const Observation* latest = nullptr;
    for (std::size_t index = 0; index < grid.size(); ++index) {
        const auto sample_time = grid[index];
        // Normalization guarantees measurement_time <= availability_time.
        while (next != by_availability.end() && (*next)->availability_time <= sample_time) {
            const auto* candidate = *next++;
            if (!latest || std::tie(latest->measurement_time, latest->source_ordinal) <
                               std::tie(candidate->measurement_time, candidate->source_ordinal)) {
                latest = candidate;
            }
        }
        if (!latest) {
            return ResearchError{Code::MissingData, "No observation is available at the sample time", index};
        }

        // The nonnegative distance can span the entire int64_t timestamp range.
        const auto age = static_cast<std::uint64_t>(sample_time.time_since_epoch().count()) -
                         static_cast<std::uint64_t>(latest->measurement_time.time_since_epoch().count());
        if (age > static_cast<std::uint64_t>(max_age.count())) {
            return ResearchError{Code::StaleData, "Latest available measurement exceeds max age", index};
        }
        prices.samples.push_back({sample_time, *latest});
    }
    return prices;
}

} // namespace QuantXCore::research
