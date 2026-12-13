#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <stdlib.h>
#endif

#include "QuantXCore/config/AppConfig.hpp"
#include "QuantXCore/config/BinanceEndpoints.hpp"

namespace QuantXCore::config {
namespace {

// Helper range types for compile-time and runtime concept/safety tests
struct NonConstOnlyRange {
    std::vector<std::string> data;
    auto begin() { return data.begin(); }
    auto end() { return data.end(); }
};

struct ProxyArg {
    std::string owned;
    operator std::string_view() const noexcept { return owned; }
};

// Single-pass input_range whose iterator owns an internal scratch buffer that is
// overwritten on every increment (tests H1 materialization for non-forward input ranges).
class SinglePassStringRange {
public:
    class Iterator {
    public:
        using difference_type = std::ptrdiff_t;
        using value_type = std::string;

        Iterator() = default;
        Iterator(const std::vector<std::string>* src, std::size_t idx)
            : src_(src), idx_(idx) {
            load();
        }

        const std::string& operator*() const noexcept { return current_; }

        Iterator& operator++() {
            ++idx_;
            load();
            return *this;
        }

        void operator++(int) { ++(*this); }

        bool operator==(std::default_sentinel_t) const noexcept {
            return src_ == nullptr || idx_ >= src_->size();
        }

    private:
        void load() {
            if (src_ != nullptr && idx_ < src_->size()) {
                current_ = (*src_)[idx_];
            } else {
                current_.clear();
            }
        }

        const std::vector<std::string>* src_{nullptr};
        std::size_t idx_{0};
        std::string current_;
    };

    explicit SinglePassStringRange(std::vector<std::string> items) : items_(std::move(items)) {}

    [[nodiscard]] Iterator begin() const { return Iterator(&items_, 0); }
    [[nodiscard]] std::default_sentinel_t end() const noexcept { return {}; }

private:
    std::vector<std::string> items_;
};

// Single-pass input_range yielding `const char*` from an iterator-owned buffer (or nullptr).
class SinglePassCStringRange {
public:
    class Iterator {
    public:
        using difference_type = std::ptrdiff_t;
        using value_type = const char*;

        Iterator() = default;
        Iterator(const std::vector<std::optional<std::string>>* src, std::size_t idx)
            : src_(src), idx_(idx) {
            load();
        }

        const char* operator*() const noexcept {
            return has_value_ ? current_.c_str() : nullptr;
        }

        Iterator& operator++() {
            ++idx_;
            load();
            return *this;
        }

        void operator++(int) { ++(*this); }

        bool operator==(std::default_sentinel_t) const noexcept {
            return src_ == nullptr || idx_ >= src_->size();
        }

    private:
        void load() {
            if (src_ != nullptr && idx_ < src_->size() && (*src_)[idx_].has_value()) {
                current_ = *(*src_)[idx_];
                has_value_ = true;
            } else {
                current_.clear();
                has_value_ = false;
            }
        }

        const std::vector<std::optional<std::string>>* src_{nullptr};
        std::size_t idx_{0};
        std::string current_;
        bool has_value_{false};
    };

    explicit SinglePassCStringRange(std::vector<std::optional<std::string>> items)
        : items_(std::move(items)) {}

    [[nodiscard]] Iterator begin() const { return Iterator(&items_, 0); }
    [[nodiscard]] std::default_sentinel_t end() const noexcept { return {}; }

private:
    std::vector<std::optional<std::string>> items_;
};

// Compile-time EnvLookup concept checks (H3)
static_assert(EnvLookup<EmptyEnvLookup>);
static_assert(EnvLookup<ProcessEnvLookup>);
static_assert(EnvLookup<EnvLookupCallback>);
static_assert(EnvLookup<std::function<std::optional<std::string_view>(std::string_view)>>);
static_assert(EnvLookup<std::optional<std::string> (*)(std::string_view)>);
static_assert(EnvLookup<std::optional<std::string_view> (*)(std::string_view)>);

struct StringReturningLookup {
    std::string operator()(std::string_view) const { return {}; }
};
struct StringViewReturningLookup {
    std::string_view operator()(std::string_view) const { return {}; }
};
struct CStringReturningLookup {
    const char* operator()(std::string_view) const { return nullptr; }
};
struct OptionalCStringLookup {
    std::optional<const char*> operator()(std::string_view) const { return std::nullopt; }
};
struct NulloptOnlyLookup {
    std::nullopt_t operator()(std::string_view) const { return std::nullopt; }
};
struct NonConstLookup {
    std::optional<std::string> operator()(std::string_view) { return std::nullopt; }
};

static_assert(!EnvLookup<StringReturningLookup>);
static_assert(!EnvLookup<StringViewReturningLookup>);
static_assert(!EnvLookup<CStringReturningLookup>);
static_assert(!EnvLookup<OptionalCStringLookup>);
static_assert(!EnvLookup<NulloptOnlyLookup>);
static_assert(!EnvLookup<NonConstLookup>);
static_assert(!EnvLookup<int>);

// Compile-time StringArgRange concept checks (M1)
static_assert(StringArgRange<std::vector<std::string>>);
static_assert(StringArgRange<std::vector<std::string_view>>);
static_assert(StringArgRange<std::vector<const char*>>);
static_assert(StringArgRange<std::vector<char*>>);
static_assert(StringArgRange<std::span<const std::string_view>>);
static_assert(StringArgRange<std::span<std::string_view>>);
static_assert(StringArgRange<std::span<const std::string>>);
static_assert(StringArgRange<std::array<std::string_view, 2>>);
static_assert(StringArgRange<std::list<std::string>>);
static_assert(StringArgRange<SinglePassStringRange>);
static_assert(StringArgRange<SinglePassCStringRange>);
static_assert(!std::ranges::forward_range<const SinglePassStringRange>);
static_assert(!std::ranges::forward_range<const SinglePassCStringRange>);
static_assert(!StringArgRange<NonConstOnlyRange>);
static_assert(!StringArgRange<NonConstOnlyRange&>);
static_assert(!StringArgRange<const char (&)[5]>);
static_assert(!StringArgRange<std::string>);
static_assert(!StringArgRange<decltype(std::declval<std::vector<std::string>&>() |
                                       std::views::filter([](const std::string&) { return true; }))>);

// Compile-time value helper checks
static_assert(is_known_execution_mode(ExecutionMode::Paper));
static_assert(is_known_execution_mode(ExecutionMode::Live));
static_assert(!is_known_execution_mode(static_cast<ExecutionMode>(-1)));
static_assert(!is_known_execution_mode(static_cast<ExecutionMode>(99)));

static_assert(try_default_environment_for(MarketType::Spot) == Environment::SpotTestnet);
static_assert(try_default_environment_for(MarketType::UsdMFutures) == Environment::FuturesTestnet);
static_assert(!try_default_environment_for(static_cast<MarketType>(99)).has_value());

static_assert(parse_market_type("spot") == MarketType::Spot);
static_assert(parse_market_type("SPOT") == MarketType::Spot);
static_assert(parse_market_type("futures") == MarketType::UsdMFutures);
static_assert(parse_market_type("usdm-futures") == MarketType::UsdMFutures);
static_assert(parse_market_type("usdm_futures") == MarketType::UsdMFutures);
static_assert(parse_market_type("usdmfutures") == MarketType::UsdMFutures);
static_assert(!parse_market_type("coinm").has_value());

static_assert(parse_environment("spot-testnet") == Environment::SpotTestnet);
static_assert(parse_environment("SPOT_TESTNET") == Environment::SpotTestnet);
static_assert(parse_environment("futures-testnet") == Environment::FuturesTestnet);
static_assert(parse_environment("production") == Environment::Production);
static_assert(!parse_environment("testnet").has_value());

static_assert(parse_execution_mode("paper") == ExecutionMode::Paper);
static_assert(parse_execution_mode("PAPER_TRADING") == ExecutionMode::Paper);
static_assert(parse_execution_mode("live") == ExecutionMode::Live);
static_assert(parse_execution_mode("LIVE-TRADING") == ExecutionMode::Live);
static_assert(!parse_execution_mode("backtest").has_value());

static_assert(to_string_view(MarketType::Spot) == "spot");
static_assert(to_string_view(MarketType::UsdMFutures) == "usdm-futures");
static_assert(to_string_view(static_cast<MarketType>(99)) == "unknown");
static_assert(to_string_view(Environment::SpotTestnet) == "spot-testnet");
static_assert(to_string_view(Environment::FuturesTestnet) == "futures-testnet");
static_assert(to_string_view(Environment::Production) == "production");
static_assert(to_string_view(static_cast<Environment>(99)) == "unknown");
static_assert(to_string_view(ExecutionMode::Paper) == "paper");
static_assert(to_string_view(ExecutionMode::Live) == "live");
static_assert(to_string_view(static_cast<ExecutionMode>(99)) == "unknown");
static_assert(to_string_view(ConfigValueSource::Default) == "default");
static_assert(to_string_view(ConfigValueSource::Environment) == "environment");
static_assert(to_string_view(ConfigValueSource::Cli) == "cli");
static_assert(to_string_view(static_cast<ConfigValueSource>(99)) == "unknown");
static_assert(to_string_view(AppConfigErrorCode::InvalidArgumentVector) == "InvalidArgumentVector");
static_assert(to_string_view(AppConfigErrorCode::UnknownArgument) == "UnknownArgument");
static_assert(to_string_view(AppConfigErrorCode::MissingArgumentValue) == "MissingArgumentValue");
static_assert(to_string_view(AppConfigErrorCode::UnexpectedArgumentValue) ==
              "UnexpectedArgumentValue");
static_assert(to_string_view(AppConfigErrorCode::InvalidMarket) == "InvalidMarket");
static_assert(to_string_view(AppConfigErrorCode::InvalidEnvironment) == "InvalidEnvironment");
static_assert(to_string_view(AppConfigErrorCode::InvalidMode) == "InvalidMode");
static_assert(to_string_view(AppConfigErrorCode::InvalidCapital) == "InvalidCapital");
static_assert(to_string_view(AppConfigErrorCode::InvalidDbPath) == "InvalidDbPath");
static_assert(to_string_view(AppConfigErrorCode::IncompatibleMarketEnvironment) ==
              "IncompatibleMarketEnvironment");
static_assert(to_string_view(AppConfigErrorCode::LiveTradingNotAllowed) == "LiveTradingNotAllowed");
static_assert(to_string_view(static_cast<AppConfigErrorCode>(999)) == "Unknown");

using EnvMap = std::map<std::string, std::string, std::less<>>;

auto make_env_lookup(const EnvMap& env_map) {
    return [&env_map](std::string_view key) -> std::optional<std::string> {
        const auto it = env_map.find(key);
        if (it == env_map.end()) {
            return std::nullopt;
        }
        return it->second;
    };
}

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

void assert_result_invariants(const AppConfigParseResult& result) {
    const int active_states =
        static_cast<int>(result.ok()) +
        static_cast<int>(result.help_requested()) +
        static_cast<int>(result.has_error());
    ASSERT_EQ(active_states, 1);

    if (result.ok()) {
        ASSERT_TRUE(result.config.has_value());
        EXPECT_FALSE(result.error.has_value());
        const auto& cfg = *result.config;
        EXPECT_TRUE(cfg.trading_config.is_valid());
        EXPECT_TRUE(try_resolve_binance_endpoints(cfg.trading_config).has_value());
        EXPECT_TRUE(is_known_execution_mode(cfg.mode));
        EXPECT_TRUE(std::isfinite(cfg.allocated_capital_usd));
        EXPECT_GT(cfg.allocated_capital_usd, 0.0);
        EXPECT_FALSE(cfg.db_path.empty());
        if (cfg.mode == ExecutionMode::Live) {
            EXPECT_TRUE(cfg.allow_live_trading);
            EXPECT_EQ(result.sources.allow_live_trading, ConfigValueSource::Cli);
        }
        EXPECT_NE(result.sources.allow_live_trading, ConfigValueSource::Environment);
        if (result.sources.environment == ConfigValueSource::Default) {
            EXPECT_EQ(cfg.trading_config.environment,
                      default_environment_for(cfg.trading_config.market_type));
        }
    } else if (result.help_requested()) {
        EXPECT_FALSE(result.config.has_value());
        EXPECT_FALSE(result.error.has_value());
    } else {
        ASSERT_TRUE(result.error.has_value());
        EXPECT_FALSE(result.config.has_value());
        EXPECT_FALSE(result.error->message.empty());
    }
}

std::string format_double_exact(double value) {
    std::array<char, 64> buf{};
    const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    EXPECT_EQ(ec, std::errc{});
    return std::string(buf.data(), ptr);
}

// ============================================================================
// Core Unit Tests
// ============================================================================

TEST(AppConfigTest, EmptyInputsProduceSafeDefaults) {
    const auto result = parse_app_config({});
    assert_result_invariants(result);
    ASSERT_TRUE(result.ok());

    const AppConfig expected{
        TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        ExecutionMode::Paper,
        AppConfig::kDefaultAllocatedCapitalUsd,
        std::string(AppConfig::kDefaultDbPath),
        false,
    };
    EXPECT_EQ(*result.config, expected);
    EXPECT_EQ(result.sources, (AppConfigSources{
                                  ConfigValueSource::Default,
                                  ConfigValueSource::Default,
                                  ConfigValueSource::Default,
                                  ConfigValueSource::Default,
                                  ConfigValueSource::Default,
                                  ConfigValueSource::Default,
                              }));
}

TEST(AppConfigTest, DefaultEnvironmentMatchesSelectedMarketTestnet) {
    {
        const auto spot_cli = parse_app_config({"--market", "spot"});
        assert_result_invariants(spot_cli);
        ASSERT_TRUE(spot_cli.ok());
        EXPECT_EQ(spot_cli.config->trading_config,
                  (TradingConfig{MarketType::Spot, Environment::SpotTestnet}));
        EXPECT_EQ(spot_cli.sources.market, ConfigValueSource::Cli);
        EXPECT_EQ(spot_cli.sources.environment, ConfigValueSource::Default);
    }
    {
        const auto futures_cli = parse_app_config({"--market", "futures"});
        assert_result_invariants(futures_cli);
        ASSERT_TRUE(futures_cli.ok());
        EXPECT_EQ(futures_cli.config->trading_config,
                  (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
        EXPECT_EQ(futures_cli.sources.market, ConfigValueSource::Cli);
        EXPECT_EQ(futures_cli.sources.environment, ConfigValueSource::Default);
    }
    {
        const EnvMap env = {{"QUANTXCORE_MARKET", "usdm-futures"}};
        const auto futures_env = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(futures_env);
        ASSERT_TRUE(futures_env.ok());
        EXPECT_EQ(futures_env.config->trading_config,
                  (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
        EXPECT_EQ(futures_env.sources.market, ConfigValueSource::Environment);
        EXPECT_EQ(futures_env.sources.environment, ConfigValueSource::Default);
    }
}

TEST(AppConfigTest, DefaultEnvironmentHelperThrowsOnInvalidEnum) {
    EXPECT_EQ(default_environment_for(MarketType::Spot), Environment::SpotTestnet);
    EXPECT_EQ(default_environment_for(MarketType::UsdMFutures), Environment::FuturesTestnet);
    EXPECT_THROW(static_cast<void>(default_environment_for(static_cast<MarketType>(99))),
                 std::invalid_argument);
}

TEST(AppConfigTest, ParsesAllCliArgumentsSeparateAndInlineForms) {
    const auto separate = parse_app_config({
        "--market", "futures",
        "--env", "production",
        "--mode", "live",
        "--capital", "2500.75",
        "--db-path", "/tmp/quantx core/live.db",
        "--allow-live-trading",
    });
    assert_result_invariants(separate);
    ASSERT_TRUE(separate.ok());
    EXPECT_EQ(separate.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::Production}));
    EXPECT_EQ(separate.config->mode, ExecutionMode::Live);
    EXPECT_DOUBLE_EQ(separate.config->allocated_capital_usd, 2500.75);
    EXPECT_EQ(separate.config->db_path, "/tmp/quantx core/live.db");
    EXPECT_TRUE(separate.config->allow_live_trading);
    EXPECT_EQ(separate.sources, (AppConfigSources{
                                    ConfigValueSource::Cli,
                                    ConfigValueSource::Cli,
                                    ConfigValueSource::Cli,
                                    ConfigValueSource::Cli,
                                    ConfigValueSource::Cli,
                                    ConfigValueSource::Cli,
                                }));

    const auto inline_eq = parse_app_config({
        "--market=USDM_FUTURES",
        "--env=PRODUCTION",
        "--mode=LIVE_TRADING",
        "--capital=2500.75",
        "--db-path=/tmp/quantx core/live.db",
        "--allow-live-trading",
    });
    assert_result_invariants(inline_eq);
    EXPECT_EQ(inline_eq, separate);
}

TEST(AppConfigTest, ParsesAllProcessEnvironmentVariables) {
    const EnvMap env = {
        {"QUANTXCORE_MARKET", "  futures  "},
        {"QUANTXCORE_ENVIRONMENT", "futures-testnet"},
        {"QUANTXCORE_MODE", "paper"},
        {"QUANTXCORE_CAPITAL", "\t4250.5\t"},
        {"QUANTXCORE_DB_PATH", " :memory: "},
    };

    const auto result = parse_app_config({}, make_env_lookup(env));
    assert_result_invariants(result);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
    EXPECT_EQ(result.config->mode, ExecutionMode::Paper);
    EXPECT_DOUBLE_EQ(result.config->allocated_capital_usd, 4250.5);
    EXPECT_EQ(result.config->db_path, ":memory:");
    EXPECT_FALSE(result.config->allow_live_trading);
    EXPECT_EQ(result.sources, (AppConfigSources{
                                  ConfigValueSource::Environment,
                                  ConfigValueSource::Environment,
                                  ConfigValueSource::Environment,
                                  ConfigValueSource::Environment,
                                  ConfigValueSource::Environment,
                                  ConfigValueSource::Default,
                              }));
}

TEST(AppConfigTest, EnforcesCliOverEnvironmentOverDefaultsPrecedence) {
    const EnvMap env = {
        {"QUANTXCORE_MARKET", "futures"},
        {"QUANTXCORE_ENVIRONMENT", "futures-testnet"},
        {"QUANTXCORE_MODE", "live"},
        {"QUANTXCORE_CAPITAL", "not_a_number"},
        {"QUANTXCORE_DB_PATH", "/env/db.sqlite"},
    };

    const auto result = parse_app_config(
        {
            "--market", "spot",
            "--env", "spot-testnet",
            "--mode", "paper",
            "--capital", "750.25",
        },
        make_env_lookup(env));
    assert_result_invariants(result);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.config->trading_config,
              (TradingConfig{MarketType::Spot, Environment::SpotTestnet}));
    EXPECT_EQ(result.config->mode, ExecutionMode::Paper);
    EXPECT_DOUBLE_EQ(result.config->allocated_capital_usd, 750.25);
    EXPECT_EQ(result.config->db_path, "/env/db.sqlite");
    EXPECT_EQ(result.sources.market, ConfigValueSource::Cli);
    EXPECT_EQ(result.sources.environment, ConfigValueSource::Cli);
    EXPECT_EQ(result.sources.mode, ConfigValueSource::Cli);
    EXPECT_EQ(result.sources.capital, ConfigValueSource::Cli);
    EXPECT_EQ(result.sources.db_path, ConfigValueSource::Environment);
    EXPECT_EQ(result.sources.allow_live_trading, ConfigValueSource::Default);
}

TEST(AppConfigTest, NonOverriddenInvalidEnvVarStillFails) {
    const EnvMap env = {
        {"QUANTXCORE_CAPITAL", "invalid_capital"},
    };
    const auto result = parse_app_config({"--market", "futures"}, make_env_lookup(env));
    assert_result_invariants(result);
    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error->code, AppConfigErrorCode::InvalidCapital);
    EXPECT_EQ(result.error->source, ConfigValueSource::Environment);
    EXPECT_EQ(result.error->field, AppConfig::kCapitalEnvVar);
}

TEST(AppConfigTest, LiveModeRequiresExplicitCliOnlyAllowLiveTradingFlag) {
    {
        const auto result = parse_app_config({"--mode", "live"});
        assert_result_invariants(result);
        ASSERT_TRUE(result.has_error());
        EXPECT_EQ(result.error->code, AppConfigErrorCode::LiveTradingNotAllowed);
        EXPECT_EQ(result.error->source, ConfigValueSource::Cli);
        EXPECT_EQ(result.error->field, "--mode");
    }

    {
        const EnvMap env = {
            {"QUANTXCORE_MODE", "live"},
            {"QUANTXCORE_ALLOW_LIVE_TRADING", "1"},
            {"ALLOW_LIVE_TRADING", "true"},
        };
        const auto result = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(result);
        ASSERT_TRUE(result.has_error());
        EXPECT_EQ(result.error->code, AppConfigErrorCode::LiveTradingNotAllowed);
        EXPECT_EQ(result.error->source, ConfigValueSource::Environment);
        EXPECT_EQ(result.error->field, AppConfig::kModeEnvVar);
    }

    {
        const EnvMap env = {{"QUANTXCORE_MODE", "live"}};
        const auto result = parse_app_config({"--allow-live-trading"}, make_env_lookup(env));
        assert_result_invariants(result);
        ASSERT_TRUE(result.ok());
        EXPECT_EQ(result.config->mode, ExecutionMode::Live);
        EXPECT_TRUE(result.config->allow_live_trading);
        EXPECT_EQ(result.sources.mode, ConfigValueSource::Environment);
        EXPECT_EQ(result.sources.allow_live_trading, ConfigValueSource::Cli);
    }

    {
        const auto result = parse_app_config({"--allow-live-trading"});
        assert_result_invariants(result);
        ASSERT_TRUE(result.ok());
        EXPECT_EQ(result.config->mode, ExecutionMode::Paper);
        EXPECT_TRUE(result.config->allow_live_trading);
        EXPECT_EQ(result.sources.mode, ConfigValueSource::Default);
        EXPECT_EQ(result.sources.allow_live_trading, ConfigValueSource::Cli);
    }
}

TEST(AppConfigTest, HelpBehaviorIsConsistentAcrossValidAndInvalidCliInputs) {
    int env_calls = 0;
    auto counting_env = [&env_calls](std::string_view) -> std::optional<std::string> {
        ++env_calls;
        return "definitely_invalid";
    };

    // Valid `--help` invocations return HelpRequested and never query env_lookup.
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--help"},
             {"--market", "spot", "--help"},
             {"--help", "--market", "spot"},
             {"--mode", "live", "--help"},
             {"--market", "spot", "--env", "futures-testnet", "--help"},
             {"--help", "--help"},
         }) {
        env_calls = 0;
        const auto res = parse_app_config(args, counting_env);
        assert_result_invariants(res);
        EXPECT_TRUE(res.help_requested());
        EXPECT_EQ(env_calls, 0);
    }

    // Invalid CLI values combined with `--help` are consistently rejected (not masked).
    {
        const auto bad_market_before = parse_app_config({"--market", "bogus", "--help"}, counting_env);
        const auto bad_market_after = parse_app_config({"--help", "--market", "bogus"}, counting_env);
        assert_result_invariants(bad_market_before);
        assert_result_invariants(bad_market_after);
        ASSERT_TRUE(bad_market_before.has_error());
        EXPECT_EQ(bad_market_before.error->code, AppConfigErrorCode::InvalidMarket);
        EXPECT_EQ(bad_market_before, bad_market_after);
        EXPECT_EQ(env_calls, 0);
    }

    // Empty inline `--opt=` and empty separate `--opt ""` behave identically alongside `--help`.
    {
        const auto empty_inline = parse_app_config({"--market=", "--help"}, counting_env);
        const auto empty_separate = parse_app_config({"--market", "", "--help"}, counting_env);
        assert_result_invariants(empty_inline);
        assert_result_invariants(empty_separate);
        ASSERT_TRUE(empty_inline.has_error());
        EXPECT_EQ(empty_inline.error->code, AppConfigErrorCode::InvalidMarket);
        EXPECT_EQ(empty_inline, empty_separate);
    }
    {
        const auto empty_cap_inline = parse_app_config({"--help", "--capital="}, counting_env);
        const auto empty_cap_sep = parse_app_config({"--help", "--capital", ""}, counting_env);
        assert_result_invariants(empty_cap_inline);
        ASSERT_TRUE(empty_cap_inline.has_error());
        EXPECT_EQ(empty_cap_inline.error->code, AppConfigErrorCode::InvalidCapital);
        EXPECT_EQ(empty_cap_inline, empty_cap_sep);
    }

    // Usage formatting checks (default + empty fallback + custom program name).
    const auto usage = format_app_config_usage("quantxcore");
    EXPECT_NE(usage.find("Usage: quantxcore [OPTIONS]"), std::string::npos);
    EXPECT_NE(usage.find("--market"), std::string::npos);
    EXPECT_NE(usage.find("--env"), std::string::npos);
    EXPECT_NE(usage.find("--mode"), std::string::npos);
    EXPECT_NE(usage.find("--capital"), std::string::npos);
    EXPECT_NE(usage.find("--db-path"), std::string::npos);
    EXPECT_NE(usage.find("--allow-live-trading"), std::string::npos);
    EXPECT_NE(usage.find("--help"), std::string::npos);
    EXPECT_NE(usage.find("QUANTXCORE_MARKET"), std::string::npos);
    EXPECT_NE(usage.find("QUANTXCORE_ENVIRONMENT"), std::string::npos);
    EXPECT_NE(usage.find("QUANTXCORE_MODE"), std::string::npos);
    EXPECT_NE(usage.find("QUANTXCORE_CAPITAL"), std::string::npos);
    EXPECT_NE(usage.find("QUANTXCORE_DB_PATH"), std::string::npos);

    EXPECT_EQ(format_app_config_usage(""), usage);
    EXPECT_NE(format_app_config_usage("custom-bot").find("Usage: custom-bot [OPTIONS]"),
              std::string::npos);
}

TEST(AppConfigTest, EmptyInlineAndSeparateValuesProduceConsistentInvalidFieldErrors) {
    struct FlagExpectation {
        std::string_view flag;
        AppConfigErrorCode expected_code;
    };
    const std::array<FlagExpectation, 5> cases = {{
        {"--market", AppConfigErrorCode::InvalidMarket},
        {"--env", AppConfigErrorCode::InvalidEnvironment},
        {"--mode", AppConfigErrorCode::InvalidMode},
        {"--capital", AppConfigErrorCode::InvalidCapital},
        {"--db-path", AppConfigErrorCode::InvalidDbPath},
    }};

    for (const auto& c : cases) {
        const std::string eq_empty = std::string(c.flag) + "=";
        const std::string eq_spaces = std::string(c.flag) + "=   ";

        const auto res_eq_empty = parse_app_config(std::vector<std::string>{eq_empty});
        const auto res_sep_empty = parse_app_config({c.flag, ""});
        const auto res_eq_spaces = parse_app_config(std::vector<std::string>{eq_spaces});
        const auto res_sep_spaces = parse_app_config({c.flag, "   "});

        assert_result_invariants(res_eq_empty);
        assert_result_invariants(res_sep_empty);
        assert_result_invariants(res_eq_spaces);
        assert_result_invariants(res_sep_spaces);

        ASSERT_TRUE(res_eq_empty.has_error()) << c.flag;
        EXPECT_EQ(res_eq_empty.error->code, c.expected_code) << c.flag;
        EXPECT_EQ(res_eq_empty.error->source, ConfigValueSource::Cli) << c.flag;
        EXPECT_EQ(res_eq_empty.error->field, c.flag) << c.flag;
        EXPECT_EQ(res_eq_empty, res_sep_empty) << c.flag;
        EXPECT_EQ(res_eq_empty, res_eq_spaces) << c.flag;
        EXPECT_EQ(res_eq_empty, res_sep_spaces) << c.flag;
    }
}

TEST(AppConfigTest, RejectsUnknownArgumentsAndUnexpectedFlagValues) {
    const std::array<std::string_view, 8> unknown_tokens = {
        "--unknown",
        "--foo=bar",
        "-h",
        "-m",
        "positional",
        "--",
        "",
        "--markets",
    };
    for (const auto token : unknown_tokens) {
        const auto result = parse_app_config({token});
        assert_result_invariants(result);
        ASSERT_TRUE(result.has_error()) << "token='" << token << "'";
        EXPECT_EQ(result.error->code, AppConfigErrorCode::UnknownArgument) << "token='" << token << "'";
        EXPECT_EQ(result.error->source, ConfigValueSource::Cli);
    }

    {
        const auto before = parse_app_config({"--unknown", "--help"});
        const auto after = parse_app_config({"--help", "--unknown"});
        ASSERT_TRUE(before.has_error());
        ASSERT_TRUE(after.has_error());
        EXPECT_EQ(before.error->code, AppConfigErrorCode::UnknownArgument);
        EXPECT_EQ(after.error->code, AppConfigErrorCode::UnknownArgument);
    }

    for (const auto flag : std::array<std::string_view, 4>{
             "--allow-live-trading=true",
             "--allow-live-trading=",
             "--help=1",
             "--help=",
         }) {
        const auto result = parse_app_config({flag});
        assert_result_invariants(result);
        ASSERT_TRUE(result.has_error()) << flag;
        EXPECT_EQ(result.error->code, AppConfigErrorCode::UnexpectedArgumentValue) << flag;
        EXPECT_EQ(result.error->source, ConfigValueSource::Cli);
    }
}

TEST(AppConfigTest, RejectsMissingArgumentValues) {
    const std::array<std::string_view, 5> value_flags = {
        "--market",
        "--env",
        "--mode",
        "--capital",
        "--db-path",
    };

    for (const auto flag : value_flags) {
        const auto trailing = parse_app_config({flag});
        assert_result_invariants(trailing);
        ASSERT_TRUE(trailing.has_error()) << flag;
        EXPECT_EQ(trailing.error->code, AppConfigErrorCode::MissingArgumentValue) << flag;
        EXPECT_EQ(trailing.error->field, flag);

        const auto followed_by_help = parse_app_config({flag, "--help"});
        assert_result_invariants(followed_by_help);
        ASSERT_TRUE(followed_by_help.has_error()) << flag;
        EXPECT_EQ(followed_by_help.error->code, AppConfigErrorCode::MissingArgumentValue) << flag;
        EXPECT_EQ(followed_by_help.error->field, flag);

        const auto followed_by_opt = parse_app_config({flag, "--mode=paper"});
        assert_result_invariants(followed_by_opt);
        ASSERT_TRUE(followed_by_opt.has_error()) << flag;
        EXPECT_EQ(followed_by_opt.error->code, AppConfigErrorCode::MissingArgumentValue) << flag;
        EXPECT_EQ(followed_by_opt.error->field, flag);
    }
}

TEST(AppConfigTest, RejectsInvalidEnumValuesFromCliAndEnvironment) {
    const std::array<std::string_view, 6> bad_markets = {
        "", "   ", "coinm", "spot2", "spot\n", "spot\r"};
    for (const auto val : bad_markets) {
        const auto cli_res = parse_app_config({"--market", val});
        assert_result_invariants(cli_res);
        ASSERT_TRUE(cli_res.has_error());
        EXPECT_EQ(cli_res.error->code, AppConfigErrorCode::InvalidMarket);
        EXPECT_EQ(cli_res.error->source, ConfigValueSource::Cli);

        const EnvMap env = {{"QUANTXCORE_MARKET", std::string(val)}};
        const auto env_res = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(env_res);
        ASSERT_TRUE(env_res.has_error());
        EXPECT_EQ(env_res.error->code, AppConfigErrorCode::InvalidMarket);
        EXPECT_EQ(env_res.error->source, ConfigValueSource::Environment);
    }

    const std::array<std::string_view, 6> bad_envs = {
        "", "  ", "testnet", "prod", "staging", "production\n"};
    for (const auto val : bad_envs) {
        const auto cli_res = parse_app_config({"--env", val});
        assert_result_invariants(cli_res);
        ASSERT_TRUE(cli_res.has_error());
        EXPECT_EQ(cli_res.error->code, AppConfigErrorCode::InvalidEnvironment);
        EXPECT_EQ(cli_res.error->source, ConfigValueSource::Cli);

        const EnvMap env = {{"QUANTXCORE_ENVIRONMENT", std::string(val)}};
        const auto env_res = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(env_res);
        ASSERT_TRUE(env_res.has_error());
        EXPECT_EQ(env_res.error->code, AppConfigErrorCode::InvalidEnvironment);
        EXPECT_EQ(env_res.error->source, ConfigValueSource::Environment);
    }

    const std::array<std::string_view, 6> bad_modes = {
        "", "  ", "backtest", "sim", "live2", "paper\n"};
    for (const auto val : bad_modes) {
        const auto cli_res = parse_app_config({"--mode", val});
        assert_result_invariants(cli_res);
        ASSERT_TRUE(cli_res.has_error());
        EXPECT_EQ(cli_res.error->code, AppConfigErrorCode::InvalidMode);
        EXPECT_EQ(cli_res.error->source, ConfigValueSource::Cli);

        const EnvMap env = {{"QUANTXCORE_MODE", std::string(val)}};
        const auto env_res = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(env_res);
        ASSERT_TRUE(env_res.has_error());
        EXPECT_EQ(env_res.error->code, AppConfigErrorCode::InvalidMode);
        EXPECT_EQ(env_res.error->source, ConfigValueSource::Environment);
    }
}

TEST(AppConfigTest, CapitalBoundariesValidAndInvalid) {
    // Valid boundary formats
    const std::array<std::pair<std::string_view, double>, 7> good_capitals = {{
        {".5", 0.5},
        {"5.", 5.0},
        {"1e-300", 1e-300},
        {"1e300", 1e300},
        {" 250.25 ", 250.25},
        {"\t1e4\t", 10000.0},
        {"0.000001", 1e-6},
    }};
    for (const auto& [raw, expected] : good_capitals) {
        const auto parsed = parse_positive_capital_usd(raw);
        ASSERT_TRUE(parsed.has_value()) << "raw='" << raw << "'";
        EXPECT_DOUBLE_EQ(*parsed, expected);
    }

    // Invalid formats (both CLI and env)
    const std::array<std::string_view, 28> bad_capitals = {
        "",
        "   ",
        "0",
        "0.0",
        "-0",
        "-0.0",
        "-1",
        "-100.5",
        "+100",
        "nan",
        "NaN",
        "NaN(123)",
        "-nan",
        "inf",
        "+inf",
        "-inf",
        "infinity",
        "1e400",
        "1e-400",
        "0x1p10",
        "1000usd",
        "1,000",
        "10 00",
        ".",
        "1e",
        "1e+",
        "e5",
        "100.5\n",
    };

    for (const auto val : bad_capitals) {
        const auto cli_res = parse_app_config({"--capital", val});
        assert_result_invariants(cli_res);
        ASSERT_TRUE(cli_res.has_error()) << "capital='" << val << "'";
        EXPECT_EQ(cli_res.error->code, AppConfigErrorCode::InvalidCapital)
            << "capital='" << val << "'";
        EXPECT_EQ(cli_res.error->source, ConfigValueSource::Cli);

        const EnvMap env = {{"QUANTXCORE_CAPITAL", std::string(val)}};
        const auto env_res = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(env_res);
        ASSERT_TRUE(env_res.has_error()) << "env capital='" << val << "'";
        EXPECT_EQ(env_res.error->code, AppConfigErrorCode::InvalidCapital)
            << "env capital='" << val << "'";
        EXPECT_EQ(env_res.error->source, ConfigValueSource::Environment);
    }
}

TEST(AppConfigTest, DbPathEdgeCasesValidAndInvalid) {
    // Non-flag paths starting with "--" and inline "--db-path=--market" are accepted.
    {
        const auto sep = parse_app_config({"--db-path", "--custom-name.db"});
        const auto eq = parse_app_config({"--db-path=--custom-name.db"});
        assert_result_invariants(sep);
        ASSERT_TRUE(sep.ok());
        EXPECT_EQ(sep.config->db_path, "--custom-name.db");
        EXPECT_EQ(sep, eq);
    }
    {
        const auto inline_flag_like = parse_app_config({"--db-path=--market"});
        assert_result_invariants(inline_flag_like);
        ASSERT_TRUE(inline_flag_like.ok());
        EXPECT_EQ(inline_flag_like.config->db_path, "--market");
    }

    const std::vector<std::string> bad_paths = {
        "",
        "   ",
        "\t\n",
        "valid.db\n",
        "bad\npath.db",
        "bad\rpath.db",
        "bad\tpath.db",
        std::string("bad\0path.db", 11),
        "bad\x7fpath.db",
    };

    for (const auto& val : bad_paths) {
        const std::vector<std::string> args = {"--db-path", val};
        const auto cli_res = parse_app_config(args);
        assert_result_invariants(cli_res);
        ASSERT_TRUE(cli_res.has_error());
        EXPECT_EQ(cli_res.error->code, AppConfigErrorCode::InvalidDbPath);
        EXPECT_EQ(cli_res.error->source, ConfigValueSource::Cli);

        const EnvMap env = {{"QUANTXCORE_DB_PATH", val}};
        const auto env_res = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(env_res);
        ASSERT_TRUE(env_res.has_error());
        EXPECT_EQ(env_res.error->code, AppConfigErrorCode::InvalidDbPath);
        EXPECT_EQ(env_res.error->source, ConfigValueSource::Environment);
    }
}

TEST(AppConfigTest, RejectsIncompatibleMarketAndEnvironmentPairs) {
    {
        const auto res = parse_app_config({"--market", "spot", "--env", "futures-testnet"});
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::IncompatibleMarketEnvironment);
        EXPECT_EQ(res.error->source, ConfigValueSource::Cli);
    }

    {
        const auto res = parse_app_config({"--market", "futures", "--env", "spot-testnet"});
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::IncompatibleMarketEnvironment);
        EXPECT_EQ(res.error->source, ConfigValueSource::Cli);
    }

    {
        const EnvMap env = {
            {"QUANTXCORE_MARKET", "spot"},
            {"QUANTXCORE_ENVIRONMENT", "futures-testnet"},
        };
        const auto res = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::IncompatibleMarketEnvironment);
        EXPECT_EQ(res.error->source, ConfigValueSource::Environment);
    }

    {
        const EnvMap env = {{"QUANTXCORE_ENVIRONMENT", "spot-testnet"}};
        const auto res = parse_app_config({"--market", "futures"}, make_env_lookup(env));
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::IncompatibleMarketEnvironment);
        EXPECT_EQ(res.error->source, ConfigValueSource::Cli);
    }

    {
        const EnvMap env = {{"QUANTXCORE_ENVIRONMENT", "futures-testnet"}};
        const auto res = parse_app_config({}, make_env_lookup(env));
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::IncompatibleMarketEnvironment);
        EXPECT_EQ(res.error->source, ConfigValueSource::Environment);
    }
}

TEST(AppConfigTest, DuplicateCliOptionsUseLastValidValueWithoutMaskingInvalidEarlierValues) {
    const auto valid_dup = parse_app_config({
        "--market", "spot",
        "--market", "futures",
        "--capital", "500",
        "--capital", "1250",
        "--mode", "live",
        "--mode", "paper",
    });
    assert_result_invariants(valid_dup);
    ASSERT_TRUE(valid_dup.ok());
    EXPECT_EQ(valid_dup.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
    EXPECT_EQ(valid_dup.config->mode, ExecutionMode::Paper);
    EXPECT_DOUBLE_EQ(valid_dup.config->allocated_capital_usd, 1250.0);

    const auto live_last_without_flag = parse_app_config({
        "--mode", "paper",
        "--mode", "live",
    });
    assert_result_invariants(live_last_without_flag);
    ASSERT_TRUE(live_last_without_flag.has_error());
    EXPECT_EQ(live_last_without_flag.error->code, AppConfigErrorCode::LiveTradingNotAllowed);

    const auto invalid_first = parse_app_config({
        "--market", "invalid_market",
        "--market", "spot",
    });
    assert_result_invariants(invalid_first);
    ASSERT_TRUE(invalid_first.has_error());
    EXPECT_EQ(invalid_first.error->code, AppConfigErrorCode::InvalidMarket);
    EXPECT_EQ(invalid_first.error->source, ConfigValueSource::Cli);
}

// ============================================================================
// Audit H1, H2, H3, M1, M4 Regression & Safety Tests
// ============================================================================

TEST(AppConfigTest, H1PrvalueTransformProxyAndSinglePassRangesNeverDangle) {
    // Long (> SSO) heap-allocated strings so ASan immediately flags any dangling string_view.
    const std::string long_db =
        "/tmp/quantxcore_long_directory_name_for_heap_allocation_check/trading_state_v1.sqlite3";
    const std::vector<std::string_view> base = {
        "--market",
        "usdm-futures",
        "--env",
        "production",
        "--capital",
        "12345.6789",
        "--db-path",
        long_db,
    };

    // 1. std::views::transform returning prvalue std::string
    auto prvalue_string_view = base | std::views::transform([](std::string_view sv) {
                                   return std::string(sv);
                               });
    const auto res_transform = parse_app_config(prvalue_string_view);
    assert_result_invariants(res_transform);
    ASSERT_TRUE(res_transform.ok());
    EXPECT_EQ(res_transform.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::Production}));
    EXPECT_DOUBLE_EQ(res_transform.config->allocated_capital_usd, 12345.6789);
    EXPECT_EQ(res_transform.config->db_path, long_db);

    // 2. std::views::transform returning prvalue proxy object convertible to std::string_view
    auto proxy_view = base | std::views::transform([](std::string_view sv) {
                          return ProxyArg{std::string(sv)};
                      });
    const auto res_proxy = parse_app_config(proxy_view);
    assert_result_invariants(res_proxy);
    EXPECT_EQ(res_proxy, res_transform);

    // 3. Single-pass input_range that overwrites its iterator's internal std::string on ++it
    std::vector<std::string> owned_vec(base.begin(), base.end());
    const SinglePassStringRange single_pass(owned_vec);
    const auto res_single_pass = parse_app_config(single_pass);
    assert_result_invariants(res_single_pass);
    EXPECT_EQ(res_single_pass, res_transform);

    // 4. Other standard ranges: std::span<std::string_view>, std::span<const std::string_view>,
    //    std::span<const std::string>, std::list<std::string>, std::array<std::string_view, N>
    std::vector<std::string_view> mutable_views(base.begin(), base.end());
    const std::span<std::string_view> mutable_span(mutable_views);
    const std::span<const std::string_view> const_span(mutable_views);
    const std::span<const std::string> string_span(owned_vec);
    const std::list<std::string> string_list(owned_vec.begin(), owned_vec.end());
    const std::array<std::string_view, 8> sv_array = {
        base[0], base[1], base[2], base[3], base[4], base[5], base[6], base[7]};

    EXPECT_EQ(parse_app_config(mutable_span), res_transform);
    EXPECT_EQ(parse_app_config(const_span), res_transform);
    EXPECT_EQ(parse_app_config(string_span), res_transform);
    EXPECT_EQ(parse_app_config(string_list), res_transform);
    EXPECT_EQ(parse_app_config(sv_array), res_transform);
}

TEST(AppConfigTest, H2CStringRangesSafelyRejectNullPointersAndAcceptValidCStringRanges) {
    // Valid const char* range
    const std::vector<const char*> valid_cstrs = {"--market", "futures", "--capital", "500.5"};
    const auto valid_res = parse_app_config(valid_cstrs);
    assert_result_invariants(valid_res);
    ASSERT_TRUE(valid_res.ok());
    EXPECT_EQ(valid_res.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
    EXPECT_DOUBLE_EQ(valid_res.config->allocated_capital_usd, 500.5);

    // Valid bounded C char arrays
    const char bounded_arr[2][32] = {"--market", "futures"};
    const auto bounded_res = parse_app_config(bounded_arr);
    assert_result_invariants(bounded_res);
    ASSERT_TRUE(bounded_res.ok());
    EXPECT_EQ(bounded_res.config->trading_config.market_type, MarketType::UsdMFutures);

    // 1. std::vector<const char*> containing nullptr
    {
        const std::vector<const char*> args = {"--market", nullptr};
        const auto res = parse_app_config(args);
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::InvalidArgumentVector);
        EXPECT_EQ(res.error->source, ConfigValueSource::Cli);
    }

    // 2. std::array<const char*, 2> containing nullptr at index 0
    {
        const std::array<const char*, 2> args = {nullptr, "spot"};
        const auto res = parse_app_config(args);
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::InvalidArgumentVector);
    }

    // 3. std::span<const char* const> containing nullptr
    {
        const std::array<const char*, 3> storage = {"--market", "spot", nullptr};
        const std::span<const char* const> args(storage);
        const auto res = parse_app_config(args);
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::InvalidArgumentVector);
    }

    // 4. std::vector<char*> containing nullptr
    {
        std::string flag = "--market";
        const std::vector<char*> args = {flag.data(), nullptr};
        const auto res = parse_app_config(args);
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::InvalidArgumentVector);
    }

    // 5. std::views::transform returning const char* with nullptr
    {
        const std::array<int, 2> indices = {0, 1};
        auto cstr_view = indices | std::views::transform([](int idx) -> const char* {
                             return idx == 0 ? "--market" : nullptr;
                         });
        const auto res = parse_app_config(cstr_view);
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::InvalidArgumentVector);
    }

    // 6. Single-pass C-string range: valid (buffer overwritten each step) and nullptr rejection
    {
        const SinglePassCStringRange valid_sp(
            {std::string("--market"), std::string("futures"),
             std::string("--db-path"),
             std::string("/tmp/single_pass_long_db_path_exceeding_sso_buffer.sqlite")});
        const auto res = parse_app_config(valid_sp);
        assert_result_invariants(res);
        ASSERT_TRUE(res.ok());
        EXPECT_EQ(res.config->trading_config.market_type, MarketType::UsdMFutures);
        EXPECT_EQ(res.config->db_path,
                  "/tmp/single_pass_long_db_path_exceeding_sso_buffer.sqlite");
    }
    {
        const SinglePassCStringRange null_sp({std::string("--market"), std::nullopt});
        const auto res = parse_app_config(null_sp);
        assert_result_invariants(res);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error->code, AppConfigErrorCode::InvalidArgumentVector);
    }
}

TEST(AppConfigTest, H3ProcessEnvLookupAdapterHandlesEdgeCasesAndEndToEndParsing) {
    const std::string test_var = "QUANTXCORE_TEST_H3_ADAPTER_VAR";
    ScopedEnvVar custom_guard(test_var);
    custom_guard.unset();

    // Unset -> std::nullopt
    EXPECT_EQ(lookup_process_env(test_var), std::nullopt);
    EXPECT_EQ(ProcessEnvLookup{}(test_var), std::nullopt);

    // Set non-empty -> exact string
    custom_guard.set("futures");
    EXPECT_EQ(lookup_process_env(test_var), std::optional<std::string>{"futures"});

    // Non-NUL-terminated string_view slice -> looks up exact key substring
    const std::string padded_key = test_var + "_SUFFIX_IGNORED";
    const std::string_view key_slice = std::string_view(padded_key).substr(0, test_var.size());
    EXPECT_EQ(lookup_process_env(key_slice), std::optional<std::string>{"futures"});

    // Set empty string -> std::optional<std::string>{""}, distinct from std::nullopt
    custom_guard.set("");
    const auto empty_val = lookup_process_env(test_var);
    ASSERT_TRUE(empty_val.has_value());
    EXPECT_TRUE(empty_val->empty());

    // Malformed keys -> std::nullopt (never truncated at embedded NUL)
    custom_guard.set("must_not_match");
    EXPECT_EQ(lookup_process_env(""), std::nullopt);
    const std::string nul_key = test_var + std::string("\0EXTRA", 6);
    EXPECT_EQ(lookup_process_env(nul_key), std::nullopt);
    EXPECT_EQ(lookup_process_env(test_var + "=1"), std::nullopt);

    // End-to-end integration with ProcessEnvLookup and RAII env guards
    ScopedEnvVar market_guard(std::string(AppConfig::kMarketEnvVar));
    ScopedEnvVar env_guard(std::string(AppConfig::kEnvironmentEnvVar));
    ScopedEnvVar mode_guard(std::string(AppConfig::kModeEnvVar));
    ScopedEnvVar cap_guard(std::string(AppConfig::kCapitalEnvVar));
    ScopedEnvVar db_guard(std::string(AppConfig::kDbPathEnvVar));

    market_guard.set("futures");
    env_guard.unset();
    mode_guard.set("paper");
    cap_guard.set("2222.5");
    db_guard.set("/tmp/process_env.db");

    // Default parse_app_config without ProcessEnvLookup MUST NOT read process env!
    const auto pure_default = parse_app_config({});
    ASSERT_TRUE(pure_default.ok());
    EXPECT_EQ(*pure_default.config, AppConfig{});

    // Explicit ProcessEnvLookup reads process env, with CLI still overriding it.
    const auto with_process_env =
        parse_app_config({"--capital", "999.0"}, ProcessEnvLookup{});
    assert_result_invariants(with_process_env);
    ASSERT_TRUE(with_process_env.ok());
    EXPECT_EQ(with_process_env.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
    EXPECT_DOUBLE_EQ(with_process_env.config->allocated_capital_usd, 999.0);
    EXPECT_EQ(with_process_env.config->db_path, "/tmp/process_env.db");
    EXPECT_EQ(with_process_env.sources.market, ConfigValueSource::Environment);
    EXPECT_EQ(with_process_env.sources.environment, ConfigValueSource::Default);
    EXPECT_EQ(with_process_env.sources.capital, ConfigValueSource::Cli);
    EXPECT_EQ(with_process_env.sources.db_path, ConfigValueSource::Environment);

    // Explicitly empty process env var fails closed instead of silently using default.
    cap_guard.set("");
    const auto empty_cap_env = parse_app_config({}, ProcessEnvLookup{});
    assert_result_invariants(empty_cap_env);
    ASSERT_TRUE(empty_cap_env.has_error());
    EXPECT_EQ(empty_cap_env.error->code, AppConfigErrorCode::InvalidCapital);
    EXPECT_EQ(empty_cap_env.error->source, ConfigValueSource::Environment);
}

TEST(AppConfigTest, ArgcArgvOverloadSkipsProgramNameAndValidatesPointers) {
    const char* argv[] = {"./quantxcore", "--market", "futures", "--capital=333.5"};
    const auto parsed = parse_app_config(4, argv);
    assert_result_invariants(parsed);
    ASSERT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
    EXPECT_DOUBLE_EQ(parsed.config->allocated_capital_usd, 333.5);

    const char* prog_only[] = {"./quantxcore"};
    const auto defaults = parse_app_config(1, prog_only);
    assert_result_invariants(defaults);
    ASSERT_TRUE(defaults.ok());
    EXPECT_EQ(*defaults.config, AppConfig{});

    // argc == 1 with null argv[0] does not dereference argv[0]
    const char* null_prog[] = {nullptr};
    const auto null_prog_res = parse_app_config(1, null_prog);
    assert_result_invariants(null_prog_res);
    ASSERT_TRUE(null_prog_res.ok());

    const auto zero_argc_null = parse_app_config(0, nullptr);
    assert_result_invariants(zero_argc_null);
    ASSERT_TRUE(zero_argc_null.ok());

    const auto zero_argc_nonnull = parse_app_config(0, prog_only);
    assert_result_invariants(zero_argc_nonnull);
    ASSERT_TRUE(zero_argc_nonnull.ok());

    const auto neg_argc = parse_app_config(-1, prog_only);
    assert_result_invariants(neg_argc);
    ASSERT_TRUE(neg_argc.has_error());
    EXPECT_EQ(neg_argc.error->code, AppConfigErrorCode::InvalidArgumentVector);

    const auto null_argv = parse_app_config(2, nullptr);
    assert_result_invariants(null_argv);
    ASSERT_TRUE(null_argv.has_error());
    EXPECT_EQ(null_argv.error->code, AppConfigErrorCode::InvalidArgumentVector);

    const char* null_entry[] = {"./quantxcore", nullptr};
    const auto null_elem = parse_app_config(2, null_entry);
    assert_result_invariants(null_elem);
    ASSERT_TRUE(null_elem.has_error());
    EXPECT_EQ(null_elem.error->code, AppConfigErrorCode::InvalidArgumentVector);
}

TEST(AppConfigTest, HandlesNullCallbacksStringViewLookupsAndQueriesOnlyDocumentedEnvVars) {
    // Empty std::function (both std::string and std::string_view optional variants) & null fn ptrs.
    const EnvLookupCallback empty_str_cb{};
    ASSERT_TRUE(parse_app_config({}, empty_str_cb).ok());

    const std::function<std::optional<std::string_view>(std::string_view)> empty_sv_cb{};
    ASSERT_TRUE(parse_app_config({}, empty_sv_cb).ok());

    using StrFnPtr = std::optional<std::string> (*)(std::string_view);
    const StrFnPtr null_str_fn = nullptr;
    ASSERT_TRUE(parse_app_config({}, null_str_fn).ok());

    using SvFnPtr = std::optional<std::string_view> (*)(std::string_view);
    const SvFnPtr null_sv_fn = nullptr;
    ASSERT_TRUE(parse_app_config({}, null_sv_fn).ok());

    // Valid std::optional<std::string_view> lookup
    auto sv_lookup = [](std::string_view key) -> std::optional<std::string_view> {
        if (key == AppConfig::kMarketEnvVar) {
            return std::string_view{"futures"};
        }
        if (key == AppConfig::kCapitalEnvVar) {
            return std::string_view{"1500.5"};
        }
        return std::nullopt;
    };
    const auto sv_res = parse_app_config({}, sv_lookup);
    assert_result_invariants(sv_res);
    ASSERT_TRUE(sv_res.ok());
    EXPECT_EQ(sv_res.config->trading_config,
              (TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet}));
    EXPECT_DOUBLE_EQ(sv_res.config->allocated_capital_usd, 1500.5);

    // Record every key queried on default run -> exact set of 5 documented keys.
    std::set<std::string> queried_keys;
    auto recorder = [&queried_keys](std::string_view key) -> std::optional<std::string> {
        queried_keys.emplace(key);
        return std::nullopt;
    };

    const auto res_default = parse_app_config({}, recorder);
    ASSERT_TRUE(res_default.ok());
    const std::set<std::string> expected_keys = {
        std::string(AppConfig::kMarketEnvVar),
        std::string(AppConfig::kEnvironmentEnvVar),
        std::string(AppConfig::kModeEnvVar),
        std::string(AppConfig::kCapitalEnvVar),
        std::string(AppConfig::kDbPathEnvVar),
    };
    EXPECT_EQ(queried_keys, expected_keys);

    // When all 5 fields are supplied via CLI, env_lookup is not queried at all.
    queried_keys.clear();
    const auto res_all_cli = parse_app_config(
        {
            "--market", "spot",
            "--env", "spot-testnet",
            "--mode", "paper",
            "--capital", "500",
            "--db-path", "a.db",
        },
        recorder);
    ASSERT_TRUE(res_all_cli.ok());
    EXPECT_TRUE(queried_keys.empty());
}

// ============================================================================
// Property-Based Tests (deterministic seeded generators + full independent oracle)
// ============================================================================

TEST(AppConfigPropertyTest, CanonicalRoundtripAcrossValidConfigDomain) {
    std::mt19937_64 rng(0x4D4431303631ULL);
    const std::array<TradingConfig, 4> valid_pairs = {{
        {MarketType::Spot, Environment::SpotTestnet},
        {MarketType::Spot, Environment::Production},
        {MarketType::UsdMFutures, Environment::FuturesTestnet},
        {MarketType::UsdMFutures, Environment::Production},
    }};
    const std::string path_alphabet =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-/:";

    std::uniform_int_distribution<std::size_t> pair_dist(0, valid_pairs.size() - 1);
    std::uniform_int_distribution<int> bool_dist(0, 1);
    std::uniform_real_distribution<double> exp_dist(-4.0, 7.0);
    std::uniform_int_distribution<std::size_t> path_len_dist(1, 24);
    std::uniform_int_distribution<std::size_t> char_dist(0, path_alphabet.size() - 1);

    for (int trial = 0; trial < 200; ++trial) {
        const TradingConfig tc = valid_pairs[pair_dist(rng)];
        const ExecutionMode mode = bool_dist(rng) ? ExecutionMode::Live : ExecutionMode::Paper;
        const bool allow_live = (mode == ExecutionMode::Live) ? true : (bool_dist(rng) != 0);
        const double capital = std::pow(10.0, exp_dist(rng));

        std::string db_path;
        const std::size_t len = path_len_dist(rng);
        db_path.reserve(len);
        for (std::size_t i = 0; i < len; ++i) {
            db_path.push_back(path_alphabet[char_dist(rng)]);
        }
        if (db_path.rfind("--", 0) == 0) {
            db_path[0] = 'x';
        }

        const AppConfig expected{tc, mode, capital, db_path, allow_live};
        const std::string capital_str = format_double_exact(capital);

        std::vector<std::string> cli_args = {
            "--market", std::string(to_string_view(tc.market_type)),
            "--env", std::string(to_string_view(tc.environment)),
            "--mode", std::string(to_string_view(mode)),
            "--capital", capital_str,
            "--db-path", db_path,
        };
        if (allow_live) {
            cli_args.emplace_back("--allow-live-trading");
        }

        const auto cli_res = parse_app_config(cli_args);
        assert_result_invariants(cli_res);
        ASSERT_TRUE(cli_res.ok()) << "trial " << trial;
        EXPECT_EQ(*cli_res.config, expected) << "trial " << trial;

        // Inline '=' equivalence
        std::vector<std::string> inline_args = {
            "--market=" + std::string(to_string_view(tc.market_type)),
            "--env=" + std::string(to_string_view(tc.environment)),
            "--mode=" + std::string(to_string_view(mode)),
            "--capital=" + capital_str,
            "--db-path=" + db_path,
        };
        if (allow_live) {
            inline_args.emplace_back("--allow-live-trading");
        }
        EXPECT_EQ(parse_app_config(inline_args), cli_res) << "trial " << trial;

        // Environment roundtrip (+ CLI-only --allow-live-trading when needed)
        const EnvMap env = {
            {std::string(AppConfig::kMarketEnvVar), std::string(to_string_view(tc.market_type))},
            {std::string(AppConfig::kEnvironmentEnvVar), std::string(to_string_view(tc.environment))},
            {std::string(AppConfig::kModeEnvVar), std::string(to_string_view(mode))},
            {std::string(AppConfig::kCapitalEnvVar), capital_str},
            {std::string(AppConfig::kDbPathEnvVar), db_path},
        };
        std::vector<std::string> env_cli_args;
        if (allow_live) {
            env_cli_args.emplace_back("--allow-live-trading");
        }
        const auto env_res = parse_app_config(env_cli_args, make_env_lookup(env));
        assert_result_invariants(env_res);
        ASSERT_TRUE(env_res.ok()) << "trial " << trial;
        EXPECT_EQ(*env_res.config, expected) << "trial " << trial;
        EXPECT_EQ(env_res.sources.market, ConfigValueSource::Environment);
        EXPECT_EQ(env_res.sources.environment, ConfigValueSource::Environment);
        EXPECT_EQ(env_res.sources.mode, ConfigValueSource::Environment);
        EXPECT_EQ(env_res.sources.capital, ConfigValueSource::Environment);
        EXPECT_EQ(env_res.sources.db_path, ConfigValueSource::Environment);
        EXPECT_EQ(env_res.sources.allow_live_trading,
                  allow_live ? ConfigValueSource::Cli : ConfigValueSource::Default);
    }
}

TEST(AppConfigPropertyTest, FullIndependentOracleVerifiesValuesSourcesAndExactErrors) {
    std::mt19937_64 rng(0x9E3779B97F4A7C15ULL);

    // Typed candidate tables decouple the oracle completely from the SUT's parsers.
    const std::array<std::pair<std::string, MarketType>, 5> market_valid = {{
        {"spot", MarketType::Spot},
        {"SPOT", MarketType::Spot},
        {"futures", MarketType::UsdMFutures},
        {"usdm-futures", MarketType::UsdMFutures},
        {" USDM_FUTURES ", MarketType::UsdMFutures},
    }};
    const std::array<std::pair<std::string, Environment>, 4> env_valid = {{
        {"spot-testnet", Environment::SpotTestnet},
        {"SPOT_TESTNET", Environment::SpotTestnet},
        {"futures-testnet", Environment::FuturesTestnet},
        {"production", Environment::Production},
    }};
    const std::array<std::pair<std::string, ExecutionMode>, 4> mode_valid = {{
        {"paper", ExecutionMode::Paper},
        {"PAPER_TRADING", ExecutionMode::Paper},
        {"live", ExecutionMode::Live},
        {"LIVE", ExecutionMode::Live},
    }};
    const std::array<std::pair<std::string, double>, 4> capital_valid = {{
        {"0.5", 0.5},
        {"100", 100.0},
        {"2500.25", 2500.25},
        {"1e4", 10000.0},
    }};
    const std::array<std::pair<std::string, std::string>, 4> db_valid = {{
        {"a.db", "a.db"},
        {"/tmp/x.db", "/tmp/x.db"},
        {":memory:", ":memory:"},
        {" /var/quantx.db ", "/var/quantx.db"},
    }};

    std::uniform_int_distribution<int> env_state_dist(0, 2); // 0=absent, 1=valid, 2=invalid
    std::uniform_int_distribution<int> bool_dist(0, 1);

    for (int trial = 0; trial < 400; ++trial) {
        EnvMap env;

        std::optional<MarketType> env_market;
        bool env_market_invalid = false;
        std::optional<Environment> env_environment;
        bool env_environment_invalid = false;
        std::optional<ExecutionMode> env_mode;
        bool env_mode_invalid = false;
        std::optional<double> env_capital;
        bool env_capital_invalid = false;
        std::optional<std::string> env_db;
        bool env_db_invalid = false;

        auto pick_env = [&](std::string_view key, const auto& table, std::string_view bad,
                            auto& out_opt, bool& out_invalid) {
            const int st = env_state_dist(rng);
            if (st == 1) {
                const auto& entry = table[rng() % table.size()];
                env[std::string(key)] = entry.first;
                out_opt = entry.second;
            } else if (st == 2) {
                env[std::string(key)] = std::string(bad);
                out_invalid = true;
            }
        };

        pick_env(AppConfig::kMarketEnvVar, market_valid, "invalid_market", env_market,
                 env_market_invalid);
        pick_env(AppConfig::kEnvironmentEnvVar, env_valid, "invalid_env", env_environment,
                 env_environment_invalid);
        pick_env(AppConfig::kModeEnvVar, mode_valid, "invalid_mode", env_mode, env_mode_invalid);
        pick_env(AppConfig::kCapitalEnvVar, capital_valid, "-42", env_capital, env_capital_invalid);
        pick_env(AppConfig::kDbPathEnvVar, db_valid, "   ", env_db, env_db_invalid);

        struct OptionItem {
            std::string flag;
            std::string raw;
            bool is_flag_only{false};
        };
        std::vector<OptionItem> cli_items;

        std::optional<MarketType> cli_market;
        std::optional<Environment> cli_environment;
        std::optional<ExecutionMode> cli_mode;
        std::optional<double> cli_capital;
        std::optional<std::string> cli_db;
        bool cli_allow_live = false;

        if (bool_dist(rng)) {
            const auto& entry = market_valid[rng() % market_valid.size()];
            cli_market = entry.second;
            cli_items.push_back({"--market", entry.first, false});
        }
        if (bool_dist(rng)) {
            const auto& entry = env_valid[rng() % env_valid.size()];
            cli_environment = entry.second;
            cli_items.push_back({"--env", entry.first, false});
        }
        if (bool_dist(rng)) {
            const auto& entry = mode_valid[rng() % mode_valid.size()];
            cli_mode = entry.second;
            cli_items.push_back({"--mode", entry.first, false});
        }
        if (bool_dist(rng)) {
            const auto& entry = capital_valid[rng() % capital_valid.size()];
            cli_capital = entry.second;
            cli_items.push_back({"--capital", entry.first, false});
        }
        if (bool_dist(rng)) {
            const auto& entry = db_valid[rng() % db_valid.size()];
            cli_db = entry.second;
            cli_items.push_back({"--db-path", entry.first, false});
        }
        if (bool_dist(rng)) {
            cli_allow_live = true;
            cli_items.push_back({"--allow-live-trading", "", true});
        }

        auto build_args = [](const std::vector<OptionItem>& items, bool inline_form) {
            std::vector<std::string> out;
            for (const auto& item : items) {
                if (item.is_flag_only) {
                    out.push_back(item.flag);
                } else if (inline_form) {
                    out.push_back(item.flag + "=" + item.raw);
                } else {
                    out.push_back(item.flag);
                    out.push_back(item.raw);
                }
            }
            return out;
        };

        const auto args_sep = build_args(cli_items, false);
        const auto args_eq = build_args(cli_items, true);

        auto shuffled_items = cli_items;
        std::shuffle(shuffled_items.begin(), shuffled_items.end(), rng);
        const auto args_shuffled = build_args(shuffled_items, false);

        const auto lookup = make_env_lookup(env);
        const auto res_sep = parse_app_config(args_sep, lookup);
        const auto res_eq = parse_app_config(args_eq, lookup);
        const auto res_shuffled = parse_app_config(args_shuffled, lookup);

        // Also check prvalue transform view matches identical result (H1 property).
        auto prvalue_view = args_sep | std::views::transform([](const std::string& s) {
                                return std::string(s);
                            });
        const auto res_prvalue = parse_app_config(prvalue_view, lookup);

        assert_result_invariants(res_sep);
        EXPECT_EQ(res_sep, res_eq) << "trial " << trial;
        EXPECT_EQ(res_sep, res_shuffled) << "trial " << trial;
        EXPECT_EQ(res_sep, res_prvalue) << "trial " << trial;

        // ---- Independent Oracle Computation ----
        auto expect_env_error = [&](AppConfigErrorCode code, std::string_view field) {
            ASSERT_TRUE(res_sep.has_error()) << "trial " << trial;
            EXPECT_EQ(res_sep.error->code, code) << "trial " << trial;
            EXPECT_EQ(res_sep.error->source, ConfigValueSource::Environment) << "trial " << trial;
            EXPECT_EQ(res_sep.error->field, field) << "trial " << trial;
        };

        if (!cli_market.has_value() && env_market_invalid) {
            expect_env_error(AppConfigErrorCode::InvalidMarket, AppConfig::kMarketEnvVar);
            continue;
        }
        if (!cli_environment.has_value() && env_environment_invalid) {
            expect_env_error(AppConfigErrorCode::InvalidEnvironment, AppConfig::kEnvironmentEnvVar);
            continue;
        }
        if (!cli_mode.has_value() && env_mode_invalid) {
            expect_env_error(AppConfigErrorCode::InvalidMode, AppConfig::kModeEnvVar);
            continue;
        }
        if (!cli_capital.has_value() && env_capital_invalid) {
            expect_env_error(AppConfigErrorCode::InvalidCapital, AppConfig::kCapitalEnvVar);
            continue;
        }
        if (!cli_db.has_value() && env_db_invalid) {
            expect_env_error(AppConfigErrorCode::InvalidDbPath, AppConfig::kDbPathEnvVar);
            continue;
        }

        // Resolve expected values and sources strictly by CLI > Environment > Default.
        const MarketType exp_market =
            cli_market.has_value() ? *cli_market : env_market.value_or(MarketType::Spot);
        const ConfigValueSource exp_market_src =
            cli_market.has_value()
                ? ConfigValueSource::Cli
                : (env_market.has_value() ? ConfigValueSource::Environment
                                          : ConfigValueSource::Default);

        const Environment default_env_for_market = (exp_market == MarketType::Spot)
                                                       ? Environment::SpotTestnet
                                                       : Environment::FuturesTestnet;
        const Environment exp_env = cli_environment.has_value()
                                        ? *cli_environment
                                        : env_environment.value_or(default_env_for_market);
        const ConfigValueSource exp_env_src =
            cli_environment.has_value()
                ? ConfigValueSource::Cli
                : (env_environment.has_value() ? ConfigValueSource::Environment
                                               : ConfigValueSource::Default);

        const ExecutionMode exp_mode =
            cli_mode.has_value() ? *cli_mode : env_mode.value_or(ExecutionMode::Paper);
        const ConfigValueSource exp_mode_src =
            cli_mode.has_value()
                ? ConfigValueSource::Cli
                : (env_mode.has_value() ? ConfigValueSource::Environment
                                        : ConfigValueSource::Default);

        const double exp_capital =
            cli_capital.has_value()
                ? *cli_capital
                : env_capital.value_or(AppConfig::kDefaultAllocatedCapitalUsd);
        const ConfigValueSource exp_capital_src =
            cli_capital.has_value()
                ? ConfigValueSource::Cli
                : (env_capital.has_value() ? ConfigValueSource::Environment
                                           : ConfigValueSource::Default);

        const std::string exp_db =
            cli_db.has_value() ? *cli_db
                               : env_db.value_or(std::string(AppConfig::kDefaultDbPath));
        const ConfigValueSource exp_db_src =
            cli_db.has_value()
                ? ConfigValueSource::Cli
                : (env_db.has_value() ? ConfigValueSource::Environment
                                      : ConfigValueSource::Default);

        const ConfigValueSource exp_allow_src =
            cli_allow_live ? ConfigValueSource::Cli : ConfigValueSource::Default;

        // Cross-field compatibility check
        const bool pair_compatible =
            (exp_env == Environment::Production) ||
            (exp_market == MarketType::Spot && exp_env == Environment::SpotTestnet) ||
            (exp_market == MarketType::UsdMFutures && exp_env == Environment::FuturesTestnet);
        if (!pair_compatible) {
            ASSERT_TRUE(res_sep.has_error()) << "trial " << trial;
            EXPECT_EQ(res_sep.error->code, AppConfigErrorCode::IncompatibleMarketEnvironment)
                << "trial " << trial;
            const ConfigValueSource exp_conflict_src =
                (exp_market_src == ConfigValueSource::Cli || exp_env_src == ConfigValueSource::Cli)
                    ? ConfigValueSource::Cli
                    : ConfigValueSource::Environment;
            EXPECT_EQ(res_sep.error->source, exp_conflict_src) << "trial " << trial;
            EXPECT_EQ(res_sep.error->field, "trading_config") << "trial " << trial;
            continue;
        }

        // Cross-field LIVE guard check
        if (exp_mode == ExecutionMode::Live && !cli_allow_live) {
            ASSERT_TRUE(res_sep.has_error()) << "trial " << trial;
            EXPECT_EQ(res_sep.error->code, AppConfigErrorCode::LiveTradingNotAllowed)
                << "trial " << trial;
            EXPECT_EQ(res_sep.error->source, exp_mode_src) << "trial " << trial;
            EXPECT_EQ(res_sep.error->field,
                      exp_mode_src == ConfigValueSource::Cli ? std::string(AppConfig::kModeFlag)
                                                             : std::string(AppConfig::kModeEnvVar))
                << "trial " << trial;
            continue;
        }

        // Must succeed with exact expected AppConfig and AppConfigSources!
        ASSERT_TRUE(res_sep.ok()) << "trial " << trial;
        const AppConfig expected_config{
            TradingConfig{exp_market, exp_env},
            exp_mode,
            exp_capital,
            exp_db,
            cli_allow_live,
        };
        const AppConfigSources expected_sources{
            exp_market_src,
            exp_env_src,
            exp_mode_src,
            exp_capital_src,
            exp_db_src,
            exp_allow_src,
        };
        EXPECT_EQ(*res_sep.config, expected_config) << "trial " << trial;
        EXPECT_EQ(res_sep.sources, expected_sources) << "trial " << trial;
    }
}

TEST(AppConfigPropertyTest, AdversarialFuzzInputsNeverBreakInvariantsOrSafetyGate) {
    std::mt19937_64 rng(0xBAADF00DCAFEBEEFULL);
    const std::array<std::string, 16> token_pool = {
        "--market", "--env", "--mode", "--capital", "--db-path",
        "--allow-live-trading", "--help", "--unknown", "-h", "",
        "spot", "futures", "production", "live", "-100", "nan",
    };
    const std::string fuzz_chars = "abcxyz01239-=_. /:\t\n\r\x7f";

    std::uniform_int_distribution<std::size_t> argc_dist(0, 8);
    std::uniform_int_distribution<std::size_t> pool_dist(0, token_pool.size() - 1);
    std::uniform_int_distribution<int> kind_dist(0, 2);
    std::uniform_int_distribution<std::size_t> len_dist(0, 14);
    std::uniform_int_distribution<std::size_t> ch_dist(0, fuzz_chars.size() - 1);

    auto rand_str = [&]() {
        const std::size_t len = len_dist(rng);
        std::string s;
        s.reserve(len);
        for (std::size_t i = 0; i < len; ++i) {
            s.push_back(fuzz_chars[ch_dist(rng)]);
        }
        return s;
    };

    for (int trial = 0; trial < 500; ++trial) {
        const std::size_t n = argc_dist(rng);
        std::vector<std::string> args;
        args.reserve(n);
        bool exact_allow_live_flag = false;

        for (std::size_t i = 0; i < n; ++i) {
            const int k = kind_dist(rng);
            std::string tok;
            if (k == 0) {
                tok = token_pool[pool_dist(rng)];
            } else if (k == 1) {
                tok = token_pool[pool_dist(rng)] + "=" + rand_str();
            } else {
                tok = rand_str();
            }
            if (tok == AppConfig::kAllowLiveTradingFlag) {
                exact_allow_live_flag = true;
            }
            args.push_back(std::move(tok));
        }

        EnvMap env;
        if (rng() % 2 == 0) {
            env[std::string(AppConfig::kModeEnvVar)] = (rng() % 2 == 0) ? "live" : rand_str();
        }
        if (rng() % 2 == 0) {
            env[std::string(AppConfig::kCapitalEnvVar)] = rand_str();
        }
        if (rng() % 2 == 0) {
            env[std::string(AppConfig::kMarketEnvVar)] = rand_str();
        }
        if (rng() % 2 == 0) {
            env[std::string(AppConfig::kEnvironmentEnvVar)] = rand_str();
        }
        if (rng() % 2 == 0) {
            env[std::string(AppConfig::kDbPathEnvVar)] = rand_str();
        }

        const auto res = parse_app_config(args, make_env_lookup(env));
        assert_result_invariants(res);

        // Critical financial safety property: LIVE mode can NEVER succeed unless
        // exact CLI flag `--allow-live-trading` was present in `args`.
        if (res.ok() && res.config->mode == ExecutionMode::Live) {
            EXPECT_TRUE(exact_allow_live_flag) << "LIVE succeeded without --allow-live-trading!";
        }
    }
}

} // namespace
} // namespace QuantXCore::config
