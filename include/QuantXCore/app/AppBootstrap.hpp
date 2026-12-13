#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "QuantXCore/alpha/AlphaEngine.hpp"
#include "QuantXCore/config/AppConfig.hpp"
#include "QuantXCore/data/BinanceStreamer.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/execution/LiveEngine.hpp"
#include "QuantXCore/persistence/DatabaseManager.hpp"
#include "QuantXCore/risk/RiskEngine.hpp"
#include "QuantXCore/utils/ConfigLoader.hpp"

namespace QuantXCore::app {

/// Non-throwing mapping from pure config `ExecutionMode` to `execution::LiveEngineMode`.
[[nodiscard]] constexpr std::optional<execution::LiveEngineMode>
try_to_live_engine_mode(config::ExecutionMode mode) noexcept {
    switch (mode) {
        case config::ExecutionMode::Paper:
            return execution::LiveEngineMode::PAPER_TRADING;
        case config::ExecutionMode::Live:
            return execution::LiveEngineMode::LIVE_TRADING;
    }
    return std::nullopt;
}

/// Throwing mapping from pure config `ExecutionMode` to `execution::LiveEngineMode`.
[[nodiscard]] execution::LiveEngineMode to_live_engine_mode(config::ExecutionMode mode);

/// Machine-readable error classification for application bootstrap failures.
enum class BootstrapErrorCode {
    InvalidConfig,
    LiveTradingNotAllowed,
    EnvFileLoadFailed,
    OmsStartupRejected,
    DatabaseInitFailed,
    ComponentConstructionFailed
};

[[nodiscard]] constexpr std::string_view to_string_view(BootstrapErrorCode code) noexcept {
    switch (code) {
        case BootstrapErrorCode::InvalidConfig:
            return "InvalidConfig";
        case BootstrapErrorCode::LiveTradingNotAllowed:
            return "LiveTradingNotAllowed";
        case BootstrapErrorCode::EnvFileLoadFailed:
            return "EnvFileLoadFailed";
        case BootstrapErrorCode::OmsStartupRejected:
            return "OmsStartupRejected";
        case BootstrapErrorCode::DatabaseInitFailed:
            return "DatabaseInitFailed";
        case BootstrapErrorCode::ComponentConstructionFailed:
            return "ComponentConstructionFailed";
    }
    return "Unknown";
}

/// Structured error returned when `bootstrap_application()` fails closed.
struct BootstrapError {
    BootstrapErrorCode code{BootstrapErrorCode::InvalidConfig};
    std::string message;

    [[nodiscard]] bool operator==(const BootstrapError&) const noexcept = default;
};

/// Result returned by a `LiveCredentialLoader` hook.
struct CredentialLoadResult {
    std::optional<utils::BinanceCredentials> credentials{std::nullopt};
    std::string env_error;
    std::string credential_error;
};

/// Injectable credential loading callback used ONLY for eligible Spot Testnet LIVE startup.
using LiveCredentialLoader = std::function<CredentialLoadResult(
    const std::optional<std::filesystem::path>& executable_dir)>;

/// Default Spot Testnet credential loader backed by `ConfigLoader`.
///
/// Reads only Binance Spot Testnet credential keys from the resolved `.env` file
/// without mutating the global process environment. Pre-existing process environment
/// variables take strict precedence over `.env` entries.
[[nodiscard]] CredentialLoadResult load_spot_testnet_credentials_from_env(
    const std::optional<std::filesystem::path>& executable_dir = std::nullopt);

/// Optional bootstrap configuration and test seams.
struct BootstrapOptions {
    static constexpr double kDefaultRiskFractionPerTrade = 0.02;

    std::optional<std::filesystem::path> executable_dir{std::nullopt};
    double risk_fraction_per_trade{kDefaultRiskFractionPerTrade};
    std::vector<data::StreamSubscription> subscriptions{
        {"BTCUSDT", data::BinanceStreamKind::AggTrade},
        {"ETHUSDT", data::BinanceStreamKind::AggTrade},
    };
    LiveCredentialLoader credential_loader{};
};

/// Owns all bootstrapped runtime components in strict lifetime/destruction order.
///
/// Ownership and lifetime invariants:
/// - Constructor validates all non-null component invariants (`db_manager`, `streamer`,
///   `alpha_engine`, `risk_engine`, `engine`) and `oms` / `oms_decision.requires_oms`
///   consistency, throwing `std::invalid_argument` on violation.
/// - Non-copyable and non-movable so non-owning references held by `LiveEngine`
///   (`BinanceStreamer&`, `AlphaEngine&`, `RiskEngine&`) remain valid for the
///   entire lifetime of `LiveEngine`.
/// - `engine_` is declared LAST so `~LiveEngine()` always executes FIRST (stopping
///   and joining its worker thread) before `oms_`, `risk_engine_`, `alpha_engine_`,
///   `streamer_`, and `db_manager_` are destroyed.
class ApplicationRuntime {
public:
    ApplicationRuntime(
        config::AppConfig config,
        execution::OmsStartupDecision oms_decision,
        std::shared_ptr<persistence::DatabaseManager> db_manager,
        std::unique_ptr<data::BinanceStreamer> streamer,
        std::unique_ptr<alpha::AlphaEngine> alpha_engine,
        std::unique_ptr<risk::RiskEngine> risk_engine,
        std::shared_ptr<execution::BinanceOmsClient> oms,
        std::unique_ptr<execution::LiveEngine> engine);

    ~ApplicationRuntime() = default;

    ApplicationRuntime(const ApplicationRuntime&) = delete;
    ApplicationRuntime& operator=(const ApplicationRuntime&) = delete;
    ApplicationRuntime(ApplicationRuntime&&) = delete;
    ApplicationRuntime& operator=(ApplicationRuntime&&) = delete;

    void start();
    void stop();

    [[nodiscard]] const config::AppConfig& config() const noexcept { return config_; }
    [[nodiscard]] const execution::OmsStartupDecision& oms_decision() const noexcept {
        return oms_decision_;
    }
    [[nodiscard]] std::shared_ptr<persistence::DatabaseManager> db_manager() const noexcept {
        return db_manager_;
    }
    [[nodiscard]] data::BinanceStreamer& streamer() noexcept { return *streamer_; }
    [[nodiscard]] const data::BinanceStreamer& streamer() const noexcept { return *streamer_; }
    [[nodiscard]] alpha::AlphaEngine& alpha_engine() noexcept { return *alpha_engine_; }
    [[nodiscard]] const alpha::AlphaEngine& alpha_engine() const noexcept { return *alpha_engine_; }
    [[nodiscard]] risk::RiskEngine& risk_engine() noexcept { return *risk_engine_; }
    [[nodiscard]] const risk::RiskEngine& risk_engine() const noexcept { return *risk_engine_; }
    [[nodiscard]] std::shared_ptr<execution::BinanceOmsClient> oms() const noexcept {
        return oms_;
    }
    [[nodiscard]] execution::LiveEngine& engine() noexcept { return *engine_; }
    [[nodiscard]] const execution::LiveEngine& engine() const noexcept { return *engine_; }

private:
    config::AppConfig config_;
    execution::OmsStartupDecision oms_decision_;
    std::shared_ptr<persistence::DatabaseManager> db_manager_;
    std::unique_ptr<data::BinanceStreamer> streamer_;
    std::unique_ptr<alpha::AlphaEngine> alpha_engine_;
    std::unique_ptr<risk::RiskEngine> risk_engine_;
    std::shared_ptr<execution::BinanceOmsClient> oms_;
    std::unique_ptr<execution::LiveEngine> engine_;
};

/// Result of `bootstrap_application()`.
///
/// Invariant: exactly one of `ok()` or `has_error()` is true.
struct BootstrapResult {
    std::unique_ptr<ApplicationRuntime> runtime{nullptr};
    std::optional<BootstrapError> error{std::nullopt};

    [[nodiscard]] bool ok() const noexcept {
        return runtime != nullptr && !error.has_value();
    }

    [[nodiscard]] bool has_error() const noexcept {
        return runtime == nullptr && error.has_value();
    }
};

/// Validates `AppConfig`, enforces fail-closed LIVE authorization and `.env` isolation,
/// runs `execution::evaluate_oms_startup()`, initializes persistence, and wires all
/// runtime components without starting network or worker threads.
[[nodiscard]] BootstrapResult bootstrap_application(
    const config::AppConfig& app_config,
    const BootstrapOptions& options = {});

/// Formats a human-readable, secret-free startup configuration summary.
[[nodiscard]] std::string format_startup_summary(
    const config::AppConfig& config,
    const config::AppConfigSources& sources);

/// Resolves the directory containing the executable from `argv[0]`, if available.
[[nodiscard]] std::optional<std::filesystem::path> resolve_executable_dir(
    int argc,
    const char* const* argv);

namespace detail {

/// Pure credential resolution seam combining process-environment lookup (strict precedence)
/// with parsed `.env` entries, reading only Binance Spot Testnet credential keys.
[[nodiscard]] CredentialLoadResult resolve_spot_testnet_credentials(
    const std::function<std::optional<std::string>(std::string_view)>& process_env_lookup,
    const std::map<std::string, std::string>& dotenv_values);

/// Internal test seam for verifying component construction precedes SQLite initialization.
[[nodiscard]] BootstrapResult bootstrap_application_with_hooks(
    const config::AppConfig& app_config,
    const BootstrapOptions& options,
    const std::function<void()>& after_component_construction_hook,
    const std::function<void()>& before_db_init_hook);

} // namespace detail

} // namespace QuantXCore::app
