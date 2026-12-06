#include "QuantXCore/execution/LiveEngine.hpp"
#include "QuantXCore/alpha/RsiStrategy.hpp"
#include <gtest/gtest.h>
#include <chrono>
#include <stdexcept>
#include <thread>

using namespace QuantXCore;

class LiveEngineTest : public ::testing::Test {
protected:
    void SetUp() override {
        data::BinanceStreamerConfig config;
        config.subscriptions = {{"BTCUSDT", data::BinanceStreamKind::AggTrade}};
        
        streamer_ = std::make_unique<data::BinanceStreamer>(config);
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

    // Simulate incoming tick pushed direct to queue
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

TEST_F(LiveEngineTest, EnforcesPaperLiveOmsAndSpotOnlyInvariants) {
    // LIVE_TRADING without OMS must fail fast.
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, nullptr,
                              execution::LiveEngineMode::LIVE_TRADING),
        std::invalid_argument);

    // PAPER_TRADING with a non-null OMS must fail fast.
    auto dummy_oms = std::make_shared<execution::BinanceOmsClient>(
        "synthetic_key", "synthetic_secret", "testnet.binance.vision", "443");
    EXPECT_THROW(
        execution::LiveEngine(*streamer_, *alpha_engine_, *risk_engine_, dummy_oms,
                              execution::LiveEngineMode::PAPER_TRADING),
        std::invalid_argument);

    // LIVE_TRADING with OMS succeeds on Spot, but rejects switching to Futures (non-Spot).
    execution::LiveEngine live_engine(*streamer_, *alpha_engine_, *risk_engine_, dummy_oms,
                                      execution::LiveEngineMode::LIVE_TRADING);
    EXPECT_TRUE(live_engine.is_spot_mode());
    EXPECT_NO_THROW(live_engine.set_spot_mode(true));
    EXPECT_THROW(live_engine.set_spot_mode(false), std::invalid_argument);

    // PAPER_TRADING permits Futures simulation without an OMS.
    execution::LiveEngine paper_engine(*streamer_, *alpha_engine_, *risk_engine_, nullptr,
                                       execution::LiveEngineMode::PAPER_TRADING);
    EXPECT_NO_THROW(paper_engine.set_spot_mode(false));
    EXPECT_FALSE(paper_engine.is_spot_mode());
}

TEST(OmsStartupPolicyTest, EvaluatesPaperLiveAndMarketSafetyMatrix) {
    const utils::BinanceCredentials valid_creds{"synthetic_api_key", "synthetic_api_secret"};

    // PAPER mode never requires or initializes OMS, even when valid credentials are present.
    config::TradingConfig spot_testnet{config::MarketType::Spot, config::Environment::SpotTestnet};
    const auto paper_spot = execution::evaluate_oms_startup(
        execution::LiveEngineMode::PAPER_TRADING, spot_testnet, valid_creds);
    EXPECT_TRUE(paper_spot.allowed);
    EXPECT_FALSE(paper_spot.requires_oms);

    config::TradingConfig futures_testnet{
        config::MarketType::UsdMFutures, config::Environment::FuturesTestnet};
    const auto paper_futures = execution::evaluate_oms_startup(
        execution::LiveEngineMode::PAPER_TRADING, futures_testnet, valid_creds);
    EXPECT_TRUE(paper_futures.allowed);
    EXPECT_FALSE(paper_futures.requires_oms);

    // LIVE mode on Spot Testnet with valid credentials enables Spot Testnet OMS.
    const auto live_spot_ok = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, valid_creds);
    EXPECT_TRUE(live_spot_ok.allowed);
    EXPECT_TRUE(live_spot_ok.requires_oms);
    EXPECT_EQ(live_spot_ok.host, "testnet.binance.vision");
    EXPECT_EQ(live_spot_ok.port, "443");

    // LIVE mode on Spot Testnet rejects missing or placeholder credentials.
    const auto live_spot_missing = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, std::nullopt, "Missing creds.");
    EXPECT_FALSE(live_spot_missing.allowed);
    EXPECT_FALSE(live_spot_missing.requires_oms);
    EXPECT_EQ(live_spot_missing.message, "Missing creds.");

    const utils::BinanceCredentials placeholder_creds{
        "your_binance_testnet_api_key_here", "synthetic_api_secret"};
    const auto live_spot_placeholder = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_testnet, placeholder_creds);
    EXPECT_FALSE(live_spot_placeholder.allowed);
    EXPECT_FALSE(live_spot_placeholder.requires_oms);
    EXPECT_EQ(live_spot_placeholder.message.find("synthetic_api_secret"), std::string::npos);

    // LIVE mode rejects USD-M Futures even when valid Spot credentials are present.
    const auto live_futures = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, futures_testnet, valid_creds);
    EXPECT_FALSE(live_futures.allowed);
    EXPECT_FALSE(live_futures.requires_oms);
    EXPECT_NE(live_futures.message.find("Futures"), std::string::npos);

    // LIVE mode rejects Production for both Spot and Futures.
    config::TradingConfig spot_prod{config::MarketType::Spot, config::Environment::Production};
    const auto live_spot_prod = execution::evaluate_oms_startup(
        execution::LiveEngineMode::LIVE_TRADING, spot_prod, valid_creds);
    EXPECT_FALSE(live_spot_prod.allowed);
    EXPECT_FALSE(live_spot_prod.requires_oms);

    // Incompatible TradingConfig is rejected in both PAPER and LIVE modes.
    config::TradingConfig mismatched{config::MarketType::Spot, config::Environment::FuturesTestnet};
    const auto mismatched_paper = execution::evaluate_oms_startup(
        execution::LiveEngineMode::PAPER_TRADING, mismatched, std::nullopt);
    EXPECT_FALSE(mismatched_paper.allowed);
}
