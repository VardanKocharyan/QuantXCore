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

} // namespace
} // namespace QuantXCore::config
