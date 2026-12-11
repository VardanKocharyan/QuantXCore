#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/execution/LiveEngine.hpp"
#include "QuantXCore/alpha/RsiStrategy.hpp"
#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

using namespace QuantXCore;

namespace {

constexpr std::array<config::TradingConfig, 4> kValidTradingConfigs = {{
    {config::MarketType::Spot, config::Environment::SpotTestnet},
    {config::MarketType::Spot, config::Environment::Production},
    {config::MarketType::UsdMFutures, config::Environment::FuturesTestnet},
    {config::MarketType::UsdMFutures, config::Environment::Production},
}};

data::BinanceStreamerConfig make_streamer_config(const config::TradingConfig& trading_config) {
    data::BinanceStreamerConfig cfg;
    cfg.market = trading_config.market_type;
    cfg.environment = trading_config.environment;
    cfg.subscriptions = {{"BTCUSDT", data::BinanceStreamKind::AggTrade}};
    return cfg;
}

} // namespace

class LiveEngineTest : public ::testing::Test {
protected:
    void SetUp() override {
        streamer_ = std::make_unique<data::BinanceStreamer>(
            make_streamer_config(config::TradingConfig{
                config::MarketType::Spot, config::Environment::SpotTestnet}));
        alpha_engine_ = std::make_unique<alpha::AlphaEngine>();

        risk::RiskLimits limits;
        limits.max_position_size_usd = 5.0;
        limits.max_drawdown_pct = 0.20;

        risk::AccountState state;
        state.balance = 10000.0;
        state.peak_balance = 10000.0;
        state.daily_start_balance = 10000.0;

        risk_engine_ = std::make_unique<risk::RiskEngine>(limits, state);
    }

    std::unique_ptr<data::BinanceStreamer> streamer_;
    std::unique_ptr<alpha::AlphaEngine> alpha_engine_;
    std::unique_ptr<risk::RiskEngine> risk_engine_;
};

TEST_F(LiveEngineTest, StartsAndStopsCleanly) {
    execution::LiveEngine engine(
        *streamer_, *alpha_engine_, *risk_engine_, nullptr, execution::LiveEngineMode::PAPER_TRADING);

    EXPECT_FALSE(engine.is_running());
    engine.start();
    EXPECT_TRUE(engine.is_running());

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    engine.stop();
    EXPECT_FALSE(engine.is_running());
}

TEST_F(LiveEngineTest, ProcessesTicksInPaperTradingMode) {
    auto rsi_strat = std::make_unique<alpha::RsiStrategy>("RSI_Test", 14, 30.0, 70.0);
    alpha_engine_->register_strategy(std::move(rsi_strat));

    execution::LiveEngine engine(
        *streamer_, *alpha_engine_, *risk_engine_, nullptr, execution::LiveEngineMode::PAPER_TRADING);

    engine.start();

    // Simulate incoming tick pushed directly to queue
    data::MarketTick tick;
    tick.symbol = "BTCUSDT";
    tick.price = 50000.0;
    tick.volume = 1.5;
    tick.timestamp = 1600000000000;

    streamer_->queue().push(tick);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    engine.stop();
    SUCCEED();
}

TEST_F(LiveEngineTest, PaperModeSupportsAllFourValidConfigsWithoutOms) {
    for (const auto& cfg : kValidTradingConfigs) {
        data::BinanceStreamer streamer(make_streamer_config(cfg));
        execution::LiveEngine engine(
            streamer, *alpha_engine_, *risk_engine_, nullptr,
            execution::LiveEngineMode::PAPER_TRADING, cfg);

        EXPECT_EQ(engine.mode(), execution::LiveEngineMode::PAPER_TRADING);
        EXPECT_EQ(engine.trading_config(), cfg);
        const bool expected_spot = (cfg.market_type == config::MarketType::Spot);
        EXPECT_EQ(engine.is_spot_mode(), expected_spot);
    }
}

TEST_F(LiveEngineTest, LiveModeAcceptsMatchingSpotTestnetComponents) {
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const utils::BinanceCredentials valid_creds{"synthetic_api_key", "synthetic_api_secret"};

    auto oms = execution::create_validated_oms_client(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, valid_creds);
    ASSERT_NE(oms, nullptr);

    // Explicit TradingConfig constructor
    execution::LiveEngine explicit_engine(
        *streamer_, *alpha_engine_, *risk_engine_, oms,
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet);
    EXPECT_EQ(explicit_engine.mode(), execution::LiveEngineMode::LIVE_TRADING);
    EXPECT_EQ(explicit_engine.trading_config(), spot_testnet);
    EXPECT_TRUE(explicit_engine.is_spot_mode());

    // Delegating constructor derives TradingConfig from streamer
    execution::LiveEngine inferred_engine(
        *streamer_, *alpha_engine_, *risk_engine_, oms,
        execution::LiveEngineMode::LIVE_TRADING);
    EXPECT_EQ(inferred_engine.trading_config(), spot_testnet);
    EXPECT_TRUE(inferred_engine.is_spot_mode());
}

TEST_F(LiveEngineTest, EnforcesPaperLiveOmsAndSpotOnlyInvariants) {
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};

    // LIVE_TRADING without OMS must fail fast.
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, nullptr,
                              execution::LiveEngineMode::LIVE_TRADING, spot_testnet),
        std::invalid_argument);

    // PAPER_TRADING with a non-null OMS must fail fast.
    auto spot_oms = std::make_shared<execution::BinanceOmsClient>(
        "synthetic_key", "synthetic_secret", spot_testnet);
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, spot_oms,
                              execution::LiveEngineMode::PAPER_TRADING, spot_testnet),
        std::invalid_argument);

    // LIVE_TRADING rejects legacy raw host/port OMS without TradingConfig.
    auto legacy_host_oms = std::make_shared<execution::BinanceOmsClient>(
        "synthetic_key", "synthetic_secret", "testnet.binance.vision", "443");
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, legacy_host_oms,
                              execution::LiveEngineMode::LIVE_TRADING, spot_testnet),
        std::invalid_argument);
}

TEST_F(LiveEngineTest, RejectsInvalidModeAndInvalidTradingConfig) {
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const auto invalid_mode = static_cast<execution::LiveEngineMode>(99);

    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, nullptr,
                              invalid_mode, spot_testnet),
        std::invalid_argument);

    const std::array<config::TradingConfig, 4> invalid_configs = {{
        {config::MarketType::Spot, config::Environment::FuturesTestnet},
        {config::MarketType::UsdMFutures, config::Environment::SpotTestnet},
        {static_cast<config::MarketType>(-1), config::Environment::SpotTestnet},
        {config::MarketType::Spot, static_cast<config::Environment>(99)},
    }};

    for (const auto& invalid_cfg : invalid_configs) {
        EXPECT_THROW(
            execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, nullptr,
                                  execution::LiveEngineMode::PAPER_TRADING, invalid_cfg),
            std::invalid_argument);
    }
}

TEST_F(LiveEngineTest, RejectsNonSpotTestnetInLiveMode) {
    const std::array<config::TradingConfig, 3> disallowed_live_configs = {{
        {config::MarketType::Spot, config::Environment::Production},
        {config::MarketType::UsdMFutures, config::Environment::FuturesTestnet},
        {config::MarketType::UsdMFutures, config::Environment::Production},
    }};

    for (const auto& cfg : disallowed_live_configs) {
        data::BinanceStreamer streamer(make_streamer_config(cfg));
        auto oms = std::make_shared<execution::BinanceOmsClient>(
            "synthetic_key", "synthetic_secret", cfg);

        EXPECT_THROW(
            execution::LiveEngine(streamer, *alpha_engine_, *risk_engine_, oms,
                                  execution::LiveEngineMode::LIVE_TRADING, cfg),
            std::invalid_argument);
    }
}

TEST_F(LiveEngineTest, RejectsMismatchedStreamerAndOmsComponents) {
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const config::TradingConfig spot_prod{
        config::MarketType::Spot, config::Environment::Production};
    const config::TradingConfig futures_testnet{
        config::MarketType::UsdMFutures, config::Environment::FuturesTestnet};

    // PAPER_TRADING: LiveEngine TradingConfig disagrees with streamer TradingConfig.
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, nullptr,
                              execution::LiveEngineMode::PAPER_TRADING, spot_prod),
        std::invalid_argument);
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, nullptr,
                              execution::LiveEngineMode::PAPER_TRADING, futures_testnet),
        std::invalid_argument);

    // LIVE_TRADING: Streamer disagrees with LiveEngine TradingConfig.
    data::BinanceStreamer prod_streamer(make_streamer_config(spot_prod));
    auto spot_testnet_oms = std::make_shared<execution::BinanceOmsClient>(
        "synthetic_key", "synthetic_secret", spot_testnet);
    EXPECT_THROW(
        execution::LiveEngine(prod_streamer, *alpha_engine_, *risk_engine_, spot_testnet_oms,
                              execution::LiveEngineMode::LIVE_TRADING, spot_testnet),
        std::invalid_argument);

    // LIVE_TRADING: OMS TradingConfig disagrees with LiveEngine & streamer TradingConfig.
    auto spot_prod_oms = std::make_shared<execution::BinanceOmsClient>(
        "synthetic_key", "synthetic_secret", spot_prod);
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, spot_prod_oms,
                              execution::LiveEngineMode::LIVE_TRADING, spot_testnet),
        std::invalid_argument);

    auto futures_oms = std::make_shared<execution::BinanceOmsClient>(
        "synthetic_key", "synthetic_secret", futures_testnet);
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, futures_oms,
                              execution::LiveEngineMode::LIVE_TRADING, spot_testnet),
        std::invalid_argument);
}

TEST(OmsStartupPolicyTest, EvaluatesPaperLiveAndMarketSafetyMatrix) {
    const utils::BinanceCredentials valid_creds{"synthetic_api_key", "synthetic_api_secret"};

    // PAPER mode allows all four valid configurations and never requires OMS.
    for (const auto& cfg : kValidTradingConfigs) {
        const auto decision = execution::evaluate_oms_startup(
            execution::LiveEngineMode::PAPER_TRADING, cfg, valid_creds);
        EXPECT_TRUE(decision.allowed);
        EXPECT_FALSE(decision.requires_oms);
        ASSERT_TRUE(decision.trading_config.has_value());
        EXPECT_EQ(*decision.trading_config, cfg);
        EXPECT_TRUE(decision.host.empty());
        EXPECT_TRUE(decision.port.empty());
    }

    // LIVE mode on Spot Testnet with valid credentials enables Spot Testnet OMS via registry.
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const auto expected_spot_rest = config::resolve_binance_endpoints(spot_testnet).rest;
    const auto live_spot_ok = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, valid_creds);
    EXPECT_TRUE(live_spot_ok.allowed);
    EXPECT_TRUE(live_spot_ok.requires_oms);
    ASSERT_TRUE(live_spot_ok.trading_config.has_value());
    EXPECT_EQ(*live_spot_ok.trading_config, spot_testnet);
    EXPECT_EQ(live_spot_ok.host, expected_spot_rest.host);
    EXPECT_EQ(live_spot_ok.port, expected_spot_rest.port);

    // LIVE mode on Spot Testnet rejects missing or placeholder credentials.
    const auto live_spot_missing = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, std::nullopt, "Missing creds.");
    EXPECT_FALSE(live_spot_missing.allowed);
    EXPECT_FALSE(live_spot_missing.requires_oms);
    EXPECT_FALSE(live_spot_missing.trading_config.has_value());
    EXPECT_EQ(live_spot_missing.message, "Missing creds.");

    const utils::BinanceCredentials placeholder_creds{
        "your_binance_testnet_api_key_here", "CANARY_SECRET_NEVER_LEAK_12345"};
    const auto live_spot_placeholder = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, placeholder_creds);
    EXPECT_FALSE(live_spot_placeholder.allowed);
    EXPECT_FALSE(live_spot_placeholder.requires_oms);
    EXPECT_EQ(live_spot_placeholder.message.find("CANARY_SECRET_NEVER_LEAK_12345"),
              std::string::npos);

    // Dirty credential_error containing raw credentials is sanitized.
    const auto dirty_error_decision = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING,
        spot_testnet,
        placeholder_creds,
        "Bad secret: CANARY_SECRET_NEVER_LEAK_12345");
    EXPECT_FALSE(dirty_error_decision.allowed);
    EXPECT_EQ(dirty_error_decision.message.find("CANARY_SECRET_NEVER_LEAK_12345"),
              std::string::npos);

    // LIVE mode rejects USD-M Futures even when valid Spot credentials are present.
    const config::TradingConfig futures_testnet{
        config::MarketType::UsdMFutures, config::Environment::FuturesTestnet};
    const auto live_futures = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, futures_testnet, valid_creds);
    EXPECT_FALSE(live_futures.allowed);
    EXPECT_FALSE(live_futures.requires_oms);
    EXPECT_NE(live_futures.message.find("Futures"), std::string::npos);

    // LIVE mode rejects Production for both Spot and Futures.
    const config::TradingConfig spot_prod{
        config::MarketType::Spot, config::Environment::Production};
    const auto live_spot_prod = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_prod, valid_creds);
    EXPECT_FALSE(live_spot_prod.allowed);
    EXPECT_FALSE(live_spot_prod.requires_oms);

    // Incompatible TradingConfig and unknown LiveEngineMode are rejected fail-closed.
    const config::TradingConfig mismatched{
        config::MarketType::Spot, config::Environment::FuturesTestnet};
    const auto mismatched_paper = execution::evaluate_oms_startup(
        execution::LiveEngineMode::PAPER_TRADING, mismatched, std::nullopt);
    EXPECT_FALSE(mismatched_paper.allowed);

    const auto invalid_mode = execution::evaluate_oms_startup(
        static_cast<execution::LiveEngineMode>(-1), spot_testnet, valid_creds);
    EXPECT_FALSE(invalid_mode.allowed);
    EXPECT_FALSE(invalid_mode.requires_oms);
}

TEST(OmsStartupPolicyTest, DomainOracleMatchesSafetyPolicy) {
    const std::string canary_key = "CANARY_API_KEY_987654321";
    const std::string canary_secret = "CANARY_API_SECRET_123456789";

    struct CredentialCase {
        std::optional<utils::BinanceCredentials> creds;
        bool valid;
    };

    const std::array<CredentialCase, 8> credential_cases = {{
        {std::nullopt, false},
        {utils::BinanceCredentials{"", canary_secret}, false},
        {utils::BinanceCredentials{canary_key, "   "}, false},
        {utils::BinanceCredentials{"your_binance_testnet_api_key_here", canary_secret}, false},
        {utils::BinanceCredentials{" " + canary_key, canary_secret}, false},
        {utils::BinanceCredentials{canary_key, canary_secret + "\t"}, false},
        {utils::BinanceCredentials{canary_key + "\r\n", canary_secret}, false},
        {utils::BinanceCredentials{canary_key, canary_secret}, true},
    }};

    const std::array<execution::LiveEngineMode, 4> modes = {
        execution::LiveEngineMode::PAPER_TRADING,
        execution::LiveEngineMode::LIVE_TRADING,
        static_cast<execution::LiveEngineMode>(-1),
        static_cast<execution::LiveEngineMode>(99),
    };
    const std::array<config::MarketType, 4> markets = {
        config::MarketType::Spot,
        config::MarketType::UsdMFutures,
        static_cast<config::MarketType>(-1),
        static_cast<config::MarketType>(99),
    };
    const std::array<config::Environment, 5> environments = {
        config::Environment::SpotTestnet,
        config::Environment::FuturesTestnet,
        config::Environment::Production,
        static_cast<config::Environment>(-1),
        static_cast<config::Environment>(99),
    };

    for (const auto mode : modes) {
        const bool known_mode =
            (mode == execution::LiveEngineMode::PAPER_TRADING ||
             mode == execution::LiveEngineMode::LIVE_TRADING);
        for (const auto market : markets) {
            for (const auto environment : environments) {
                const config::TradingConfig cfg{market, environment};
                const auto endpoints = config::try_resolve_binance_endpoints(cfg);
                const bool valid_cfg = endpoints.has_value();

                for (const auto& cred_case : credential_cases) {
                    const auto decision = execution::evaluate_oms_startup(
                        mode, cfg, cred_case.creds);

                    const bool is_spot_testnet =
                        (market == config::MarketType::Spot &&
                         environment == config::Environment::SpotTestnet);
                    const bool expected_allowed =
                        known_mode && valid_cfg &&
                        (mode == execution::LiveEngineMode::PAPER_TRADING ||
                         (mode == execution::LiveEngineMode::LIVE_TRADING &&
                          is_spot_testnet && cred_case.valid));
                    const bool expected_requires_oms =
                        expected_allowed && (mode == execution::LiveEngineMode::LIVE_TRADING);

                    EXPECT_EQ(decision.allowed, expected_allowed);
                    EXPECT_EQ(decision.requires_oms, expected_requires_oms);
                    EXPECT_EQ(decision.message.find(canary_key), std::string::npos);
                    EXPECT_EQ(decision.message.find(canary_secret), std::string::npos);

                    if (expected_allowed) {
                        ASSERT_TRUE(decision.trading_config.has_value());
                        EXPECT_EQ(*decision.trading_config, cfg);
                    } else {
                        EXPECT_FALSE(decision.trading_config.has_value());
                    }

                    if (expected_requires_oms) {
                        EXPECT_EQ(decision.host, endpoints->rest.host);
                        EXPECT_EQ(decision.port, endpoints->rest.port);
                    } else {
                        EXPECT_TRUE(decision.host.empty());
                        EXPECT_TRUE(decision.port.empty());
                    }
                }
            }
        }
    }
}

TEST(ValidatedOmsFactoryTest, ReturnsNullptrInPaperModeForAllFourValidConfigs) {
    const utils::BinanceCredentials valid_creds{"synthetic_api_key", "synthetic_api_secret"};

    for (const auto& cfg : kValidTradingConfigs) {
        execution::OmsStartupDecision decision;
        const auto oms = execution::create_validated_oms_client(
            execution::LiveEngineMode::PAPER_TRADING, cfg, valid_creds, {}, &decision);
        EXPECT_EQ(oms, nullptr);
        EXPECT_TRUE(decision.allowed);
        EXPECT_FALSE(decision.requires_oms);
        ASSERT_TRUE(decision.trading_config.has_value());
        EXPECT_EQ(*decision.trading_config, cfg);
    }
}

TEST(ValidatedOmsFactoryTest, CreatesSpotTestnetClientInLiveModeWithAuthoritativeConfig) {
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const utils::BinanceCredentials valid_creds{"synthetic_api_key", "synthetic_api_secret"};

    execution::OmsStartupDecision decision;
    const auto oms = execution::create_validated_oms_client(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, valid_creds, {}, &decision);
    ASSERT_NE(oms, nullptr);
    EXPECT_TRUE(decision.allowed);
    EXPECT_TRUE(decision.requires_oms);
    ASSERT_TRUE(oms->trading_config().has_value());
    EXPECT_EQ(*oms->trading_config(), spot_testnet);
    EXPECT_EQ(oms->resolved_endpoint(),
              config::resolve_binance_endpoints(spot_testnet).rest);
}

TEST(ValidatedOmsFactoryTest, ThrowsAndNeverLeaksCredentialsOnRejectedConfigurations) {
    const std::string canary_key = "CANARY_FACTORY_KEY_AAA";
    const std::string canary_secret = "CANARY_FACTORY_SECRET_ZZZ";
    const utils::BinanceCredentials valid_creds{canary_key, canary_secret};
    const utils::BinanceCredentials placeholder_creds{
        "your_binance_testnet_api_key_here", canary_secret};

    const auto assert_throws_without_leaks = [&](execution::LiveEngineMode mode,
                                                 const config::TradingConfig& cfg,
                                                 const std::optional<utils::BinanceCredentials>& creds,
                                                 const std::string& cred_err = {}) {
        try {
            (void)execution::create_validated_oms_client(mode, cfg, creds, cred_err);
            FAIL() << "Expected std::invalid_argument from create_validated_oms_client.";
        } catch (const std::invalid_argument& ex) {
            const std::string_view msg(ex.what());
            EXPECT_EQ(msg.find(canary_key), std::string_view::npos);
            EXPECT_EQ(msg.find(canary_secret), std::string_view::npos);
        }
    };

    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const config::TradingConfig spot_prod{
        config::MarketType::Spot, config::Environment::Production};
    const config::TradingConfig futures_testnet{
        config::MarketType::UsdMFutures, config::Environment::FuturesTestnet};
    const config::TradingConfig incompatible{
        config::MarketType::Spot, config::Environment::FuturesTestnet};

    assert_throws_without_leaks(
        static_cast<execution::LiveEngineMode>(42), spot_testnet, valid_creds);
    assert_throws_without_leaks(
        execution::LiveEngineMode::PAPER_TRADING, incompatible, std::nullopt);
    assert_throws_without_leaks(
        execution::LiveEngineMode::LIVE_TRADING, spot_prod, valid_creds);
    assert_throws_without_leaks(
        execution::LiveEngineMode::LIVE_TRADING, futures_testnet, valid_creds);
    assert_throws_without_leaks(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, std::nullopt, "Missing creds.");
    assert_throws_without_leaks(
        execution::LiveEngineMode::LIVE_TRADING,
        spot_testnet,
        placeholder_creds,
        "Leaked: " + canary_secret);
}

TEST(OmsStartupPolicyTest, RejectsWhitespaceAndSanitizesTrimmedCredentialLeaks) {
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const std::string canary_key = "CANARY_TRIM_KEY_111";
    const std::string canary_secret = "CANARY_TRIM_SECRET_222";

    struct WhitespaceBypassCase {
        utils::BinanceCredentials creds;
        std::string dirty_error;
    };

    const std::array<WhitespaceBypassCase, 4> cases = {{
        {{"  " + canary_key, canary_secret}, "Rejected trimmed key: " + canary_key},
        {{canary_key + "  ", canary_secret}, "Rejected raw key: " + canary_key + "  "},
        {{canary_key, "\t" + canary_secret + " "}, "Rejected trimmed secret: " + canary_secret},
        {{canary_key, canary_secret + "\n"}, "Rejected trimmed secret: " + canary_secret},
    }};

    for (const auto& entry : cases) {
        const auto decision = execution::evaluate_oms_startup(
            execution::LiveEngineMode::LIVE_TRADING,
            spot_testnet,
            entry.creds,
            entry.dirty_error);
        EXPECT_FALSE(decision.allowed);
        EXPECT_FALSE(decision.requires_oms);
        EXPECT_EQ(decision.message.find(canary_key), std::string::npos);
        EXPECT_EQ(decision.message.find(canary_secret), std::string::npos);

        try {
            (void)execution::create_validated_oms_client(
                execution::LiveEngineMode::LIVE_TRADING,
                spot_testnet,
                entry.creds,
                entry.dirty_error);
            FAIL() << "Expected std::invalid_argument for whitespace-padded credentials.";
        } catch (const std::invalid_argument& ex) {
            const std::string_view msg(ex.what());
            EXPECT_EQ(msg.find(canary_key), std::string_view::npos);
            EXPECT_EQ(msg.find(canary_secret), std::string_view::npos);
        }
    }
}

TEST(OmsStartupPolicyTest, RejectsControlCharacterCredentialsBeforeOmsConstruction) {
    const config::TradingConfig spot_testnet{
        config::MarketType::Spot, config::Environment::SpotTestnet};
    const std::string canary_key = "CANARY_CTRL_KEY_333";
    const std::string canary_secret = "CANARY_CTRL_SECRET_444";

    const std::array<utils::BinanceCredentials, 6> malformed_creds = {{
        {canary_key + "\r\nX-Injected: 1", canary_secret},
        {canary_key, canary_secret + "\n"},
        {canary_key + std::string("\x00tail", 5), canary_secret},
        {canary_key, std::string("head\x1f") + canary_secret},
        {canary_key + "\x7f", canary_secret},
        {canary_key, canary_secret + "\tmid"},
    }};

    for (const auto& creds : malformed_creds) {
        const std::string dirty_error =
            "Header rejected for " + creds.api_key + " / " + creds.api_secret;
        const auto decision = execution::evaluate_oms_startup(
            execution::LiveEngineMode::LIVE_TRADING, spot_testnet, creds, dirty_error);
        EXPECT_FALSE(decision.allowed);
        EXPECT_FALSE(decision.requires_oms);
        EXPECT_EQ(decision.message.find(canary_key), std::string::npos);
        EXPECT_EQ(decision.message.find(canary_secret), std::string::npos);

        try {
            (void)execution::create_validated_oms_client(
                execution::LiveEngineMode::LIVE_TRADING, spot_testnet, creds, dirty_error);
            FAIL() << "Expected std::invalid_argument for control-character credentials.";
        } catch (const std::invalid_argument& ex) {
            const std::string_view msg(ex.what());
            EXPECT_EQ(msg.find(canary_key), std::string_view::npos);
            EXPECT_EQ(msg.find(canary_secret), std::string_view::npos);
        }
    }
}
