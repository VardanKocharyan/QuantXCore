#ifndef QUANTXCORE_EXECUTION_LIVE_ENGINE_HPP
#define QUANTXCORE_EXECUTION_LIVE_ENGINE_HPP

#include "QuantXCore/alpha/AlphaEngine.hpp"
#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/BinanceStreamer.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/execution/BracketOrderManager.hpp"
#include "QuantXCore/persistence/DatabaseManager.hpp"
#include "QuantXCore/risk/RiskEngine.hpp"
#include "QuantXCore/utils/ConfigLoader.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace QuantXCore::execution {

using BinanceOmsClient = quantxcore::execution::BinanceOmsClient;
using OmsErrorCode = quantxcore::execution::OmsErrorCode;
using OmsError = quantxcore::execution::OmsError;
using BalanceResult = quantxcore::execution::BalanceResult;

enum class LiveEngineMode {
    PAPER_TRADING,
    LIVE_TRADING
};

[[nodiscard]] constexpr bool is_known_live_engine_mode(LiveEngineMode mode) noexcept {
    switch (mode) {
        case LiveEngineMode::PAPER_TRADING:
        case LiveEngineMode::LIVE_TRADING:
            return true;
    }
    return false;
}

struct OmsStartupDecision {
    bool allowed{false};
    bool requires_oms{false};
    std::optional<config::TradingConfig> trading_config{std::nullopt};
    std::string host;
    std::string port;
    std::string message;
};

namespace detail {

struct LiveEngineTestAccess;

[[nodiscard]] constexpr bool has_ascii_control_char(std::string_view value) noexcept {
    for (const char ch : value) {
        const auto uc = static_cast<unsigned char>(ch);
        if (uc < 0x20u || uc == 0x7Fu) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool is_valid_credential_value(std::string_view value) {
    if (value.empty()) {
        return false;
    }
    if (utils::ConfigLoader::trim_view(value) != value) {
        return false;
    }
    if (has_ascii_control_char(value)) {
        return false;
    }
    return !utils::ConfigLoader::is_placeholder_value(value);
}

[[nodiscard]] inline bool text_exposes_credential(std::string_view text,
                                                  std::string_view raw_credential) noexcept {
    if (text.empty()) {
        return false;
    }
    const std::string_view trimmed = utils::ConfigLoader::trim_view(raw_credential);
    if (trimmed.empty()) {
        return false;
    }
    return text.find(raw_credential) != std::string_view::npos ||
           text.find(trimmed) != std::string_view::npos;
}

} // namespace detail

// Enforces fail-closed PAPER/LIVE isolation, SpotTestnet-only live OMS support,
// authoritative endpoint resolution, and strict credential validation.
// Never embeds raw or trimmed credential values in OmsStartupDecision::message.
[[nodiscard]] inline OmsStartupDecision evaluate_oms_startup(
    LiveEngineMode mode,
    const config::TradingConfig& trading_config,
    const std::optional<utils::BinanceCredentials>& credentials,
    const std::string& credential_error = {}) {
    if (!is_known_live_engine_mode(mode)) {
        return OmsStartupDecision{
            false,
            false,
            std::nullopt,
            {},
            {},
            "Unsupported LiveEngineMode enum value."
        };
    }

    const auto endpoints = config::try_resolve_binance_endpoints(trading_config);
    if (!trading_config.is_valid() || !endpoints.has_value()) {
        return OmsStartupDecision{
            false,
            false,
            std::nullopt,
            {},
            {},
            "Market type and environment are incompatible."
        };
    }

    if (mode == LiveEngineMode::PAPER_TRADING) {
        return OmsStartupDecision{
            true,
            false,
            trading_config,
            {},
            {},
            "Running in PAPER mode (OMS disabled; no exchange orders will be placed)."
        };
    }

    if (trading_config.market_type != config::MarketType::Spot) {
        return OmsStartupDecision{
            false,
            false,
            std::nullopt,
            {},
            {},
            "Unsupported LIVE_TRADING configuration: USD-M Futures live execution is not "
            "supported by the current Spot-only OMS."
        };
    }

    if (trading_config.environment != config::Environment::SpotTestnet) {
        return OmsStartupDecision{
            false,
            false,
            std::nullopt,
            {},
            {},
            "Unsupported LIVE_TRADING configuration: only Binance Spot Testnet live execution "
            "is currently supported; Production live orders are disabled."
        };
    }

    if (!credentials.has_value() ||
        !detail::is_valid_credential_value(credentials->api_key) ||
        !detail::is_valid_credential_value(credentials->api_secret)) {
        const bool leaks_credentials =
            credentials.has_value() &&
            (detail::text_exposes_credential(credential_error, credentials->api_key) ||
             detail::text_exposes_credential(credential_error, credentials->api_secret));
        return OmsStartupDecision{
            false,
            false,
            std::nullopt,
            {},
            {},
            (credential_error.empty() || leaks_credentials)
                ? "Missing, placeholder, or malformed Binance Spot Testnet credentials."
                : credential_error
        };
    }

    return OmsStartupDecision{
        true,
        true,
        trading_config,
        std::string(endpoints->rest.host),
        std::string(endpoints->rest.port),
        "Binance Spot Testnet OMS enabled for LIVE_TRADING."
    };
}

// Fail-closed OMS factory backed by evaluate_oms_startup().
// - PAPER_TRADING with a valid TradingConfig returns nullptr.
// - LIVE_TRADING on SpotTestnet with valid non-placeholder credentials returns a
//   BinanceOmsClient configured with the authoritative TradingConfig.
// - Any rejected mode, TradingConfig, or credential state throws std::invalid_argument
//   without exposing credential values.
[[nodiscard]] inline std::shared_ptr<BinanceOmsClient> create_validated_oms_client(
    LiveEngineMode mode,
    const config::TradingConfig& trading_config,
    const std::optional<utils::BinanceCredentials>& credentials,
    const std::string& credential_error = {},
    OmsStartupDecision* decision_out = nullptr) {
    const auto decision = evaluate_oms_startup(
        mode, trading_config, credentials, credential_error);
    if (decision_out != nullptr) {
        *decision_out = decision;
    }
    if (!decision.allowed) {
        throw std::invalid_argument(decision.message);
    }
    if (!decision.requires_oms) {
        return nullptr;
    }
    if (!credentials.has_value() || !decision.trading_config.has_value()) {
        throw std::invalid_argument(
            "OMS startup validation invariant violated: missing credentials or trading config.");
    }
    return std::make_shared<BinanceOmsClient>(
        credentials->api_key, credentials->api_secret, *decision.trading_config);
}

class LiveEngine {
public:
    LiveEngine(data::BinanceStreamer& streamer,
               alpha::AlphaEngine& alpha_engine,
               risk::RiskEngine& risk_engine,
               std::shared_ptr<BinanceOmsClient> oms,
               LiveEngineMode mode,
               config::TradingConfig trading_config,
               double risk_fraction_per_signal = 0.02);

    LiveEngine(data::BinanceStreamer& streamer,
               alpha::AlphaEngine& alpha_engine,
               risk::RiskEngine& risk_engine,
               std::shared_ptr<BinanceOmsClient> oms,
               LiveEngineMode mode = LiveEngineMode::PAPER_TRADING,
               double risk_fraction_per_signal = 0.02);

    ~LiveEngine();

    void start();
    void stop();
    void stop_and_close_all_positions();
    bool is_running() const { return is_running_.load(); }
    uint64_t ticks_processed() const { return ticks_processed_.load(std::memory_order_relaxed); }

    bool init_database(const std::string& db_path = "quantxcore.db") {
        db_manager_ = std::make_shared<persistence::DatabaseManager>(db_path);
        return db_manager_->init();
    }

    persistence::DatabaseManager* db_manager() { return db_manager_.get(); }

    void set_bracket_params(double sl_pct, double tp_pct, double trailing_pct) {
        default_sl_pct_ = sl_pct;
        default_tp_pct_ = tp_pct;
        default_trailing_pct_ = trailing_pct;
    }

    void set_db_manager(std::shared_ptr<persistence::DatabaseManager> db_manager) {
        db_manager_ = db_manager;
    }

    [[nodiscard]] LiveEngineMode mode() const noexcept { return mode_; }
    [[nodiscard]] config::TradingConfig trading_config() const noexcept { return trading_config_; }
    [[nodiscard]] bool is_spot_mode() const noexcept {
        return trading_config_.market_type == config::MarketType::Spot;
    }

    // Synchronizes USD/USDT-denominated RiskEngine balance from OMS in LIVE_TRADING mode,
    // or returns the current RiskEngine balance in PAPER_TRADING mode.
    // Only "USDT" is accepted so non-USD asset quantities cannot corrupt RiskEngine capital.
    // Thread-safe: serialized against concurrent sync calls without blocking last_balance_error().
    // On failure, preserves RiskEngine state, records the structured error, and returns it.
    [[nodiscard]] BalanceResult sync_account_balance(const std::string& asset = "USDT");

    // Returns the most recent balance retrieval error observed by LiveEngine,
    // or std::nullopt if no error has occurred since construction or the last successful sync.
    [[nodiscard]] std::optional<OmsError> last_balance_error() const;

private:
    friend struct detail::LiveEngineTestAccess;

    void process_ticks_loop();
    void handle_tick(const data::MarketTick& tick);
    void recover_positions();
    void apply_paper_balance_delta(double delta);
    void record_balance_error(const OmsError& error);
    void clear_balance_error();

    data::BinanceStreamer& streamer_;
    alpha::AlphaEngine& alpha_engine_;
    risk::RiskEngine& risk_engine_;
    std::shared_ptr<BinanceOmsClient> oms_;
    LiveEngineMode mode_;
    config::TradingConfig trading_config_;
    double risk_fraction_per_signal_;

    std::shared_ptr<persistence::DatabaseManager> db_manager_;
    BracketOrderManager bracket_manager_;
    double default_sl_pct_{0.015};       // 1.5% Stop-Loss
    double default_tp_pct_{0.030};       // 3.0% Take-Profit
    double default_trailing_pct_{0.010}; // 1.0% Trailing Stop

    mutable std::mutex balance_sync_mutex_;
    mutable std::mutex balance_error_mutex_;
    std::optional<OmsError> last_balance_error_;

    std::atomic<bool> is_running_{false};
    std::atomic<uint64_t> ticks_processed_{0};
    std::thread worker_thread_;
};

namespace detail {

struct LiveEngineTestAccess {
    static void handle_tick(LiveEngine& engine, const data::MarketTick& tick) {
        engine.handle_tick(tick);
    }

    static BracketOrderManager& bracket_manager(LiveEngine& engine) noexcept {
        return engine.bracket_manager_;
    }

    static void apply_paper_balance_delta(LiveEngine& engine, double delta) {
        engine.apply_paper_balance_delta(delta);
    }
};

} // namespace detail

} // namespace QuantXCore::execution

#endif // QUANTXCORE_EXECUTION_LIVE_ENGINE_HPP
