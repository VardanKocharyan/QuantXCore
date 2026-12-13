#pragma once

namespace QuantXCore::config {

enum class MarketType {
    Spot,
    UsdMFutures
};

enum class Environment {
    SpotTestnet,
    FuturesTestnet,
    Production
};

/**
 * @brief Logical selection of a Binance market and exchange environment.
 *
 * is_valid() checks only compatibility between these enum values. It does not
 * verify runtime endpoints or component support. In particular, selecting
 * FuturesTestnet does not make the existing Spot OMS support Futures; that is
 * a temporary architectural limitation until market-specific OMS support is
 * implemented.
 */
struct TradingConfig {
    MarketType market_type{MarketType::Spot};
    Environment environment{Environment::SpotTestnet};

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        switch (environment) {
            case Environment::SpotTestnet:
                return market_type == MarketType::Spot;
            case Environment::FuturesTestnet:
                return market_type == MarketType::UsdMFutures;
            case Environment::Production:
                return market_type == MarketType::Spot ||
                       market_type == MarketType::UsdMFutures;
        }
        return false;
    }

    [[nodiscard]] constexpr bool operator==(const TradingConfig&) const noexcept = default;
};

} // namespace QuantXCore::config
