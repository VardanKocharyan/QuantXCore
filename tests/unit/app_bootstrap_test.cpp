#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#if !defined(_WIN32)
#include <stdlib.h>
#include <unistd.h>
#endif

#include "QuantXCore/app/AppBootstrap.hpp"
#include "QuantXCore/config/AppConfig.hpp"
#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/utils/ConfigLoader.hpp"

namespace QuantXCore::app {
namespace {

static_assert(!std::is_copy_constructible_v<ApplicationRuntime>);
static_assert(!std::is_copy_assignable_v<ApplicationRuntime>);
static_assert(!std::is_move_constructible_v<ApplicationRuntime>);
static_assert(!std::is_move_assignable_v<ApplicationRuntime>);

void set_test_env(const std::string& name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name.c_str(), value.c_str());
#else
    ::setenv(name.c_str(), value.c_str(), 1);
#endif
}

void unset_test_env(const std::string& name) {
#if defined(_WIN32)
    _putenv_s(name.c_str(), "");
#else
    ::unsetenv(name.c_str());
#endif
}

class ScopedEnvVar {
public:
    explicit ScopedEnvVar(std::string name) : name_(std::move(name)) {
        if (const char* current = std::getenv(name_.c_str()); current != nullptr) {
            original_ = std::string(current);
        }
    }

    ~ScopedEnvVar() {
        if (original_.has_value()) {
            set_test_env(name_, *original_);
        } else {
            unset_test_env(name_);
        }
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

    void set(const std::string& value) const { set_test_env(name_, value); }
    void unset() const { unset_test_env(name_); }

private:
    std::string name_;
    std::optional<std::string> original_;
};

class TempDir {
public:
    TempDir() {
        static std::atomic<uint64_t> counter{0};
        const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
        const uint64_t pid = 0;
#else
        const uint64_t pid = static_cast<uint64_t>(::getpid());
#endif
        path_ = std::filesystem::temp_directory_path() /
                ("quantxcore_app_bootstrap_test_" + std::to_string(pid) + "_" +
                 std::to_string(seq));
        std::filesystem::create_directories(path_);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void write_text_file(const std::filesystem::path& path, std::string_view content) {
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << "Failed to open " << path;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(out.good()) << "Failed to write " << path;
}

TEST(AppBootstrapModeMappingTest, MapsKnownModesAndRejectsUnknownMode) {
    EXPECT_EQ(try_to_live_engine_mode(config::ExecutionMode::Paper),
              execution::LiveEngineMode::PAPER_TRADING);
    EXPECT_EQ(try_to_live_engine_mode(config::ExecutionMode::Live),
              execution::LiveEngineMode::LIVE_TRADING);
    EXPECT_EQ(to_live_engine_mode(config::ExecutionMode::Paper),
              execution::LiveEngineMode::PAPER_TRADING);
    EXPECT_EQ(to_live_engine_mode(config::ExecutionMode::Live),
              execution::LiveEngineMode::LIVE_TRADING);

    const auto invalid_mode = static_cast<config::ExecutionMode>(99);
    EXPECT_FALSE(try_to_live_engine_mode(invalid_mode).has_value());
    EXPECT_THROW(static_cast<void>(to_live_engine_mode(invalid_mode)), std::invalid_argument);
}

TEST(AppBootstrapTest, PaperModeSupportsAllFourValidTradingConfigsWithoutTouchingCredentials) {
    constexpr std::array<config::TradingConfig, 4> kValidConfigs = {{
        {config::MarketType::Spot, config::Environment::SpotTestnet},
        {config::MarketType::Spot, config::Environment::Production},
        {config::MarketType::UsdMFutures, config::Environment::FuturesTestnet},
        {config::MarketType::UsdMFutures, config::Environment::Production},
    }};

    TempDir temp_dir;
    int db_index = 0;

    for (const auto& trading_cfg : kValidConfigs) {
        const auto db_file = temp_dir.path() / ("paper_" + std::to_string(db_index++) + ".db");

        config::AppConfig cfg;
        cfg.trading_config = trading_cfg;
        cfg.mode = config::ExecutionMode::Paper;
        cfg.allocated_capital_usd = 2500.0;
        cfg.db_path = db_file.string();
        cfg.allow_live_trading = false;

        int cred_loader_calls = 0;
        BootstrapOptions opts;
        opts.credential_loader = [&](const std::optional<std::filesystem::path>&) {
            ++cred_loader_calls;
            return CredentialLoadResult{};
        };

        auto result = bootstrap_application(cfg, opts);
        ASSERT_TRUE(result.ok()) << (result.error ? result.error->message : "unknown error");
        EXPECT_FALSE(result.has_error());
        EXPECT_EQ(cred_loader_calls, 0);

        auto& runtime = *result.runtime;
        EXPECT_EQ(runtime.config().trading_config, trading_cfg);
        EXPECT_EQ(runtime.config().mode, config::ExecutionMode::Paper);
        EXPECT_DOUBLE_EQ(runtime.config().allocated_capital_usd, 2500.0);
        EXPECT_EQ(runtime.config().db_path, db_file.string());

        EXPECT_TRUE(runtime.oms_decision().allowed);
        EXPECT_FALSE(runtime.oms_decision().requires_oms);
        EXPECT_EQ(runtime.oms(), nullptr);

        const auto expected_endpoints = config::resolve_binance_endpoints(trading_cfg);
        EXPECT_EQ(runtime.streamer().trading_config(), trading_cfg);
        EXPECT_EQ(runtime.streamer().resolved_endpoint(), expected_endpoints.market_data_ws);
        EXPECT_FALSE(runtime.streamer().is_running());

        EXPECT_GE(runtime.alpha_engine().strategy_count(), 3u);
        EXPECT_DOUBLE_EQ(runtime.risk_engine().limits().allocated_capital_usd, 2500.0);
        EXPECT_DOUBLE_EQ(runtime.risk_engine().limits().max_position_size_usd, 2500.0);
        EXPECT_DOUBLE_EQ(runtime.risk_engine().account_state().balance, 2500.0);

        EXPECT_EQ(runtime.engine().mode(), execution::LiveEngineMode::PAPER_TRADING);
        EXPECT_EQ(runtime.engine().trading_config(), trading_cfg);
        EXPECT_EQ(runtime.engine().db_manager(), runtime.db_manager().get());
        EXPECT_FALSE(runtime.engine().is_running());
        EXPECT_TRUE(std::filesystem::exists(db_file));
    }
}

TEST(AppBootstrapTest, RuntimeStartStopAndDestructionOrderAreClean) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "lifecycle.db";

    config::AppConfig cfg;
    cfg.db_path = db_file.string();

    BootstrapOptions opts;
    opts.credential_loader = [](const std::optional<std::filesystem::path>&) {
        ADD_FAILURE() << "PAPER mode must never invoke credential_loader";
        return CredentialLoadResult{};
    };

    auto result = bootstrap_application(cfg, opts);
    ASSERT_TRUE(result.ok());

    result.runtime->start();
    EXPECT_TRUE(result.runtime->engine().is_running());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Destroy runtime while running to verify ~LiveEngine() stops worker thread
    // before streamer_, alpha_engine_, risk_engine_, oms_, and db_manager_ are destroyed.
    result.runtime.reset();
    SUCCEED();
}

TEST(AppBootstrapTest, RejectsLiveModeWithoutAllowLiveTradingFlagBeforeSideEffects) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "should_not_exist.db";

    config::AppConfig cfg;
    cfg.trading_config = {config::MarketType::Spot, config::Environment::SpotTestnet};
    cfg.mode = config::ExecutionMode::Live;
    cfg.allow_live_trading = false;
    cfg.db_path = db_file.string();

    int cred_loader_calls = 0;
    BootstrapOptions opts;
    opts.credential_loader = [&](const std::optional<std::filesystem::path>&) {
        ++cred_loader_calls;
        return CredentialLoadResult{};
    };

    auto result = bootstrap_application(cfg, opts);
    ASSERT_TRUE(result.has_error());
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.error->code, BootstrapErrorCode::LiveTradingNotAllowed);
    EXPECT_EQ(cred_loader_calls, 0);
    EXPECT_FALSE(std::filesystem::exists(db_file));
}

TEST(AppBootstrapTest, LiveSpotTestnetSucceedsWithValidCredentialsAndAuthoritativeEndpoints) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "live_spot_testnet.db";

    config::AppConfig cfg;
    cfg.trading_config = {config::MarketType::Spot, config::Environment::SpotTestnet};
    cfg.mode = config::ExecutionMode::Live;
    cfg.allow_live_trading = true;
    cfg.allocated_capital_usd = 500.0;
    cfg.db_path = db_file.string();

    int cred_loader_calls = 0;
    std::optional<std::filesystem::path> received_exe_dir;
    BootstrapOptions opts;
    opts.executable_dir = temp_dir.path();
    opts.credential_loader = [&](const std::optional<std::filesystem::path>& exe_dir) {
        ++cred_loader_calls;
        received_exe_dir = exe_dir;
        CredentialLoadResult cred;
        cred.credentials = utils::BinanceCredentials{
            "test_spot_testnet_api_key_12345",
            "test_spot_testnet_api_secret_67890"
        };
        return cred;
    };

    auto result = bootstrap_application(cfg, opts);
    ASSERT_TRUE(result.ok()) << (result.error ? result.error->message : "unknown error");
    EXPECT_EQ(cred_loader_calls, 1);
    EXPECT_EQ(received_exe_dir, temp_dir.path());

    auto& runtime = *result.runtime;
    EXPECT_TRUE(runtime.oms_decision().allowed);
    EXPECT_TRUE(runtime.oms_decision().requires_oms);
    ASSERT_NE(runtime.oms(), nullptr);

    const auto expected_endpoints =
        config::resolve_binance_endpoints(cfg.trading_config);
    EXPECT_EQ(runtime.oms()->trading_config(), cfg.trading_config);
    EXPECT_EQ(runtime.oms()->resolved_endpoint(), expected_endpoints.rest);
    EXPECT_EQ(runtime.streamer().resolved_endpoint(), expected_endpoints.market_data_ws);
    EXPECT_EQ(runtime.engine().mode(), execution::LiveEngineMode::LIVE_TRADING);
    EXPECT_EQ(runtime.engine().trading_config(), cfg.trading_config);
    EXPECT_TRUE(std::filesystem::exists(db_file));
}

TEST(AppBootstrapTest, RejectsLiveUnsupportedTargetsWithoutLoadingEnvOrCreatingDb) {
    constexpr std::array<config::TradingConfig, 3> kUnsupportedLiveTargets = {{
        {config::MarketType::Spot, config::Environment::Production},
        {config::MarketType::UsdMFutures, config::Environment::FuturesTestnet},
        {config::MarketType::UsdMFutures, config::Environment::Production},
    }};

    TempDir temp_dir;
    int idx = 0;

    for (const auto& target : kUnsupportedLiveTargets) {
        const auto db_file = temp_dir.path() / ("rejected_live_" + std::to_string(idx++) + ".db");

        config::AppConfig cfg;
        cfg.trading_config = target;
        cfg.mode = config::ExecutionMode::Live;
        cfg.allow_live_trading = true;
        cfg.db_path = db_file.string();

        int cred_loader_calls = 0;
        BootstrapOptions opts;
        opts.credential_loader = [&](const std::optional<std::filesystem::path>&) {
            ++cred_loader_calls;
            return CredentialLoadResult{};
        };

        auto result = bootstrap_application(cfg, opts);
        ASSERT_TRUE(result.has_error());
        EXPECT_EQ(result.error->code, BootstrapErrorCode::OmsStartupRejected);
        EXPECT_EQ(cred_loader_calls, 0);
        EXPECT_FALSE(std::filesystem::exists(db_file));
    }
}

TEST(AppBootstrapTest, RejectsLiveSpotTestnetWithMissingOrPlaceholderCredentialsWithoutCreatingDb) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "missing_creds.db";

    config::AppConfig cfg;
    cfg.trading_config = {config::MarketType::Spot, config::Environment::SpotTestnet};
    cfg.mode = config::ExecutionMode::Live;
    cfg.allow_live_trading = true;
    cfg.db_path = db_file.string();

    int cred_loader_calls = 0;
    BootstrapOptions opts;
    opts.credential_loader = [&](const std::optional<std::filesystem::path>&) {
        ++cred_loader_calls;
        CredentialLoadResult res;
        res.credentials = utils::BinanceCredentials{
            "your_binance_testnet_api_key_here",
            "secret_should_never_leak_999"
        };
        res.credential_error = "Leaked secret_should_never_leak_999";
        return res;
    };

    auto result = bootstrap_application(cfg, opts);
    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(cred_loader_calls, 1);
    EXPECT_EQ(result.error->code, BootstrapErrorCode::OmsStartupRejected);
    EXPECT_EQ(result.error->message.find("secret_should_never_leak_999"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(db_file));
}

TEST(AppBootstrapTest, RejectsLiveSpotTestnetWhenEnvFileLoadFails) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "env_fail.db";

    config::AppConfig cfg;
    cfg.trading_config = {config::MarketType::Spot, config::Environment::SpotTestnet};
    cfg.mode = config::ExecutionMode::Live;
    cfg.allow_live_trading = true;
    cfg.db_path = db_file.string();

    BootstrapOptions opts;
    opts.credential_loader = [](const std::optional<std::filesystem::path>&) {
        CredentialLoadResult res;
        res.env_error = "Environment file path is not a regular file.";
        return res;
    };

    auto result = bootstrap_application(cfg, opts);
    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error->code, BootstrapErrorCode::EnvFileLoadFailed);
    EXPECT_EQ(result.error->message, "Environment file path is not a regular file.");
    EXPECT_FALSE(std::filesystem::exists(db_file));
}

TEST(AppBootstrapTest, RejectsInvalidAppConfigAndOptionsDefenseInDepth) {
    TempDir temp_dir;
    const auto valid_db = temp_dir.path() / "unused.db";

    // Incompatible market/environment
    {
        config::AppConfig cfg;
        cfg.trading_config = {config::MarketType::Spot, config::Environment::FuturesTestnet};
        cfg.db_path = valid_db.string();
        auto res = bootstrap_application(cfg);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, BootstrapErrorCode::InvalidConfig);
    }

    // Invalid capital values
    for (double bad_capital : {0.0, -100.0, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
        config::AppConfig cfg;
        cfg.allocated_capital_usd = bad_capital;
        cfg.db_path = valid_db.string();
        auto res = bootstrap_application(cfg);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, BootstrapErrorCode::InvalidConfig);
    }

    // Invalid db_path
    for (const std::string& bad_path : {std::string(""), std::string("   "), std::string("a\nb.db")}) {
        config::AppConfig cfg;
        cfg.db_path = bad_path;
        auto res = bootstrap_application(cfg);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, BootstrapErrorCode::InvalidConfig);
    }

    // Invalid risk_fraction_per_trade
    for (double bad_risk : {0.0, -0.05, 1.5, std::numeric_limits<double>::quiet_NaN()}) {
        config::AppConfig cfg;
        cfg.db_path = valid_db.string();
        BootstrapOptions opts;
        opts.risk_fraction_per_trade = bad_risk;
        auto res = bootstrap_application(cfg, opts);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, BootstrapErrorCode::InvalidConfig);
    }

    // Empty subscriptions
    {
        config::AppConfig cfg;
        cfg.db_path = valid_db.string();
        BootstrapOptions opts;
        opts.subscriptions.clear();
        auto res = bootstrap_application(cfg, opts);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, BootstrapErrorCode::InvalidConfig);
    }

    // Unknown mode enum
    {
        config::AppConfig cfg;
        cfg.mode = static_cast<config::ExecutionMode>(77);
        cfg.db_path = valid_db.string();
        auto res = bootstrap_application(cfg);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, BootstrapErrorCode::InvalidConfig);
    }

    EXPECT_FALSE(std::filesystem::exists(valid_db));
}

TEST(AppBootstrapTest, ReportsDatabaseInitFailureWhenDbPathIsDirectory) {
    TempDir temp_dir;

    config::AppConfig cfg;
    cfg.db_path = temp_dir.path().string();

    auto res = bootstrap_application(cfg);
    ASSERT_TRUE(res.has_error());
    EXPECT_EQ(res.error->code, BootstrapErrorCode::DatabaseInitFailed);
}

TEST(AppBootstrapTest, DotEnvFileNeverInfluencesParsedAppConfigAndLoadsCredentialsOnlyForLiveSpotTestnet) {
    TempDir temp_dir;
    const auto dotenv_path = temp_dir.path() / ".env";
    const auto paper_db = temp_dir.path() / "paper_isolated.db";
    const auto live_db = temp_dir.path() / "live_isolated.db";

    write_text_file(
        dotenv_path,
        "QUANTXCORE_MARKET=futures\n"
        "QUANTXCORE_ENVIRONMENT=production\n"
        "QUANTXCORE_MODE=live\n"
        "QUANTXCORE_CAPITAL=99999\n"
        "QUANTXCORE_DB_PATH=/tmp/should_not_be_used.db\n"
        "BINANCE_TESTNET_API_KEY=dotenv_spot_testnet_key_abc\n"
        "BINANCE_TESTNET_API_SECRET=dotenv_spot_testnet_secret_xyz\n");

    ScopedEnvVar env_file(utils::ConfigLoader::kEnvFileOverrideEnv);
    ScopedEnvVar env_market(std::string(config::AppConfig::kMarketEnvVar));
    ScopedEnvVar env_env(std::string(config::AppConfig::kEnvironmentEnvVar));
    ScopedEnvVar env_mode(std::string(config::AppConfig::kModeEnvVar));
    ScopedEnvVar env_capital(std::string(config::AppConfig::kCapitalEnvVar));
    ScopedEnvVar env_db(std::string(config::AppConfig::kDbPathEnvVar));
    ScopedEnvVar env_api_key(utils::ConfigLoader::kBinanceTestnetApiKeyEnv);
    ScopedEnvVar env_api_secret(utils::ConfigLoader::kBinanceTestnetApiSecretEnv);

    env_file.set(dotenv_path.string());
    env_market.unset();
    env_env.unset();
    env_mode.unset();
    env_capital.set("1500");
    env_db.set(paper_db.string());
    env_api_key.unset();
    env_api_secret.unset();

    // 1. PAPER mode: parse with ProcessEnvLookup{} BEFORE any .env load.
    {
        const std::vector<std::string> args = {};
        const auto parsed = config::parse_app_config(args, config::ProcessEnvLookup{});
        ASSERT_TRUE(parsed.ok());
        EXPECT_EQ(parsed.config->trading_config.market_type, config::MarketType::Spot);
        EXPECT_EQ(parsed.config->trading_config.environment, config::Environment::SpotTestnet);
        EXPECT_EQ(parsed.config->mode, config::ExecutionMode::Paper);
        EXPECT_DOUBLE_EQ(parsed.config->allocated_capital_usd, 1500.0);
        EXPECT_EQ(parsed.config->db_path, paper_db.string());

        auto bootstrapped = bootstrap_application(*parsed.config);
        ASSERT_TRUE(bootstrapped.ok());
        EXPECT_EQ(bootstrapped.runtime->oms(), nullptr);

        // .env must NOT have been loaded during PAPER startup.
        EXPECT_EQ(std::getenv(utils::ConfigLoader::kBinanceTestnetApiKeyEnv), nullptr);
        EXPECT_EQ(std::getenv(utils::ConfigLoader::kBinanceTestnetApiSecretEnv), nullptr);
    }

    // 2. LIVE SpotTestnet: parse with ProcessEnvLookup{} FIRST, then bootstrap loads .env
    //    for credentials only, without retroactively altering parsed AppConfig.
    {
        const std::string live_db_str = live_db.string();
        const std::array<const char*, 6> argv = {
            "quantxcore",
            "--mode", "live",
            "--allow-live-trading",
            "--db-path", live_db_str.c_str()
        };
        const auto parsed = config::parse_app_config(
            static_cast<int>(argv.size()), argv.data(), config::ProcessEnvLookup{});
        ASSERT_TRUE(parsed.ok());
        EXPECT_EQ(parsed.config->trading_config.market_type, config::MarketType::Spot);
        EXPECT_EQ(parsed.config->trading_config.environment, config::Environment::SpotTestnet);
        EXPECT_EQ(parsed.config->mode, config::ExecutionMode::Live);
        EXPECT_TRUE(parsed.config->allow_live_trading);
        EXPECT_DOUBLE_EQ(parsed.config->allocated_capital_usd, 1500.0);
        EXPECT_EQ(parsed.config->db_path, live_db_str);

        auto bootstrapped = bootstrap_application(*parsed.config);
        ASSERT_TRUE(bootstrapped.ok())
            << (bootstrapped.error ? bootstrapped.error->message : "unknown error");
        ASSERT_NE(bootstrapped.runtime->oms(), nullptr);
        EXPECT_EQ(bootstrapped.runtime->engine().mode(), execution::LiveEngineMode::LIVE_TRADING);
        EXPECT_DOUBLE_EQ(bootstrapped.runtime->config().allocated_capital_usd, 1500.0);
        EXPECT_EQ(bootstrapped.runtime->config().db_path, live_db_str);
    }
}

TEST(AppBootstrapTest, FormatsStartupSummaryWithSourcesAndNoSecrets) {
    config::AppConfig cfg;
    cfg.trading_config = {config::MarketType::UsdMFutures, config::Environment::FuturesTestnet};
    cfg.mode = config::ExecutionMode::Paper;
    cfg.allocated_capital_usd = 2000.0;
    cfg.db_path = "custom.db";
    cfg.allow_live_trading = false;

    config::AppConfigSources sources;
    sources.market = config::ConfigValueSource::Cli;
    sources.environment = config::ConfigValueSource::Default;
    sources.mode = config::ConfigValueSource::Environment;
    sources.capital = config::ConfigValueSource::Cli;
    sources.db_path = config::ConfigValueSource::Environment;
    sources.allow_live_trading = config::ConfigValueSource::Default;

    const std::string summary = format_startup_summary(cfg, sources);
    EXPECT_NE(summary.find("usdm-futures"), std::string::npos);
    EXPECT_NE(summary.find("futures-testnet"), std::string::npos);
    EXPECT_NE(summary.find("paper"), std::string::npos);
    EXPECT_NE(summary.find("2000.00"), std::string::npos);
    EXPECT_NE(summary.find("custom.db"), std::string::npos);
    EXPECT_NE(summary.find("source: cli"), std::string::npos);
    EXPECT_NE(summary.find("source: environment"), std::string::npos);
    EXPECT_NE(summary.find("source: default"), std::string::npos);
}

TEST(AppBootstrapTest, ResolveExecutableDirHandlesNullAndEmptyArgvSafely) {
    EXPECT_FALSE(resolve_executable_dir(0, nullptr).has_value());
    EXPECT_FALSE(resolve_executable_dir(-1, nullptr).has_value());
    const char* empty_argv[] = {""};
    EXPECT_FALSE(resolve_executable_dir(1, empty_argv).has_value());
    const char* null_entry_argv[] = {nullptr};
    EXPECT_FALSE(resolve_executable_dir(1, null_entry_argv).has_value());
}

// ============================================================================
// M1 Regression & Property Tests:
// Load only Binance credentials from .env without mutating process env;
// preserve strict process-environment precedence.
// ============================================================================

TEST(AppBootstrapM1Test, LoadSpotTestnetCredentialsDoesNotMutateGlobalProcessEnv) {
    TempDir temp_dir;
    const auto dotenv_path = temp_dir.path() / ".env";
    const auto live_db = temp_dir.path() / "m1_live.db";

    write_text_file(
        dotenv_path,
        "QUANTXCORE_MARKET=futures\n"
        "QUANTXCORE_ENVIRONMENT=production\n"
        "QUANTXCORE_MODE=live\n"
        "QUANTXCORE_CAPITAL=77777\n"
        "QUANTXCORE_DB_PATH=/tmp/m1_should_never_be_set.db\n"
        "UNRELATED_M1_DOTENV_VAR=must_not_mutate_environ\n"
        "BINANCE_TESTNET_API_KEY=m1_dotenv_key_12345\n"
        "BINANCE_TESTNET_API_SECRET=m1_dotenv_secret_67890\n");

    ScopedEnvVar env_file(utils::ConfigLoader::kEnvFileOverrideEnv);
    ScopedEnvVar env_market(std::string(config::AppConfig::kMarketEnvVar));
    ScopedEnvVar env_env(std::string(config::AppConfig::kEnvironmentEnvVar));
    ScopedEnvVar env_mode(std::string(config::AppConfig::kModeEnvVar));
    ScopedEnvVar env_capital(std::string(config::AppConfig::kCapitalEnvVar));
    ScopedEnvVar env_db(std::string(config::AppConfig::kDbPathEnvVar));
    ScopedEnvVar env_unrelated("UNRELATED_M1_DOTENV_VAR");
    ScopedEnvVar env_api_key(utils::ConfigLoader::kBinanceTestnetApiKeyEnv);
    ScopedEnvVar env_api_secret(utils::ConfigLoader::kBinanceTestnetApiSecretEnv);

    env_file.set(dotenv_path.string());
    env_market.unset();
    env_env.unset();
    env_mode.unset();
    env_capital.unset();
    env_db.unset();
    env_unrelated.unset();
    env_api_key.unset();
    env_api_secret.unset();

    // Direct loader check
    const auto loaded = load_spot_testnet_credentials_from_env();
    EXPECT_TRUE(loaded.env_error.empty());
    EXPECT_TRUE(loaded.credential_error.empty());
    ASSERT_TRUE(loaded.credentials.has_value());
    EXPECT_EQ(loaded.credentials->api_key, "m1_dotenv_key_12345");
    EXPECT_EQ(loaded.credentials->api_secret, "m1_dotenv_secret_67890");

    // End-to-end LIVE SpotTestnet bootstrap check
    config::AppConfig cfg;
    cfg.trading_config = {config::MarketType::Spot, config::Environment::SpotTestnet};
    cfg.mode = config::ExecutionMode::Live;
    cfg.allow_live_trading = true;
    cfg.db_path = live_db.string();

    auto bootstrapped = bootstrap_application(cfg);
    ASSERT_TRUE(bootstrapped.ok())
        << (bootstrapped.error ? bootstrapped.error->message : "unknown error");
    ASSERT_NE(bootstrapped.runtime->oms(), nullptr);

    // None of the .env variables (credential or non-credential) may mutate global environ.
    EXPECT_EQ(std::getenv(std::string(config::AppConfig::kMarketEnvVar).c_str()), nullptr);
    EXPECT_EQ(std::getenv(std::string(config::AppConfig::kEnvironmentEnvVar).c_str()), nullptr);
    EXPECT_EQ(std::getenv(std::string(config::AppConfig::kModeEnvVar).c_str()), nullptr);
    EXPECT_EQ(std::getenv(std::string(config::AppConfig::kCapitalEnvVar).c_str()), nullptr);
    EXPECT_EQ(std::getenv(std::string(config::AppConfig::kDbPathEnvVar).c_str()), nullptr);
    EXPECT_EQ(std::getenv("UNRELATED_M1_DOTENV_VAR"), nullptr);
    EXPECT_EQ(std::getenv(utils::ConfigLoader::kBinanceTestnetApiKeyEnv), nullptr);
    EXPECT_EQ(std::getenv(utils::ConfigLoader::kBinanceTestnetApiSecretEnv), nullptr);
}

TEST(AppBootstrapM1Test, ProcessEnvTakesStrictPrecedenceOverDotEnvIncludingEmptyAndPlaceholder) {
    TempDir temp_dir;
    const auto dotenv_path = temp_dir.path() / ".env";

    write_text_file(
        dotenv_path,
        "BINANCE_TESTNET_API_KEY=dotenv_key_valid\n"
        "BINANCE_TESTNET_API_SECRET=dotenv_secret_valid\n"
        "BINANCE_TESTNET_SECRET_KEY=dotenv_legacy_secret\n");

    ScopedEnvVar env_file(utils::ConfigLoader::kEnvFileOverrideEnv);
    ScopedEnvVar env_api_key(utils::ConfigLoader::kBinanceTestnetApiKeyEnv);
    ScopedEnvVar env_api_secret(utils::ConfigLoader::kBinanceTestnetApiSecretEnv);
    ScopedEnvVar env_legacy_secret(utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv);

    env_file.set(dotenv_path.string());
    env_legacy_secret.unset();

    // 1. Process env valid key overrides .env key; .env secret fills unset secret without mutating env.
    env_api_key.set("proc_key_override");
    env_api_secret.unset();
    {
        const auto res = load_spot_testnet_credentials_from_env();
        ASSERT_TRUE(res.credentials.has_value());
        EXPECT_EQ(res.credentials->api_key, "proc_key_override");
        EXPECT_EQ(res.credentials->api_secret, "dotenv_secret_valid");
        EXPECT_EQ(std::getenv(utils::ConfigLoader::kBinanceTestnetApiSecretEnv), nullptr);
    }

    // 2. Process env explicitly set to empty string takes precedence over .env valid key.
    env_api_key.set("");
    env_api_secret.unset();
    {
        const auto res = load_spot_testnet_credentials_from_env();
        EXPECT_FALSE(res.credentials.has_value());
        EXPECT_NE(res.credential_error.find(utils::ConfigLoader::kBinanceTestnetApiKeyEnv),
                  std::string::npos);
    }

    // 3. Process env placeholder secret takes precedence over .env valid secret.
    env_api_key.unset();
    env_api_secret.set("your_binance_testnet_api_secret_here");
    {
        const auto res = load_spot_testnet_credentials_from_env();
        EXPECT_FALSE(res.credentials.has_value());
        EXPECT_NE(res.credential_error.find(utils::ConfigLoader::kBinanceTestnetApiSecretEnv),
                  std::string::npos);
        EXPECT_NE(res.credential_error.find(utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv),
                  std::string::npos);
        EXPECT_EQ(std::getenv(utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv), nullptr);
    }

    // 4. Directory path for QUANTXCORE_ENV_FILE reports env_error cleanly.
    env_file.set(temp_dir.path().string());
    {
        const auto res = load_spot_testnet_credentials_from_env();
        EXPECT_FALSE(res.env_error.empty());
        EXPECT_FALSE(res.credentials.has_value());
    }
}

TEST(AppBootstrapM1Test, PropertyResolveCredentialsPrecedenceNonCredentialIdentityAndNoSecretLeak) {
    const std::array<std::optional<std::string>, 5> proc_key_domain = {{
        std::nullopt,
        std::string(""),
        std::string("   "),
        std::string("your_binance_testnet_api_key_here"),
        std::string("  proc_valid_key_111  "),
    }};
    const std::array<std::optional<std::string>, 5> dot_key_domain = {{
        std::nullopt,
        std::string(""),
        std::string("   "),
        std::string("your_binance_testnet_api_key_here"),
        std::string("  dotenv_valid_key_222  "),
    }};
    const std::array<std::optional<std::string>, 5> proc_secret_domain = {{
        std::nullopt,
        std::string(""),
        std::string(" \t "),
        std::string("your_binance_testnet_api_secret_here"),
        std::string("  proc_valid_secret_333  "),
    }};
    const std::array<std::optional<std::string>, 5> dot_secret_domain = {{
        std::nullopt,
        std::string(""),
        std::string(" \t "),
        std::string("your_binance_testnet_api_secret_here"),
        std::string("  dotenv_valid_secret_444  "),
    }};
    const std::array<std::optional<std::string>, 3> proc_legacy_domain = {{
        std::nullopt,
        std::string(""),
        std::string("  proc_legacy_secret_555  "),
    }};
    const std::array<std::optional<std::string>, 3> dot_legacy_domain = {{
        std::nullopt,
        std::string(""),
        std::string("  dotenv_legacy_secret_666  "),
    }};

    constexpr std::array<std::string_view, 6> kSecretTokens = {{
        "proc_valid_key_111",
        "dotenv_valid_key_222",
        "proc_valid_secret_333",
        "dotenv_valid_secret_444",
        "proc_legacy_secret_555",
        "dotenv_legacy_secret_666",
    }};

    for (const auto& proc_key : proc_key_domain) {
        for (const auto& proc_secret : proc_secret_domain) {
            for (const auto& dot_key : dot_key_domain) {
                for (const auto& dot_secret : dot_secret_domain) {
                    for (const auto& proc_legacy : proc_legacy_domain) {
                        for (const auto& dot_legacy : dot_legacy_domain) {
                            const auto proc_lookup =
                                [&](std::string_view k) -> std::optional<std::string> {
                                if (k == utils::ConfigLoader::kBinanceTestnetApiKeyEnv) {
                                    return proc_key;
                                }
                                if (k == utils::ConfigLoader::kBinanceTestnetApiSecretEnv) {
                                    return proc_secret;
                                }
                                if (k == utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv) {
                                    return proc_legacy;
                                }
                                return std::nullopt;
                            };

                            std::map<std::string, std::string> dotenv_clean;
                            if (dot_key.has_value()) {
                                dotenv_clean[utils::ConfigLoader::kBinanceTestnetApiKeyEnv] =
                                    *dot_key;
                            }
                            if (dot_secret.has_value()) {
                                dotenv_clean[utils::ConfigLoader::kBinanceTestnetApiSecretEnv] =
                                    *dot_secret;
                            }
                            if (dot_legacy.has_value()) {
                                dotenv_clean[utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv] =
                                    *dot_legacy;
                            }

                            std::map<std::string, std::string> dotenv_noisy = dotenv_clean;
                            dotenv_noisy[std::string(config::AppConfig::kMarketEnvVar)] = "futures";
                            dotenv_noisy[std::string(config::AppConfig::kEnvironmentEnvVar)] =
                                "production";
                            dotenv_noisy[std::string(config::AppConfig::kModeEnvVar)] = "live";
                            dotenv_noisy[std::string(config::AppConfig::kCapitalEnvVar)] = "999999";
                            dotenv_noisy[std::string(config::AppConfig::kDbPathEnvVar)] =
                                "/tmp/noise.db";
                            dotenv_noisy["RANDOM_UNRELATED_VAR"] = "noise_value";

                            const auto res_clean =
                                detail::resolve_spot_testnet_credentials(proc_lookup, dotenv_clean);
                            const auto res_noisy =
                                detail::resolve_spot_testnet_credentials(proc_lookup, dotenv_noisy);

                            // Property 1: Non-credential keys in .env are an identity transformation.
                            EXPECT_EQ(res_clean.credentials.has_value(),
                                      res_noisy.credentials.has_value());
                            if (res_clean.credentials.has_value()) {
                                EXPECT_EQ(res_clean.credentials->api_key,
                                          res_noisy.credentials->api_key);
                                EXPECT_EQ(res_clean.credentials->api_secret,
                                          res_noisy.credentials->api_secret);
                            }
                            EXPECT_EQ(res_clean.credential_error, res_noisy.credential_error);

                            // Property 2: Strict process-env dominance with distinct tokens.
                            const std::string expected_key = utils::ConfigLoader::trim(
                                proc_key.has_value() ? *proc_key : dot_key.value_or(""));
                            const std::string expected_secret = utils::ConfigLoader::trim(
                                proc_secret.has_value() ? *proc_secret : dot_secret.value_or(""));
                            const bool missing_key =
                                utils::ConfigLoader::is_placeholder_value(expected_key);
                            const bool missing_secret =
                                utils::ConfigLoader::is_placeholder_value(expected_secret);
                            const bool expected_ok = !missing_key && !missing_secret;

                            EXPECT_EQ(res_clean.credentials.has_value(), expected_ok);
                            if (expected_ok) {
                                EXPECT_EQ(res_clean.credentials->api_key, expected_key);
                                EXPECT_EQ(res_clean.credentials->api_secret, expected_secret);
                                EXPECT_TRUE(res_clean.credential_error.empty());

                                // Explicit process-env dominance assertions when both sources are valid.
                                if (proc_key.has_value() && dot_key.has_value()) {
                                    EXPECT_EQ(res_clean.credentials->api_key, "proc_valid_key_111");
                                    EXPECT_NE(res_clean.credentials->api_key,
                                              "dotenv_valid_key_222");
                                }
                                if (proc_secret.has_value() && dot_secret.has_value()) {
                                    EXPECT_EQ(res_clean.credentials->api_secret,
                                              "proc_valid_secret_333");
                                    EXPECT_NE(res_clean.credentials->api_secret,
                                              "dotenv_valid_secret_444");
                                }
                            } else {
                                EXPECT_FALSE(res_clean.credential_error.empty());

                                // Property 3: Legacy secret-key precedence & rename hint invariant.
                                const std::string effective_legacy = utils::ConfigLoader::trim(
                                    proc_legacy.has_value() ? *proc_legacy
                                                            : dot_legacy.value_or(""));
                                const bool expect_legacy_hint =
                                    missing_secret && !effective_legacy.empty();
                                const bool has_legacy_hint =
                                    res_clean.credential_error.find(
                                        utils::ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv) !=
                                    std::string::npos;
                                EXPECT_EQ(has_legacy_hint, expect_legacy_hint);

                                // Property 4: Secret non-leakage invariant across all tokens.
                                for (const std::string_view token : kSecretTokens) {
                                    EXPECT_EQ(res_clean.credential_error.find(token),
                                              std::string::npos);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

// ============================================================================
// M2 Regression Tests:
// Enforce ApplicationRuntime non-null component and OMS-consistency invariants.
// ============================================================================

struct RuntimeFixtureParts {
    config::AppConfig cfg{};
    execution::OmsStartupDecision oms_decision{};
    std::shared_ptr<persistence::DatabaseManager> db_manager;
    std::unique_ptr<data::BinanceStreamer> streamer;
    std::unique_ptr<alpha::AlphaEngine> alpha_engine;
    std::unique_ptr<risk::RiskEngine> risk_engine;
    std::shared_ptr<execution::BinanceOmsClient> oms;
    std::unique_ptr<execution::LiveEngine> engine;
};

RuntimeFixtureParts make_valid_paper_runtime_parts(const std::filesystem::path& db_file) {
    RuntimeFixtureParts parts;
    parts.cfg.trading_config = {config::MarketType::Spot, config::Environment::SpotTestnet};
    parts.cfg.mode = config::ExecutionMode::Paper;
    parts.cfg.db_path = db_file.string();

    parts.oms_decision = execution::evaluate_oms_startup(
        execution::LiveEngineMode::PAPER_TRADING, parts.cfg.trading_config, std::nullopt);

    parts.db_manager = std::make_shared<persistence::DatabaseManager>(db_file.string());
    EXPECT_TRUE(parts.db_manager->init());

    data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = parts.cfg.trading_config.market_type;
    streamer_cfg.environment = parts.cfg.trading_config.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", data::BinanceStreamKind::AggTrade}};
    parts.streamer = std::make_unique<data::BinanceStreamer>(std::move(streamer_cfg));
    parts.alpha_engine = std::make_unique<alpha::AlphaEngine>();

    risk::RiskLimits limits;
    limits.allocated_capital_usd = parts.cfg.allocated_capital_usd;
    limits.max_position_size_usd = parts.cfg.allocated_capital_usd;
    risk::AccountState state;
    state.balance = parts.cfg.allocated_capital_usd;
    parts.risk_engine = std::make_unique<risk::RiskEngine>(limits, state);

    parts.engine = std::make_unique<execution::LiveEngine>(
        *parts.streamer,
        *parts.alpha_engine,
        *parts.risk_engine,
        nullptr,
        execution::LiveEngineMode::PAPER_TRADING,
        parts.cfg.trading_config);
    return parts;
}

template <typename Fn>
void expect_invalid_argument_containing(Fn&& fn, std::string_view expected_substring) {
    try {
        fn();
        FAIL() << "Expected std::invalid_argument containing '" << expected_substring << "'";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string_view(e.what()).find(expected_substring), std::string_view::npos)
            << "Actual exception message: " << e.what();
    }
}

TEST(AppBootstrapM2Test, ApplicationRuntimeRejectsNullRequiredComponents) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "m2_null_check.db";

    // Null DatabaseManager (all other components, including LiveEngine, are non-null)
    {
        auto p = make_valid_paper_runtime_parts(db_file);
        expect_invalid_argument_containing(
            [&]() {
                ApplicationRuntime(p.cfg, p.oms_decision, nullptr, std::move(p.streamer),
                                   std::move(p.alpha_engine), std::move(p.risk_engine),
                                   std::move(p.oms), std::move(p.engine));
            },
            "DatabaseManager");
    }

    // Null BinanceStreamer (keep p.streamer alive on stack so non-null LiveEngine unwinds safely)
    {
        auto p = make_valid_paper_runtime_parts(db_file);
        expect_invalid_argument_containing(
            [&]() {
                ApplicationRuntime(p.cfg, p.oms_decision, std::move(p.db_manager), nullptr,
                                   std::move(p.alpha_engine), std::move(p.risk_engine),
                                   std::move(p.oms), std::move(p.engine));
            },
            "BinanceStreamer");
    }

    // Null AlphaEngine (keep p.alpha_engine alive on stack so non-null LiveEngine unwinds safely)
    {
        auto p = make_valid_paper_runtime_parts(db_file);
        expect_invalid_argument_containing(
            [&]() {
                ApplicationRuntime(p.cfg, p.oms_decision, std::move(p.db_manager),
                                   std::move(p.streamer), nullptr, std::move(p.risk_engine),
                                   std::move(p.oms), std::move(p.engine));
            },
            "AlphaEngine");
    }

    // Null RiskEngine (keep p.risk_engine alive on stack so non-null LiveEngine unwinds safely)
    {
        auto p = make_valid_paper_runtime_parts(db_file);
        expect_invalid_argument_containing(
            [&]() {
                ApplicationRuntime(p.cfg, p.oms_decision, std::move(p.db_manager),
                                   std::move(p.streamer), std::move(p.alpha_engine), nullptr,
                                   std::move(p.oms), std::move(p.engine));
            },
            "RiskEngine");
    }

    // Null LiveEngine (all other required components are non-null)
    {
        auto p = make_valid_paper_runtime_parts(db_file);
        expect_invalid_argument_containing(
            [&]() {
                ApplicationRuntime(p.cfg, p.oms_decision, std::move(p.db_manager),
                                   std::move(p.streamer), std::move(p.alpha_engine),
                                   std::move(p.risk_engine), std::move(p.oms), nullptr);
            },
            "LiveEngine");
    }
}

TEST(AppBootstrapM2Test, ApplicationRuntimeRejectsOmsDecisionMismatch) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "m2_oms_mismatch.db";

    // requires_oms == true, oms == nullptr
    {
        auto p = make_valid_paper_runtime_parts(db_file);
        p.oms_decision.requires_oms = true;
        EXPECT_THROW(
            ApplicationRuntime(p.cfg, p.oms_decision, std::move(p.db_manager),
                               std::move(p.streamer), std::move(p.alpha_engine),
                               std::move(p.risk_engine), nullptr, std::move(p.engine)),
            std::invalid_argument);
    }

    // requires_oms == false, oms != nullptr
    {
        auto p = make_valid_paper_runtime_parts(db_file);
        p.oms_decision.requires_oms = false;
        auto extra_oms = std::make_shared<execution::BinanceOmsClient>(
            "key_123", "secret_456", p.cfg.trading_config);
        EXPECT_THROW(
            ApplicationRuntime(p.cfg, p.oms_decision, std::move(p.db_manager),
                               std::move(p.streamer), std::move(p.alpha_engine),
                               std::move(p.risk_engine), std::move(extra_oms),
                               std::move(p.engine)),
            std::invalid_argument);
    }
}

// ============================================================================
// M3 Regression Tests:
// Delay SQLite initialization until all other runtime components succeed.
// ============================================================================

TEST(AppBootstrapM3Test, ComponentConstructionFailureNeverInitializesOrCreatesSqliteDb) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "m3_must_not_exist.db";

    config::AppConfig cfg;
    cfg.db_path = db_file.string();

    int before_db_init_calls = 0;
    auto result = detail::bootstrap_application_with_hooks(
        cfg,
        BootstrapOptions{},
        []() { throw std::runtime_error("simulated component construction failure"); },
        [&]() { ++before_db_init_calls; });

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error->code, BootstrapErrorCode::ComponentConstructionFailed);
    EXPECT_EQ(result.error->message, "simulated component construction failure");
    EXPECT_EQ(before_db_init_calls, 0);
    EXPECT_FALSE(std::filesystem::exists(db_file));
}

TEST(AppBootstrapM3Test, ComponentConstructionStrictlyPrecedesSqliteInitialization) {
    TempDir temp_dir;
    const auto db_file = temp_dir.path() / "m3_ordered.db";

    config::AppConfig cfg;
    cfg.db_path = db_file.string();

    std::vector<std::string> events;
    auto result = detail::bootstrap_application_with_hooks(
        cfg,
        BootstrapOptions{},
        [&]() {
            events.emplace_back("components_constructed");
            EXPECT_FALSE(std::filesystem::exists(db_file));
        },
        [&]() {
            events.emplace_back("before_db_init");
            EXPECT_FALSE(std::filesystem::exists(db_file));
        });

    ASSERT_TRUE(result.ok()) << (result.error ? result.error->message : "unknown error");
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0], "components_constructed");
    EXPECT_EQ(events[1], "before_db_init");
    EXPECT_TRUE(std::filesystem::exists(db_file));
}

TEST(AppBootstrapM3Test, LiveSpotTestnetDatabaseInitFailureCleansUpComponentsSafely) {
    TempDir temp_dir;

    config::AppConfig cfg;
    cfg.trading_config = {config::MarketType::Spot, config::Environment::SpotTestnet};
    cfg.mode = config::ExecutionMode::Live;
    cfg.allow_live_trading = true;
    cfg.db_path = temp_dir.path().string(); // Directory path forces DatabaseManager::init() failure.

    BootstrapOptions opts;
    opts.credential_loader = [](const std::optional<std::filesystem::path>&) {
        CredentialLoadResult cred;
        cred.credentials = utils::BinanceCredentials{"live_key_m3", "live_secret_m3"};
        return cred;
    };

    auto result = bootstrap_application(cfg, opts);
    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error->code, BootstrapErrorCode::DatabaseInitFailed);
}

} // namespace
} // namespace QuantXCore::app
