#include <array>

#include <gtest/gtest.h>

#include "QuantXCore/config/TradingConfig.hpp"

namespace QuantXCore::config {
namespace {

TEST(TradingConfigTest, DefaultsToValidSpotTestnet) {
    const TradingConfig config;

    EXPECT_EQ(config.market_type, MarketType::Spot);
    EXPECT_EQ(config.environment, Environment::SpotTestnet);
    EXPECT_TRUE(config.is_valid());
}

TEST(TradingConfigTest, AcceptsMatchingTestnetEnvironments) {
    EXPECT_TRUE((TradingConfig{MarketType::Spot, Environment::SpotTestnet}.is_valid()));
    EXPECT_TRUE((TradingConfig{MarketType::UsdMFutures,
                               Environment::FuturesTestnet}.is_valid()));
}

TEST(TradingConfigTest, AcceptsProductionForEitherMarket) {
    EXPECT_TRUE((TradingConfig{MarketType::Spot, Environment::Production}.is_valid()));
    EXPECT_TRUE((TradingConfig{MarketType::UsdMFutures,
                               Environment::Production}.is_valid()));
}

TEST(TradingConfigTest, RejectsMismatchedTestnetEnvironments) {
    EXPECT_FALSE((TradingConfig{MarketType::Spot,
                                Environment::FuturesTestnet}.is_valid()));
    EXPECT_FALSE((TradingConfig{MarketType::UsdMFutures,
                                Environment::SpotTestnet}.is_valid()));
}

TEST(TradingConfigTest, EqualityIsConstexprEquivalenceRelation) {
    constexpr TradingConfig spot_testnet{MarketType::Spot, Environment::SpotTestnet};
    constexpr TradingConfig spot_prod{MarketType::Spot, Environment::Production};
    constexpr TradingConfig futures_testnet{MarketType::UsdMFutures, Environment::FuturesTestnet};

    static_assert(spot_testnet == TradingConfig{});
    static_assert(spot_testnet != spot_prod);
    static_assert(spot_testnet != futures_testnet);

    const std::array<MarketType, 4> markets = {
        MarketType::Spot,
        MarketType::UsdMFutures,
        static_cast<MarketType>(-1),
        static_cast<MarketType>(99),
    };
    const std::array<Environment, 5> environments = {
        Environment::SpotTestnet,
        Environment::FuturesTestnet,
        Environment::Production,
        static_cast<Environment>(-1),
        static_cast<Environment>(99),
    };

    for (const auto m1 : markets) {
        for (const auto e1 : environments) {
            const TradingConfig a{m1, e1};
            EXPECT_EQ(a, a);
            EXPECT_FALSE(a != a);

            for (const auto m2 : markets) {
                for (const auto e2 : environments) {
                    const TradingConfig b{m2, e2};
                    const bool expected_equal = (m1 == m2) && (e1 == e2);
                    EXPECT_EQ(a == b, expected_equal);
                    EXPECT_EQ(b == a, expected_equal);
                    EXPECT_EQ(a != b, !expected_equal);
                }
            }
        }
    }
}

} // namespace
} // namespace QuantXCore::config
