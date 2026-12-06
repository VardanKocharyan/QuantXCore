#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "QuantXCore/research/Gbm.hpp"

namespace QuantXCore::research {

struct PriceAnchor {
    DatasetMetadata metadata;
    PriceSample sample;
};

struct RngSpec {
    explicit constexpr RngSpec(std::uint64_t seed_value, std::uint32_t algorithm_version = 1) noexcept
        : seed(seed_value), version(algorithm_version) {}

    std::uint64_t seed;
    std::uint32_t version;
};

struct PricePoint {
    Timestamp time;
    double price;  // USDT per BTC, in the anchor's price basis.
};

struct PricePath {
    GbmFit fit;
    PriceAnchor anchor;
    RngSpec rng_spec;
    std::uint64_t path_id;
    std::vector<PricePoint> points;
};

// Generate an exact GBM path with independent normal log increments in
// 365-day years. The observed anchor is point zero, followed by strictly
// increasing future times. An empty future grid returns only the anchor.
//
// Fit checks (no index). Every fit returned by fit_gbm passes them.
//  - model_version is 1, max_age is nonnegative, and the metadata is valid in
//    the sense documented for fit_gbm (UnsupportedCombination or InvalidInput).
//  - return_count is at least two (MissingData, as in fit_gbm).
//  - The calibration window is positive, spans at least return_count
//    microseconds, and ends at or before as_of (InvalidInput).
//  - Drift and volatility are finite, with nonnegative volatility (InvalidInput).
// Anchor checks (index 0).
//  - Its metadata is valid and matches the fit in symbol, market, price kind
//    and environment, so Spot and Futures, different price kinds, and
//    Production, Testnet and Synthetic data are never mixed
//    (UnsupportedCombination). Dataset ID, source, clock and availability
//    policy may differ.
//  - Its observation holds the value type of its price kind, and its price is
//    finite and positive.
//  - Its sample time is at or after fit.as_of, it was available at its sample
//    time (MissingData), and its measurement is at most fit.max_age old,
//    inclusive (StaleData).
// Other indexed errors use the output point index.
//
// RNG v1 seeds mt19937_64 with the low and high 32-bit halves of seed, then
// of path_id. Each step uses two engine words for one cosine Box–Muller draw.
// Bitwise replay requires the same build and floating-point math environment.
[[nodiscard]] Result<PricePath> simulate_path(const GbmFit& fit, const PriceAnchor& anchor,
                                             std::span<const Timestamp> future_times,
                                             const RngSpec& rng_spec, std::uint64_t path_id);

} // namespace QuantXCore::research
