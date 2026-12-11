#pragma once

#include <optional>
#include <stdexcept>
#include <string_view>

#include "QuantXCore/config/TradingConfig.hpp"

namespace QuantXCore::config {

/// Network host and TCP port for a single Binance service endpoint.
struct Endpoint {
    std::string_view host{};
    std::string_view port{};

    [[nodiscard]] constexpr bool operator==(const Endpoint&) const noexcept = default;
};

/// Resolved Binance REST, market-data WebSocket, and depth snapshot endpoints
/// for a validated `TradingConfig`.
struct BinanceEndpoints {
    Endpoint rest{};
    Endpoint market_data_ws{};
    std::string_view depth_snapshot_path{};

    [[nodiscard]] constexpr bool operator==(const BinanceEndpoints&) const noexcept = default;
};

namespace detail {

[[nodiscard]] constexpr bool is_known_market_type(MarketType market_type) noexcept {
    switch (market_type) {
        case MarketType::Spot:
        case MarketType::UsdMFutures:
            return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_known_environment(Environment environment) noexcept {
    switch (environment) {
        case Environment::SpotTestnet:
        case Environment::FuturesTestnet:
        case Environment::Production:
            return true;
    }
    return false;
}

} // namespace detail

/// Non-throwing resolver for Binance endpoints.
///
/// Returns `std::nullopt` for any invalid enum value or incompatible
/// `(market_type, environment)` combination.
[[nodiscard]] constexpr std::optional<BinanceEndpoints>
try_resolve_binance_endpoints(const TradingConfig& config) noexcept {
    switch (config.market_type) {
        case MarketType::Spot:
            switch (config.environment) {
                case Environment::SpotTestnet:
                    return BinanceEndpoints{
                        Endpoint{"testnet.binance.vision", "443"},
                        Endpoint{"stream.testnet.binance.vision", "9443"},
                        "/api/v3/depth",
                    };
                case Environment::Production:
                    return BinanceEndpoints{
                        Endpoint{"api.binance.com", "443"},
                        Endpoint{"stream.binance.com", "9443"},
                        "/api/v3/depth",
                    };
                case Environment::FuturesTestnet:
                    return std::nullopt;
            }
            return std::nullopt;

        case MarketType::UsdMFutures:
            switch (config.environment) {
                case Environment::FuturesTestnet:
                    return BinanceEndpoints{
                        Endpoint{"demo-fapi.binance.com", "443"},
                        Endpoint{"demo-fstream.binance.com", "443"},
                        "/fapi/v1/depth",
                    };
                case Environment::Production:
                    return BinanceEndpoints{
                        Endpoint{"fapi.binance.com", "443"},
                        Endpoint{"fstream.binance.com", "443"},
                        "/fapi/v1/depth",
                    };
                case Environment::SpotTestnet:
                    return std::nullopt;
            }
            return std::nullopt;
    }

    return std::nullopt;
}

/// Throwing resolver for Binance endpoints.
///
/// Throws `std::invalid_argument` if `config.market_type` or `config.environment`
/// holds an invalid enum value, or if the `(market_type, environment)` pair is
/// incompatible.
[[nodiscard]] inline BinanceEndpoints resolve_binance_endpoints(const TradingConfig& config) {
    if (!detail::is_known_market_type(config.market_type)) {
        throw std::invalid_argument("Unsupported Binance MarketType enum value.");
    }
    if (!detail::is_known_environment(config.environment)) {
        throw std::invalid_argument("Unsupported Binance Environment enum value.");
    }

    const auto endpoints = try_resolve_binance_endpoints(config);
    if (!endpoints.has_value()) {
        throw std::invalid_argument(
            "Incompatible Binance TradingConfig: market_type and environment do not match.");
    }
    return *endpoints;
}

} // namespace QuantXCore::config
