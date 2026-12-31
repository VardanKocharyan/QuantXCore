#include <array>
#include <cstddef>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"

using namespace quantxcore::execution;

TEST(BinanceOmsTest, HmacSha256SignatureValidation) {
    // Official Binance API Documentation Example Test Vector
    std::string secret = "NhqMzO6wJg8M19SCFvtltZ2fc5y41M20RkyTOtTxA0dnhOEZEYgAeMfdT6p3cnwY";
    std::string query = "symbol=LTCBTC&side=BUY&type=LIMIT&timeInForce=GTC&quantity=1&price=0.1&timestamp=1499827319559";

    std::string expected_sig = "02cdc70b7c570b64a2f683339c2f48c77a678489a1346c42f0b0ca0e0e2c82a0";
    std::string actual_sig = BinanceOmsClient::hmac_sha256(secret, query);

    EXPECT_EQ(actual_sig, expected_sig);
}

TEST(BinanceOmsClientEndpointConfigTest, DefaultConfigUsesSpotTestnet) {
    const BinanceOmsClient client("test-api-key", "test-api-secret");
    ASSERT_TRUE(client.trading_config().has_value());
    EXPECT_EQ(client.trading_config()->market_type, QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(client.trading_config()->environment, QuantXCore::config::Environment::SpotTestnet);
    EXPECT_EQ(client.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"testnet.binance.vision", "443"}));

    const BinanceOmsClient braced_default_client("test-api-key", "test-api-secret", {});
    ASSERT_TRUE(braced_default_client.trading_config().has_value());
    EXPECT_EQ(braced_default_client.trading_config()->market_type,
              QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(braced_default_client.trading_config()->environment,
              QuantXCore::config::Environment::SpotTestnet);
    EXPECT_EQ(braced_default_client.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"testnet.binance.vision", "443"}));
}

TEST(BinanceOmsClientEndpointConfigTest, ResolvesAllFourValidConfigurations) {
    struct ValidCase {
        QuantXCore::config::MarketType market;
        QuantXCore::config::Environment environment;
        QuantXCore::config::Endpoint expected_endpoint;
    };

    const std::array<ValidCase, 4> cases = {{
        {QuantXCore::config::MarketType::Spot,
         QuantXCore::config::Environment::SpotTestnet,
         QuantXCore::config::Endpoint{"testnet.binance.vision", "443"}},
        {QuantXCore::config::MarketType::Spot,
         QuantXCore::config::Environment::Production,
         QuantXCore::config::Endpoint{"api.binance.com", "443"}},
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::FuturesTestnet,
         QuantXCore::config::Endpoint{"demo-fapi.binance.com", "443"}},
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::Production,
         QuantXCore::config::Endpoint{"fapi.binance.com", "443"}},
    }};

    std::array<std::string, 4> resolved_hosts{};
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const QuantXCore::config::TradingConfig config{cases[i].market, cases[i].environment};
        const BinanceOmsClient client("test-api-key", "test-api-secret", config);

        ASSERT_TRUE(client.trading_config().has_value());
        EXPECT_EQ(client.trading_config()->market_type, cases[i].market);
        EXPECT_EQ(client.trading_config()->environment, cases[i].environment);
        EXPECT_EQ(client.resolved_endpoint(), cases[i].expected_endpoint);
        resolved_hosts[i] = std::string(client.resolved_endpoint().host);
    }

    for (std::size_t i = 0; i < resolved_hosts.size(); ++i) {
        for (std::size_t j = i + 1; j < resolved_hosts.size(); ++j) {
            EXPECT_NE(resolved_hosts[i], resolved_hosts[j])
                << "pair (" << i << ", " << j << ")";
        }
    }
}

TEST(BinanceOmsClientEndpointConfigTest, CustomHostConstructorPreservesExplicitEndpoint) {
    const BinanceOmsClient default_port_client(
        "test-api-key", "test-api-secret", "custom.binance.local");
    EXPECT_FALSE(default_port_client.trading_config().has_value());
    EXPECT_EQ(default_port_client.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"custom.binance.local", "443"}));

    const BinanceOmsClient custom_port_client(
        "test-api-key", "test-api-secret", "custom.binance.local", "8443");
    EXPECT_FALSE(custom_port_client.trading_config().has_value());
    EXPECT_EQ(custom_port_client.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"custom.binance.local", "8443"}));
}

TEST(BinanceOmsClientEndpointConfigTest, RejectsIncompatibleAndInvalidConfigurations) {
    struct InvalidCase {
        QuantXCore::config::TradingConfig trading_config;
        std::string_view expected_diagnostic_substring;
    };

    const std::array<InvalidCase, 8> invalid_cases = {{
        {{QuantXCore::config::MarketType::Spot, QuantXCore::config::Environment::FuturesTestnet},
         "Incompatible"},
        {{QuantXCore::config::MarketType::UsdMFutures, QuantXCore::config::Environment::SpotTestnet},
         "Incompatible"},
        {{static_cast<QuantXCore::config::MarketType>(-1),
          QuantXCore::config::Environment::Production},
         "MarketType"},
        {{static_cast<QuantXCore::config::MarketType>(2),
          QuantXCore::config::Environment::SpotTestnet},
         "MarketType"},
        {{static_cast<QuantXCore::config::MarketType>(99),
          QuantXCore::config::Environment::FuturesTestnet},
         "MarketType"},
        {{QuantXCore::config::MarketType::Spot,
          static_cast<QuantXCore::config::Environment>(-1)},
         "Environment"},
        {{QuantXCore::config::MarketType::UsdMFutures,
          static_cast<QuantXCore::config::Environment>(99)},
         "Environment"},
        {{static_cast<QuantXCore::config::MarketType>(-1),
          static_cast<QuantXCore::config::Environment>(-1)},
         "MarketType"},
    }};

    for (const auto& entry : invalid_cases) {
        try {
            (void)BinanceOmsClient("test-api-key", "test-api-secret", entry.trading_config);
            FAIL() << "Expected std::invalid_argument for invalid TradingConfig.";
        } catch (const std::invalid_argument& ex) {
            EXPECT_NE(std::string_view(ex.what()).find(entry.expected_diagnostic_substring),
                      std::string_view::npos)
                << "Unexpected diagnostic: " << ex.what();
        }
    }
}

TEST(BinanceOmsClientEndpointConfigTest, DomainOracleMatchesEndpointRegistry) {
    const std::array<QuantXCore::config::MarketType, 5> markets = {
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::MarketType::UsdMFutures,
        static_cast<QuantXCore::config::MarketType>(-1),
        static_cast<QuantXCore::config::MarketType>(2),
        static_cast<QuantXCore::config::MarketType>(99),
    };
    const std::array<QuantXCore::config::Environment, 6> environments = {
        QuantXCore::config::Environment::SpotTestnet,
        QuantXCore::config::Environment::FuturesTestnet,
        QuantXCore::config::Environment::Production,
        static_cast<QuantXCore::config::Environment>(-1),
        static_cast<QuantXCore::config::Environment>(3),
        static_cast<QuantXCore::config::Environment>(99),
    };

    for (const auto market : markets) {
        for (const auto environment : environments) {
            SCOPED_TRACE(::testing::Message()
                         << "market=" << static_cast<int>(market)
                         << " environment=" << static_cast<int>(environment));

            const QuantXCore::config::TradingConfig config{market, environment};
            const auto expected = QuantXCore::config::try_resolve_binance_endpoints(config);
            if (expected.has_value()) {
                const BinanceOmsClient client("test-api-key", "test-api-secret", config);
                ASSERT_TRUE(client.trading_config().has_value());
                EXPECT_EQ(client.trading_config()->market_type, market);
                EXPECT_EQ(client.trading_config()->environment, environment);
                EXPECT_EQ(client.resolved_endpoint(), expected->rest);
            } else {
                EXPECT_THROW((void)BinanceOmsClient("test-api-key", "test-api-secret", config),
                             std::invalid_argument);
            }
        }
    }
}

TEST(BinanceOmsClientMarketGuardTest, UnsupportedMarketErrorCodeToString) {
    EXPECT_EQ(to_string(OmsErrorCode::UnsupportedMarket), "UnsupportedMarket");
}

TEST(BinanceOmsClientMarketGuardTest, FuturesTradingConfigsFailClosedAcrossAllFourOperations) {
    const std::array<QuantXCore::config::TradingConfig, 2> futures_configs = {{
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::FuturesTestnet},
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::Production},
    }};

    OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = OrderSide::BUY;
    req.type = OrderType::LIMIT;
    req.quantity = 0.01;
    req.price = 50000.0;
    req.time_in_force = TimeInForce::GTC;

    std::stop_source cancelled_source;
    cancelled_source.request_stop();

    for (const auto& config : futures_configs) {
        BinanceOmsClient client("canary-api-key", "canary-api-secret", config);

        const auto place_res = client.place_order(req);
        const auto cancel_res = client.cancel_order("BTCUSDT", 101);
        const auto query_res = client.query_order("BTCUSDT", 101);
        const auto balance_res = client.get_account_balance("USDT");
        const auto invalid_asset_balance_res = client.get_account_balance("");
        const auto cancelled_query_res =
            client.query_order("BTCUSDT", 101, cancelled_source.get_token());

        ASSERT_TRUE(balance_res.has_error());
        const auto& expected_err = balance_res.error();
        EXPECT_EQ(expected_err.code, OmsErrorCode::UnsupportedMarket);
        EXPECT_EQ(expected_err.field, "market_type");
        EXPECT_EQ(expected_err.attempts, 0u);
        EXPECT_FALSE(expected_err.http_status.has_value());
        EXPECT_FALSE(expected_err.exchange_code.has_value());
        EXPECT_FALSE(expected_err.http_category.has_value());
        EXPECT_FALSE(expected_err.retry_after.has_value());
        EXPECT_FALSE(expected_err.rate_limit.has_value());
        EXPECT_NE(expected_err.message.find("UsdMFutures"), std::string::npos);
        EXPECT_EQ(expected_err.message.find("canary-api-key"), std::string::npos);
        EXPECT_EQ(expected_err.message.find("canary-api-secret"), std::string::npos);

        ASSERT_TRUE(invalid_asset_balance_res.has_error());
        EXPECT_EQ(invalid_asset_balance_res.error(), expected_err);

        for (const auto& res : {place_res, cancel_res, query_res, cancelled_query_res}) {
            EXPECT_FALSE(res.success);
            EXPECT_EQ(res.order_id, 0);
            EXPECT_TRUE(res.status.empty());
            EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
            ASSERT_TRUE(res.error.has_value());
            EXPECT_EQ(*res.error, expected_err);
            EXPECT_EQ(res.raw_response, expected_err.message);
        }
    }
}
