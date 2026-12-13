#include "QuantXCore/app/AppBootstrap.hpp"

#include <cmath>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "QuantXCore/alpha/CompositeAlphaStrategy.hpp"
#include "QuantXCore/alpha/MeanReversionStrategy.hpp"
#include "QuantXCore/config/BinanceEndpoints.hpp"

namespace QuantXCore::app {

namespace {

[[nodiscard]] BootstrapResult make_bootstrap_error(
    BootstrapErrorCode code,
    std::string message) {
    return BootstrapResult{
        nullptr,
        BootstrapError{code, std::move(message)},
    };
}

[[nodiscard]] bool is_spot_testnet_live_eligible(
    const config::AppConfig& app_config,
    execution::LiveEngineMode live_mode) noexcept {
    return live_mode == execution::LiveEngineMode::LIVE_TRADING &&
           app_config.allow_live_trading &&
           app_config.trading_config.market_type == config::MarketType::Spot &&
           app_config.trading_config.environment == config::Environment::SpotTestnet;
}

void register_default_strategies(alpha::AlphaEngine& alpha_engine) {
    alpha_engine.register_strategy(
        std::make_shared<alpha::CompositeAlphaStrategy>("BTCUSDT"));
    alpha_engine.register_strategy(
        std::make_shared<alpha::MeanReversionStrategy>("BTCUSDT"));
    alpha_engine.register_strategy(
        std::make_shared<alpha::CompositeAlphaStrategy>("ETHUSDT"));
    alpha_engine.register_strategy(
        std::make_shared<alpha::MeanReversionStrategy>("ETHUSDT"));
}

// Reads and parses a .env file into a local map without mutating the process environment.
// Missing .env files are allowed (returns empty map with empty error_message).
[[nodiscard]] std::optional<std::map<std::string, std::string>> read_env_file_map(
    const std::filesystem::path& filepath,
    std::string* error_message) {
    if (error_message != nullptr) {
        error_message->clear();
    }

    std::error_code ec;
    if (!std::filesystem::exists(filepath, ec)) {
        return std::map<std::string, std::string>{};
    }
    if (ec || !std::filesystem::is_regular_file(filepath, ec)) {
        if (error_message != nullptr) {
            *error_message = "Environment file path is not a regular file.";
        }
        return std::nullopt;
    }

    std::ifstream file(filepath, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        if (error_message != nullptr) {
            *error_message = "Failed to open environment file.";
        }
        return std::nullopt;
    }

    std::string content((std::istreambuf_iterator<char>(file)),
                        std::istreambuf_iterator<char>());
    if (file.bad()) {
        if (error_message != nullptr) {
            *error_message = "Failed to read environment file.";
        }
        return std::nullopt;
    }

    return utils::ConfigLoader::parse_env_content(content);
}

} // namespace

execution::LiveEngineMode to_live_engine_mode(config::ExecutionMode mode) {
    const auto mapped = try_to_live_engine_mode(mode);
    if (!mapped.has_value()) {
        throw std::invalid_argument("Unsupported config::ExecutionMode enum value.");
    }
    return *mapped;
}

namespace detail {

CredentialLoadResult resolve_spot_testnet_credentials(
    const std::function<std::optional<std::string>(std::string_view)>& process_env_lookup,
    const std::map<std::string, std::string>& dotenv_values) {
    CredentialLoadResult result;

    // Resolve only Binance Spot Testnet credential keys, giving strict precedence
    // to any variable defined in the process environment (even if empty or placeholder).
    const auto resolve_key = [&](std::string_view key) -> std::string {
        if (process_env_lookup) {
            if (const auto proc_val = process_env_lookup(key); proc_val.has_value()) {
                return utils::ConfigLoader::trim(*proc_val);
            }
        }
        if (const auto it = dotenv_values.find(std::string(key)); it != dotenv_values.end()) {
            return utils::ConfigLoader::trim(it->second);
        }
        return {};
    };

    const std::string api_key =
        resolve_key(utils::ConfigLoader::kBinanceTestnetApiKeyEnv);
    const std::string api_secret =
        resolve_key(utils::ConfigLoader::kBinanceTestnetApiSecretEnv);

    const bool missing_key = utils::ConfigLoader::is_placeholder_value(api_key);
    const bool missing_secret = utils::ConfigLoader::is_placeholder_value(api_secret);

    if (!missing_key && !missing_secret) {
        result.credentials = utils::BinanceCredentials{api_key, api_secret};
        return result;
    }

    std::string msg = "Missing or placeholder Binance Spot Testnet credentials:";
    if (missing_key) {
        msg += " ";
        msg += utils::ConfigLoader::kBinanceTestnetApiKeyEnv;
    }
    if (missing_secret) {
        if (missing_key) {
            msg += ",";
        }
        msg += " ";
        msg += utils::ConfigLoader::kBinanceTestnetApiSecretEnv;
    }
    msg += ".";

    const std::string legacy_secret =
        resolve_key(utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv);
    if (missing_secret && !legacy_secret.empty()) {
        msg += " Legacy environment variable ";
        msg += utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv;
        msg += " is set; rename it to ";
        msg += utils::ConfigLoader::kBinanceTestnetApiSecretEnv;
        msg += ".";
    }

    result.credential_error = std::move(msg);
    return result;
}

} // namespace detail

CredentialLoadResult load_spot_testnet_credentials_from_env(
    const std::optional<std::filesystem::path>& executable_dir) {
    std::map<std::string, std::string> dotenv_values;

    if (const auto resolved_path =
            utils::ConfigLoader::resolve_env_file_path(std::nullopt, executable_dir);
        resolved_path.has_value()) {
        std::string env_error;
        auto parsed_map = read_env_file_map(*resolved_path, &env_error);
        if (!env_error.empty()) {
            CredentialLoadResult failed;
            failed.env_error = std::move(env_error);
            return failed;
        }
        if (parsed_map.has_value()) {
            dotenv_values = std::move(*parsed_map);
        }
    }

    return detail::resolve_spot_testnet_credentials(
        config::ProcessEnvLookup{}, dotenv_values);
}

ApplicationRuntime::ApplicationRuntime(
    config::AppConfig config,
    execution::OmsStartupDecision oms_decision,
    std::shared_ptr<persistence::DatabaseManager> db_manager,
    std::unique_ptr<data::BinanceStreamer> streamer,
    std::unique_ptr<alpha::AlphaEngine> alpha_engine,
    std::unique_ptr<risk::RiskEngine> risk_engine,
    std::shared_ptr<execution::BinanceOmsClient> oms,
    std::unique_ptr<execution::LiveEngine> engine)
    : config_(std::move(config)),
      oms_decision_(std::move(oms_decision)),
      db_manager_(std::move(db_manager)),
      streamer_(std::move(streamer)),
      alpha_engine_(std::move(alpha_engine)),
      risk_engine_(std::move(risk_engine)),
      oms_(std::move(oms)),
      engine_(std::move(engine)) {
    if (!db_manager_) {
        throw std::invalid_argument("ApplicationRuntime requires a non-null DatabaseManager.");
    }
    if (!streamer_) {
        throw std::invalid_argument("ApplicationRuntime requires a non-null BinanceStreamer.");
    }
    if (!alpha_engine_) {
        throw std::invalid_argument("ApplicationRuntime requires a non-null AlphaEngine.");
    }
    if (!risk_engine_) {
        throw std::invalid_argument("ApplicationRuntime requires a non-null RiskEngine.");
    }
    if (!engine_) {
        throw std::invalid_argument("ApplicationRuntime requires a non-null LiveEngine.");
    }
    if (oms_decision_.requires_oms && !oms_) {
        throw std::invalid_argument(
            "ApplicationRuntime requires a non-null OMS client when OMS is enabled.");
    }
    if (!oms_decision_.requires_oms && oms_) {
        throw std::invalid_argument(
            "ApplicationRuntime must not hold an OMS client when OMS is disabled.");
    }
}

void ApplicationRuntime::start() {
    engine_->start();
}

void ApplicationRuntime::stop() {
    engine_->stop();
}

namespace detail {

BootstrapResult bootstrap_application_with_hooks(
    const config::AppConfig& app_config,
    const BootstrapOptions& options,
    const std::function<void()>& after_component_construction_hook,
    const std::function<void()>& before_db_init_hook) {
    // 1. Defense-in-depth validation of AppConfig and BootstrapOptions.
    const auto live_mode_opt = try_to_live_engine_mode(app_config.mode);
    if (!live_mode_opt.has_value()) {
        return make_bootstrap_error(
            BootstrapErrorCode::InvalidConfig,
            "Unsupported execution mode in application configuration.");
    }
    const execution::LiveEngineMode live_mode = *live_mode_opt;

    if (!app_config.trading_config.is_valid() ||
        !config::try_resolve_binance_endpoints(app_config.trading_config).has_value()) {
        return make_bootstrap_error(
            BootstrapErrorCode::InvalidConfig,
            "Market type and environment are incompatible.");
    }

    if (!std::isfinite(app_config.allocated_capital_usd) ||
        app_config.allocated_capital_usd <= 0.0) {
        return make_bootstrap_error(
            BootstrapErrorCode::InvalidConfig,
            "Allocated capital must be a finite positive number.");
    }

    const auto normalized_db_path = config::parse_db_path(app_config.db_path);
    if (!normalized_db_path.has_value()) {
        return make_bootstrap_error(
            BootstrapErrorCode::InvalidConfig,
            "Database path must be non-empty and contain no control characters.");
    }

    if (!std::isfinite(options.risk_fraction_per_trade) ||
        options.risk_fraction_per_trade <= 0.0 ||
        options.risk_fraction_per_trade > 1.0) {
        return make_bootstrap_error(
            BootstrapErrorCode::InvalidConfig,
            "Risk fraction per trade must be finite and within (0.0, 1.0].");
    }

    if (options.subscriptions.empty()) {
        return make_bootstrap_error(
            BootstrapErrorCode::InvalidConfig,
            "At least one market data stream subscription is required.");
    }

    // Enforce CLI-only LIVE authorization even if AppConfig was constructed directly.
    if (live_mode == execution::LiveEngineMode::LIVE_TRADING &&
        !app_config.allow_live_trading) {
        return make_bootstrap_error(
            BootstrapErrorCode::LiveTradingNotAllowed,
            "LIVE execution mode requires the explicit CLI-only '--allow-live-trading' flag.");
    }

    // 2. Strict .env isolation: read ONLY Binance credentials from .env for eligible
    //    Spot Testnet LIVE_TRADING startup without mutating the process environment.
    std::optional<utils::BinanceCredentials> credentials;
    std::string credential_error;
    if (is_spot_testnet_live_eligible(app_config, live_mode)) {
        CredentialLoadResult cred_result = options.credential_loader
            ? options.credential_loader(options.executable_dir)
            : load_spot_testnet_credentials_from_env(options.executable_dir);
        if (!cred_result.env_error.empty()) {
            return make_bootstrap_error(
                BootstrapErrorCode::EnvFileLoadFailed,
                std::move(cred_result.env_error));
        }
        credentials = std::move(cred_result.credentials);
        credential_error = std::move(cred_result.credential_error);
    }

    // 3. Authoritative OMS startup validation BEFORE constructing components or touching SQLite.
    const auto oms_decision = execution::evaluate_oms_startup(
        live_mode, app_config.trading_config, credentials, credential_error);
    if (!oms_decision.allowed) {
        return make_bootstrap_error(
            BootstrapErrorCode::OmsStartupRejected,
            oms_decision.message);
    }

    // 4. Construct all non-persistence runtime components in strict lifetime order
    //    BEFORE initializing SQLite (so component construction failures never leave
    //    a newly created database file on disk).
    std::unique_ptr<data::BinanceStreamer> streamer;
    std::unique_ptr<alpha::AlphaEngine> alpha_engine;
    std::unique_ptr<risk::RiskEngine> risk_engine;
    std::shared_ptr<execution::BinanceOmsClient> oms;
    std::unique_ptr<execution::LiveEngine> engine;

    try {
        data::BinanceStreamerConfig streamer_config;
        streamer_config.market = app_config.trading_config.market_type;
        streamer_config.environment = app_config.trading_config.environment;
        streamer_config.subscriptions = options.subscriptions;
        streamer = std::make_unique<data::BinanceStreamer>(std::move(streamer_config));

        alpha_engine = std::make_unique<alpha::AlphaEngine>();
        register_default_strategies(*alpha_engine);

        risk::RiskLimits limits;
        limits.allocated_capital_usd = app_config.allocated_capital_usd;
        limits.max_position_size_usd = app_config.allocated_capital_usd;

        risk::AccountState initial_state;
        initial_state.balance = app_config.allocated_capital_usd;
        risk_engine = std::make_unique<risk::RiskEngine>(limits, initial_state);

        oms = execution::create_validated_oms_client(
            live_mode, app_config.trading_config, credentials, credential_error);

        engine = std::make_unique<execution::LiveEngine>(
            *streamer,
            *alpha_engine,
            *risk_engine,
            oms,
            live_mode,
            app_config.trading_config,
            options.risk_fraction_per_trade);

        if (after_component_construction_hook) {
            after_component_construction_hook();
        }
    } catch (const std::exception& e) {
        engine.reset();
        return make_bootstrap_error(
            BootstrapErrorCode::ComponentConstructionFailed,
            e.what());
    }

    // 5. Initialize SQLite persistence ONLY after all other runtime components succeeded.
    if (before_db_init_hook) {
        before_db_init_hook();
    }
    auto db_manager = std::make_shared<persistence::DatabaseManager>(*normalized_db_path);
    if (!db_manager->init()) {
        engine.reset();
        return make_bootstrap_error(
            BootstrapErrorCode::DatabaseInitFailed,
            "Failed to initialize SQLite database at '" + *normalized_db_path + "'.");
    }
    engine->set_db_manager(db_manager);

    config::AppConfig resolved_config = app_config;
    resolved_config.db_path = *normalized_db_path;

    try {
        auto runtime = std::make_unique<ApplicationRuntime>(
            std::move(resolved_config),
            oms_decision,
            std::move(db_manager),
            std::move(streamer),
            std::move(alpha_engine),
            std::move(risk_engine),
            std::move(oms),
            std::move(engine));

        return BootstrapResult{std::move(runtime), std::nullopt};
    } catch (const std::exception& e) {
        engine.reset();
        return make_bootstrap_error(
            BootstrapErrorCode::ComponentConstructionFailed,
            e.what());
    }
}

} // namespace detail

BootstrapResult bootstrap_application(
    const config::AppConfig& app_config,
    const BootstrapOptions& options) {
    return detail::bootstrap_application_with_hooks(app_config, options, {}, {});
}

std::string format_startup_summary(
    const config::AppConfig& config,
    const config::AppConfigSources& sources) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "  Market          : " << config::to_string_view(config.trading_config.market_type)
        << " (source: " << config::to_string_view(sources.market) << ")\n";
    oss << "  Environment     : " << config::to_string_view(config.trading_config.environment)
        << " (source: " << config::to_string_view(sources.environment) << ")\n";
    oss << "  Execution Mode  : " << config::to_string_view(config.mode)
        << " (source: " << config::to_string_view(sources.mode) << ")\n";
    oss << "  Live Authorized : " << (config.allow_live_trading ? "yes" : "no")
        << " (source: " << config::to_string_view(sources.allow_live_trading) << ")\n";
    oss << "  Capital (USDT)  : " << config.allocated_capital_usd
        << " (source: " << config::to_string_view(sources.capital) << ")\n";
    oss << "  Database Path   : " << config.db_path
        << " (source: " << config::to_string_view(sources.db_path) << ")\n";
    return oss.str();
}

std::optional<std::filesystem::path> resolve_executable_dir(
    int argc,
    const char* const* argv) {
    if (argc <= 0 || argv == nullptr || argv[0] == nullptr || argv[0][0] == '\0') {
        return std::nullopt;
    }
    std::error_code ec;
    const auto exe_path = std::filesystem::weakly_canonical(std::filesystem::path(argv[0]), ec);
    if (!ec && exe_path.has_parent_path()) {
        return exe_path.parent_path();
    }
    return std::nullopt;
}

} // namespace QuantXCore::app
