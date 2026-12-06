#include "QuantXCore/research/GbmScenarios.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>
#include <optional>
#include <random>
#include <utility>
#include <variant>

#include "TimeDifference.hpp"
#include "Validation.hpp"

namespace QuantXCore::research {
namespace {

std::optional<ResearchError> validate_fit(const GbmFit& fit) {
    using Code = ResearchErrorCode;
    if (fit.model_version != 1) {
        return ResearchError{Code::UnsupportedCombination, "Only GBM model version 1 is supported"};
    }
    if (fit.max_age < Duration::zero()) {
        return ResearchError{Code::InvalidInput, "Max age must be nonnegative"};
    }
    if (auto error = detail::validate_metadata(fit.metadata)) {
        return error;
    }
    // The same condition fit_gbm reports as missing calibration data.
    if (fit.return_count < 2) {
        return ResearchError{Code::MissingData, "GBM fit requires at least two calibrated returns"};
    }
    if (fit.calibration_start >= fit.calibration_end) {
        return ResearchError{Code::InvalidInput, "GBM calibration window must be positive"};
    }
    // Each return spans at least one microsecond, and returns do not overlap.
    if (detail::elapsed_microseconds(fit.calibration_start, fit.calibration_end) <
        static_cast<std::uint64_t>(fit.return_count)) {
        return ResearchError{Code::InvalidInput,
                             "GBM calibration window is too short for its return count"};
    }
    if (fit.calibration_end > fit.as_of) {
        return ResearchError{Code::InvalidInput, "GBM calibration end must not follow the fit cutoff"};
    }
    if (!std::isfinite(fit.log_drift_per_year) ||
        !std::isfinite(fit.volatility_per_sqrt_year) || fit.volatility_per_sqrt_year < 0.0) {
        return ResearchError{Code::InvalidInput,
                             "GBM log drift and volatility must be finite, with nonnegative volatility"};
    }
    return std::nullopt;
}

bool holds_price_kind(const ObservationValue& value, PriceKind kind) noexcept {
    switch (kind) {
        case PriceKind::Trade: return std::holds_alternative<TradePrice>(value);
        case PriceKind::QuoteMidpoint: return std::holds_alternative<BestBidAsk>(value);
        case PriceKind::FuturesMark: return std::holds_alternative<FuturesMark>(value);
    }
    return false;
}

constexpr double open_uniform(std::uint64_t word) noexcept {
    return (static_cast<double>(word >> 12) + 0.5) * 0x1p-52;
}

double standard_normal(std::mt19937_64& engine) {
    const auto radius_uniform = open_uniform(engine());
    const auto angle_uniform = open_uniform(engine());
    return std::sqrt(-2.0 * std::log(radius_uniform)) *
           std::cos(2.0 * std::numbers::pi * angle_uniform);
}

} // namespace

Result<PricePath> simulate_path(const GbmFit& fit, const PriceAnchor& anchor,
                                std::span<const Timestamp> future_times,
                                const RngSpec& rng_spec, std::uint64_t path_id) {
    using Code = ResearchErrorCode;
    if (rng_spec.version != 1) {
        return ResearchError{Code::UnsupportedCombination, "Only GBM RNG version 1 is supported"};
    }
    if (auto error = validate_fit(fit)) {
        return std::move(*error);
    }
    if (auto error = detail::validate_metadata(anchor.metadata)) {
        error->index = 0;
        return std::move(*error);
    }
    // Spot and Futures data, prices of different kinds, and Production, Testnet
    // and Synthetic runs must never be mixed in one path.
    const auto& fitted_source = fit.metadata.source;
    const auto& anchor_source = anchor.metadata.source;
    if (anchor_source.symbol != fitted_source.symbol ||
        anchor_source.market_type != fitted_source.market_type ||
        anchor_source.price_kind != fitted_source.price_kind ||
        anchor_source.environment != fitted_source.environment) {
        return ResearchError{Code::UnsupportedCombination,
                             "Anchor must match the fitted symbol, market, price kind and environment", 0};
    }
    const auto& observation = anchor.sample.observation;
    if (!holds_price_kind(observation.source_value, anchor_source.price_kind)) {
        return ResearchError{Code::UnsupportedCombination,
                             "Anchor observation does not match the dataset price kind", 0};
    }
    const auto anchor_price = observation.price;
    auto previous_time = anchor.sample.sample_time;
    if (!std::isfinite(anchor_price) || anchor_price <= 0.0) {
        return ResearchError{Code::InvalidInput, "Anchor price must be finite and positive", 0};
    }
    if (previous_time < fit.as_of) {
        return ResearchError{Code::InvalidInput, "Anchor sample time precedes the fit cutoff", 0};
    }
    if (observation.availability_time < observation.measurement_time) {
        return ResearchError{Code::InvalidInput, "Anchor availability precedes measurement", 0};
    }
    if (observation.availability_time > previous_time) {
        return ResearchError{Code::MissingData, "Anchor observation is unavailable at its sample time", 0};
    }
    // Same inclusive rule as log_returns. Measurement <= availability <= sample
    // time here, so the unsigned distance cannot wrap.
    const auto age = detail::elapsed_microseconds(observation.measurement_time, previous_time);
    if (age > static_cast<std::uint64_t>(fit.max_age.count())) {
        return ResearchError{Code::StaleData, "Anchor observation exceeds the fit max age", 0};
    }

    auto path = PricePath{fit, anchor, rng_spec, path_id, {}};
    if (future_times.size() >= path.points.max_size()) {
        return ResearchError{Code::InvalidInput, "Future grid exceeds the maximum path size"};
    }
    path.points.reserve(future_times.size() + 1);
    path.points.push_back({previous_time, anchor_price});
    if (future_times.empty()) {
        return path;
    }

    std::seed_seq seed{
        static_cast<std::uint32_t>(rng_spec.seed),
        static_cast<std::uint32_t>(rng_spec.seed >> 32),
        static_cast<std::uint32_t>(path_id),
        static_cast<std::uint32_t>(path_id >> 32),
    };
    std::mt19937_64 engine{seed};
    constexpr long double microseconds_per_year =
        std::chrono::duration_cast<Duration>(std::chrono::days{365}).count();
    constexpr auto max_price = std::numeric_limits<double>::max();
    const auto initial_price = static_cast<long double>(anchor_price);
    auto log_change = 0.0L;
    for (const auto time : future_times) {
        const auto index = path.points.size();
        if (time <= previous_time) {
            return ResearchError{Code::InvalidInput, "Path times must be strictly increasing after the anchor", index};
        }
        const auto elapsed = detail::elapsed_microseconds(previous_time, time);
        const auto years = elapsed / microseconds_per_year;
        const auto shock = standard_normal(engine);
        log_change += fit.log_drift_per_year * years +
                      fit.volatility_per_sqrt_year * std::sqrt(years) * shock;

        // Accumulate unrounded log changes. The absolute log form also works
        // when the scale falls outside the floating-point range on its own.
        const auto scale = std::exp(log_change);
        const auto price = std::isnormal(scale) ? initial_price * scale
                                                : std::exp(std::log(initial_price) + log_change);
        if (!(price > 0.0L && price <= max_price)) {
            return ResearchError{Code::NumericalFailure, "Simulated price is outside the finite double range", index};
        }
        const auto rounded_price = static_cast<double>(price);
        if (rounded_price == 0.0) {
            return ResearchError{Code::NumericalFailure, "Simulated price rounds to zero", index};
        }
        path.points.push_back({time, rounded_price});
        previous_time = time;
    }

    return path;
}

} // namespace QuantXCore::research
