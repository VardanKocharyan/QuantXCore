#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "QuantXCore/config/BinanceEndpoints.hpp"

namespace QuantXCore::config {
namespace {

static_assert(std::is_trivially_copyable_v<Endpoint>);
static_assert(std::is_trivially_copyable_v<BinanceEndpoints>);
static_assert(noexcept(try_resolve_binance_endpoints(std::declval<const TradingConfig&>())));
static_assert(!noexcept(resolve_binance_endpoints(std::declval<const TradingConfig&>())));
static_assert(noexcept(std::declval<const Endpoint&>() == std::declval<const Endpoint&>()));
static_assert(noexcept(std::declval<const Endpoint&>() != std::declval<const Endpoint&>()));
static_assert(noexcept(std::declval<const BinanceEndpoints&>() ==
                       std::declval<const BinanceEndpoints&>()));
static_assert(noexcept(std::declval<const BinanceEndpoints&>() !=
                       std::declval<const BinanceEndpoints&>()));

std::string expect_invalid_argument_message(const TradingConfig& config) {
    try {
        static_cast<void>(resolve_binance_endpoints(config));
    } catch (const std::invalid_argument& ex) {
        return ex.what();
    }
    ADD_FAILURE() << "Expected std::invalid_argument to be thrown.";
    return {};
}

constexpr auto kConstexprSpotTestnet =
    try_resolve_binance_endpoints(TradingConfig{MarketType::Spot, Environment::SpotTestnet});
static_assert(kConstexprSpotTestnet.has_value());
static_assert(kConstexprSpotTestnet->rest == Endpoint{"testnet.binance.vision", "443"});
static_assert(kConstexprSpotTestnet->market_data_ws ==
              Endpoint{"stream.testnet.binance.vision", "9443"});
static_assert(kConstexprSpotTestnet->depth_snapshot_path == "/api/v3/depth");

constexpr auto kConstexprIncompatible =
    try_resolve_binance_endpoints(TradingConfig{MarketType::Spot, Environment::FuturesTestnet});
static_assert(!kConstexprIncompatible.has_value());

constexpr auto kConstexprInvalidMarket = try_resolve_binance_endpoints(
    TradingConfig{static_cast<MarketType>(99), Environment::Production});
static_assert(!kConstexprInvalidMarket.has_value());

constexpr auto kConstexprInvalidEnv = try_resolve_binance_endpoints(
    TradingConfig{MarketType::Spot, static_cast<Environment>(99)});
static_assert(!kConstexprInvalidEnv.has_value());

TEST(BinanceEndpointsTest, ResolvesSpotTestnetAndDefaultTradingConfig) {
    const TradingConfig default_config{};
    const TradingConfig explicit_config{MarketType::Spot, Environment::SpotTestnet};
    ASSERT_TRUE(default_config.is_valid());
    ASSERT_TRUE(explicit_config.is_valid());

    const BinanceEndpoints expected{
        Endpoint{"testnet.binance.vision", "443"},
        Endpoint{"stream.testnet.binance.vision", "9443"},
        "/api/v3/depth",
    };

    const auto maybe_default = try_resolve_binance_endpoints(default_config);
    ASSERT_TRUE(maybe_default.has_value());
    EXPECT_EQ(*maybe_default, expected);
    EXPECT_EQ(resolve_binance_endpoints(default_config), expected);

    const auto resolved = resolve_binance_endpoints(explicit_config);
    EXPECT_EQ(resolved.rest.host, "testnet.binance.vision");
    EXPECT_EQ(resolved.rest.port, "443");
    EXPECT_EQ(resolved.market_data_ws.host, "stream.testnet.binance.vision");
    EXPECT_EQ(resolved.market_data_ws.port, "9443");
    EXPECT_EQ(resolved.depth_snapshot_path, "/api/v3/depth");
}

TEST(BinanceEndpointsTest, ResolvesSpotProduction) {
    const TradingConfig config{MarketType::Spot, Environment::Production};
    ASSERT_TRUE(config.is_valid());

    const auto maybe = try_resolve_binance_endpoints(config);
    ASSERT_TRUE(maybe.has_value());

    const auto resolved = resolve_binance_endpoints(config);
    EXPECT_EQ(*maybe, resolved);
    EXPECT_EQ(resolved.rest.host, "api.binance.com");
    EXPECT_EQ(resolved.rest.port, "443");
    EXPECT_EQ(resolved.market_data_ws.host, "stream.binance.com");
    EXPECT_EQ(resolved.market_data_ws.port, "9443");
    EXPECT_EQ(resolved.depth_snapshot_path, "/api/v3/depth");
}

TEST(BinanceEndpointsTest, ResolvesFuturesTestnet) {
    const TradingConfig config{MarketType::UsdMFutures, Environment::FuturesTestnet};
    ASSERT_TRUE(config.is_valid());

    const auto maybe = try_resolve_binance_endpoints(config);
    ASSERT_TRUE(maybe.has_value());

    const auto resolved = resolve_binance_endpoints(config);
    EXPECT_EQ(*maybe, resolved);
    EXPECT_EQ(resolved.rest.host, "demo-fapi.binance.com");
    EXPECT_EQ(resolved.rest.port, "443");
    EXPECT_EQ(resolved.market_data_ws.host, "demo-fstream.binance.com");
    EXPECT_EQ(resolved.market_data_ws.port, "443");
    EXPECT_EQ(resolved.depth_snapshot_path, "/fapi/v1/depth");
}

TEST(BinanceEndpointsTest, ResolvesFuturesProduction) {
    const TradingConfig config{MarketType::UsdMFutures, Environment::Production};
    ASSERT_TRUE(config.is_valid());

    const auto maybe = try_resolve_binance_endpoints(config);
    ASSERT_TRUE(maybe.has_value());

    const auto resolved = resolve_binance_endpoints(config);
    EXPECT_EQ(*maybe, resolved);
    EXPECT_EQ(resolved.rest.host, "fapi.binance.com");
    EXPECT_EQ(resolved.rest.port, "443");
    EXPECT_EQ(resolved.market_data_ws.host, "fstream.binance.com");
    EXPECT_EQ(resolved.market_data_ws.port, "443");
    EXPECT_EQ(resolved.depth_snapshot_path, "/fapi/v1/depth");
}

TEST(BinanceEndpointsTest, AllFourValidConfigurationsProduceDistinctHostPairs) {
    const std::array<BinanceEndpoints, 4> all = {
        resolve_binance_endpoints(TradingConfig{MarketType::Spot, Environment::SpotTestnet}),
        resolve_binance_endpoints(TradingConfig{MarketType::Spot, Environment::Production}),
        resolve_binance_endpoints(
            TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}),
        resolve_binance_endpoints(TradingConfig{MarketType::UsdMFutures, Environment::Production}),
    };

    for (std::size_t i = 0; i < all.size(); ++i) {
        for (std::size_t j = i + 1; j < all.size(); ++j) {
            EXPECT_NE(all[i].rest, all[j].rest) << "pair (" << i << ", " << j << ")";
            EXPECT_NE(all[i].rest.host, all[j].rest.host) << "pair (" << i << ", " << j << ")";
            EXPECT_NE(all[i].market_data_ws, all[j].market_data_ws)
                << "pair (" << i << ", " << j << ")";
            EXPECT_NE(all[i].market_data_ws.host, all[j].market_data_ws.host)
                << "pair (" << i << ", " << j << ")";
        }
    }

    EXPECT_EQ(all[0].depth_snapshot_path, all[1].depth_snapshot_path);
    EXPECT_EQ(all[2].depth_snapshot_path, all[3].depth_snapshot_path);
    EXPECT_NE(all[0].depth_snapshot_path, all[2].depth_snapshot_path);
}

TEST(BinanceEndpointsTest, RejectsIncompatibleMarketAndEnvironmentPairs) {
    const TradingConfig mismatched_configs[] = {
        TradingConfig{MarketType::Spot, Environment::FuturesTestnet},
        TradingConfig{MarketType::UsdMFutures, Environment::SpotTestnet},
    };

    for (const auto& config : mismatched_configs) {
        EXPECT_FALSE(config.is_valid());
        EXPECT_FALSE(try_resolve_binance_endpoints(config).has_value());
        const auto message = expect_invalid_argument_message(config);
        EXPECT_NE(message.find("Incompatible"), std::string::npos) << message;
    }
}

TEST(BinanceEndpointsTest, RejectsInvalidMarketTypeEnumValues) {
    const MarketType invalid_markets[] = {
        static_cast<MarketType>(-1),
        static_cast<MarketType>(2),
        static_cast<MarketType>(99),
    };
    const Environment valid_envs[] = {
        Environment::SpotTestnet,
        Environment::FuturesTestnet,
        Environment::Production,
    };

    for (const auto market : invalid_markets) {
        for (const auto env : valid_envs) {
            const TradingConfig config{market, env};
            EXPECT_FALSE(config.is_valid());
            EXPECT_FALSE(try_resolve_binance_endpoints(config).has_value());
            const auto message = expect_invalid_argument_message(config);
            EXPECT_NE(message.find("MarketType"), std::string::npos) << message;
        }
    }
}

TEST(BinanceEndpointsTest, RejectsInvalidEnvironmentEnumValues) {
    const MarketType valid_markets[] = {
        MarketType::Spot,
        MarketType::UsdMFutures,
    };
    const Environment invalid_envs[] = {
        static_cast<Environment>(-1),
        static_cast<Environment>(3),
        static_cast<Environment>(99),
    };

    for (const auto market : valid_markets) {
        for (const auto env : invalid_envs) {
            const TradingConfig config{market, env};
            EXPECT_FALSE(config.is_valid());
            EXPECT_FALSE(try_resolve_binance_endpoints(config).has_value());
            const auto message = expect_invalid_argument_message(config);
            EXPECT_NE(message.find("Environment"), std::string::npos) << message;
        }
    }
}

TEST(BinanceEndpointsTest, RejectsSimultaneouslyInvalidMarketAndEnvironmentWithDistinctMessages) {
    const auto invalid_market_msg = expect_invalid_argument_message(
        TradingConfig{static_cast<MarketType>(-1), Environment::Production});
    const auto invalid_env_msg = expect_invalid_argument_message(
        TradingConfig{MarketType::Spot, static_cast<Environment>(-1)});
    const auto incompatible_msg = expect_invalid_argument_message(
        TradingConfig{MarketType::Spot, Environment::FuturesTestnet});

    EXPECT_NE(invalid_market_msg, invalid_env_msg);
    EXPECT_NE(invalid_market_msg, incompatible_msg);
    EXPECT_NE(invalid_env_msg, incompatible_msg);

    const TradingConfig both_invalid{
        static_cast<MarketType>(-1),
        static_cast<Environment>(-1),
    };
    EXPECT_FALSE(both_invalid.is_valid());
    EXPECT_FALSE(try_resolve_binance_endpoints(both_invalid).has_value());
    EXPECT_EQ(expect_invalid_argument_message(both_invalid), invalid_market_msg);
}

} // namespace
} // namespace QuantXCore::config
