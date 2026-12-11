#include "QuantXCore/alpha/AlphaEngine.hpp"
#include "QuantXCore/alpha/CompositeAlphaStrategy.hpp"
#include "QuantXCore/alpha/MeanReversionStrategy.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/BinanceStreamer.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/execution/LiveEngine.hpp"
#include "QuantXCore/persistence/DatabaseManager.hpp"
#include "QuantXCore/risk/RiskEngine.hpp"
#include "QuantXCore/utils/ConfigLoader.hpp"

#include <atomic>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

std::atomic<bool> g_running{true};

void signal_handler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        std::cout << "\n[Main] Shutdown signal received. Stopping QuantXCore..." << std::endl;
        g_running.store(false);
    }
}

int main(int argc, char* argv[]) {
    std::optional<std::filesystem::path> executable_dir;
    if (argc > 0 && argv != nullptr && argv[0] != nullptr && argv[0][0] != '\0') {
        std::error_code ec;
        const auto exe_path = std::filesystem::weakly_canonical(std::filesystem::path(argv[0]), ec);
        if (!ec && exe_path.has_parent_path()) {
            executable_dir = exe_path.parent_path();
        }
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    std::cout << "==========================================" << std::endl;
    std::cout << "      Starting QuantXCore Live Bot        " << std::endl;
    std::cout << "==========================================" << std::endl;

    // 0. Capital Allocation Input
    double allocated_capital = 1000.0;
    std::cout << "\n\033[36m\033[1m[STEP 1] Enter allocated capital in USDT (Default: 1000.0): \033[0m";
    std::string input_capital;
    std::getline(std::cin, input_capital);
    
    if (!input_capital.empty()) {
        try {
            allocated_capital = std::stod(input_capital);
        } catch (...) {
            std::cout << "\033[33m[CONFIG] Invalid input! Using default: $1000.0 USDT\033[0m\n";
            allocated_capital = 1000.0;
        }
    }

    // 0.1 Market Mode Selection (SPOT vs FUTURES)
    QuantXCore::config::TradingConfig trading_config;
    std::cout << "\033[36m\033[1m[STEP 2] Select Market Mode:\n  1) SPOT Trading (Long-only, Spot Rules)\n  2) FUTURES Trading (Long & Short)\nChoice (1 or 2, Default: 1): \033[0m";
    std::string input_mode;
    std::getline(std::cin, input_mode);
    if (QuantXCore::utils::ConfigLoader::trim(input_mode) == "2") {
        trading_config.market_type = QuantXCore::config::MarketType::UsdMFutures;
        trading_config.environment = QuantXCore::config::Environment::FuturesTestnet;
    }

    // This checks only logical MarketType/Environment compatibility. Runtime
    // execution-mode and Spot-only OMS safety are enforced by evaluate_oms_startup().
    if (!trading_config.is_valid()) {
        std::cerr << "[CONFIG] Market type and environment are incompatible." << std::endl;
        return 1;
    }
    const bool is_spot_mode =
        trading_config.market_type == QuantXCore::config::MarketType::Spot;

    std::cout << "\n\033[32m\033[1m[CONFIG CONFIRMED]\033[0m\n";
    std::cout << " Active Capital : $" << allocated_capital << " USDT\n";
    std::cout << " Market Mode    : " << (is_spot_mode ? "SPOT (Spot Rules Enabled)" : "FUTURES") << "\n\n";

    // 1. LiveEngine Mode & Safe OMS Startup Validation
    const auto mode = QuantXCore::execution::LiveEngineMode::PAPER_TRADING;
    const double risk_fraction_per_trade = 0.02;

    std::optional<QuantXCore::utils::BinanceCredentials> credentials;
    std::string credential_error;
    if (mode == QuantXCore::execution::LiveEngineMode::LIVE_TRADING &&
        trading_config.market_type == QuantXCore::config::MarketType::Spot &&
        trading_config.environment == QuantXCore::config::Environment::SpotTestnet) {
        std::string env_error;
        QuantXCore::utils::ConfigLoader::load_default_env_file(
            false, std::nullopt, executable_dir, &env_error);
        if (!env_error.empty()) {
            std::cerr << "[CONFIG] " << env_error << std::endl;
            return 1;
        }
        credentials =
            QuantXCore::utils::ConfigLoader::load_binance_testnet_credentials(&credential_error);
    }

    const auto oms_decision = QuantXCore::execution::evaluate_oms_startup(
        mode, trading_config, credentials, credential_error);
    if (!oms_decision.allowed) {
        std::cerr << "[CONFIG] " << oms_decision.message << std::endl;
        return 1;
    }
    std::cout << "[CONFIG] " << oms_decision.message << std::endl;

    // 2. Database Manager
    std::string db_path = "quantxcore_trading.db";
    auto db_manager = std::make_shared<QuantXCore::persistence::DatabaseManager>(db_path);
    if (!db_manager->init()) {
        std::cerr << "[Main] Failed to initialize SQLite database!" << std::endl;
        return 1;
    }

    // 3. Binance Streamer Config
    QuantXCore::data::BinanceStreamerConfig streamer_config;
    streamer_config.market = trading_config.market_type;
    streamer_config.environment = trading_config.environment;
    streamer_config.subscriptions = {
        {"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade},
        {"ETHUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}
    };
    QuantXCore::data::BinanceStreamer streamer(streamer_config);

    // 4. Alpha Strategy (Multi-Asset & Multi-Strategy)
    QuantXCore::alpha::AlphaEngine alpha_engine;

    // BTCUSDT Strategies
    auto btc_composite = std::make_shared<QuantXCore::alpha::CompositeAlphaStrategy>("BTCUSDT");
    auto btc_mean_rev  = std::make_shared<QuantXCore::alpha::MeanReversionStrategy>("BTCUSDT");

    // ETHUSDT Strategies
    auto eth_composite = std::make_shared<QuantXCore::alpha::CompositeAlphaStrategy>("ETHUSDT");
    auto eth_mean_rev  = std::make_shared<QuantXCore::alpha::MeanReversionStrategy>("ETHUSDT");

    // Register all 4 instances in AlphaEngine
    alpha_engine.register_strategy(btc_composite);
    alpha_engine.register_strategy(btc_mean_rev);
    alpha_engine.register_strategy(eth_composite);
    alpha_engine.register_strategy(eth_mean_rev);

    // 5. Risk Engine
    QuantXCore::risk::RiskLimits limits;
    limits.allocated_capital_usd = allocated_capital;
    limits.max_position_size_usd = allocated_capital;

    QuantXCore::risk::AccountState initial_state;
    initial_state.balance = allocated_capital; 
    QuantXCore::risk::RiskEngine risk_engine(limits, initial_state);

    // 6. OMS Client (never initialized in PAPER_TRADING mode)
    std::shared_ptr<QuantXCore::execution::BinanceOmsClient> oms;
    try {
        oms = QuantXCore::execution::create_validated_oms_client(
            mode, trading_config, credentials, credential_error);
    } catch (const std::invalid_argument& e) {
        std::cerr << "[CONFIG] " << e.what() << std::endl;
        return 1;
    }

    QuantXCore::execution::LiveEngine engine(
        streamer, alpha_engine, risk_engine, oms, mode, trading_config, risk_fraction_per_trade
    );

    engine.set_db_manager(db_manager);

    // 8. Start
    engine.start();
    std::cout << "[Main] Engine started in " 
              << (mode == QuantXCore::execution::LiveEngineMode::LIVE_TRADING ? "LIVE" : "PAPER") 
              << " mode on " << (is_spot_mode ? "SPOT" : "FUTURES") << "." << std::endl;

    // 9. Main Event Loop
    while (g_running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    // 10. Stop
    std::cout << "[Main] Stopping engine..." << std::endl;
    engine.stop();

    return 0;
}
