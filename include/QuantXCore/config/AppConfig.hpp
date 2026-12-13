#pragma once

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"

namespace QuantXCore::config {

/// Execution mode parsed from CLI or process environment configuration.
///
/// Decoupled from `execution::LiveEngineMode` so the `config` layer remains
/// free of execution/network/persistence dependencies.
enum class ExecutionMode {
    Paper,
    Live
};

/// Provenance of a resolved configuration value.
enum class ConfigValueSource {
    Default,
    Environment,
    Cli
};

/// High-level outcome of `parse_app_config()`.
enum class AppConfigParseStatus {
    Ok,
    HelpRequested,
    Error
};

/// Machine-readable error classification for configuration parsing failures.
enum class AppConfigErrorCode {
    InvalidArgumentVector,
    UnknownArgument,
    MissingArgumentValue,
    UnexpectedArgumentValue,
    InvalidMarket,
    InvalidEnvironment,
    InvalidMode,
    InvalidCapital,
    InvalidDbPath,
    IncompatibleMarketEnvironment,
    LiveTradingNotAllowed
};

/// Structured parse error returned when `parse_app_config()` fails.
struct AppConfigError {
    AppConfigErrorCode code{AppConfigErrorCode::UnknownArgument};
    ConfigValueSource source{ConfigValueSource::Cli};
    std::string field;
    std::string message;

    [[nodiscard]] bool operator==(const AppConfigError&) const noexcept = default;
};

/// Tracks which configuration layer supplied each resolved field.
struct AppConfigSources {
    ConfigValueSource market{ConfigValueSource::Default};
    ConfigValueSource environment{ConfigValueSource::Default};
    ConfigValueSource mode{ConfigValueSource::Default};
    ConfigValueSource capital{ConfigValueSource::Default};
    ConfigValueSource db_path{ConfigValueSource::Default};
    ConfigValueSource allow_live_trading{ConfigValueSource::Default};

    [[nodiscard]] constexpr bool operator==(const AppConfigSources&) const noexcept = default;
};

/// Validated application runtime configuration parsed from CLI, environment, and defaults.
///
/// Notes:
/// - `parse_app_config()` validates syntax, value domains, logical `(market_type, environment)`
///   compatibility, and the CLI-only `--allow-live-trading` requirement for `ExecutionMode::Live`.
/// - Runtime exchange/OMS capability limits (such as SpotTestnet-only OMS execution and credential
///   validation) remain enforced downstream during application bootstrap (`evaluate_oms_startup()`).
struct AppConfig {
    static constexpr double kDefaultAllocatedCapitalUsd = 1000.0;
    static constexpr std::string_view kDefaultDbPath = "quantxcore_trading.db";

    static constexpr std::string_view kMarketEnvVar = "QUANTXCORE_MARKET";
    static constexpr std::string_view kEnvironmentEnvVar = "QUANTXCORE_ENVIRONMENT";
    static constexpr std::string_view kModeEnvVar = "QUANTXCORE_MODE";
    static constexpr std::string_view kCapitalEnvVar = "QUANTXCORE_CAPITAL";
    static constexpr std::string_view kDbPathEnvVar = "QUANTXCORE_DB_PATH";

    static constexpr std::string_view kMarketFlag = "--market";
    static constexpr std::string_view kEnvironmentFlag = "--env";
    static constexpr std::string_view kModeFlag = "--mode";
    static constexpr std::string_view kCapitalFlag = "--capital";
    static constexpr std::string_view kDbPathFlag = "--db-path";
    static constexpr std::string_view kAllowLiveTradingFlag = "--allow-live-trading";
    static constexpr std::string_view kHelpFlag = "--help";

    TradingConfig trading_config{MarketType::Spot, Environment::SpotTestnet};
    ExecutionMode mode{ExecutionMode::Paper};
    double allocated_capital_usd{kDefaultAllocatedCapitalUsd};
    std::string db_path{kDefaultDbPath};
    bool allow_live_trading{false};

    [[nodiscard]] bool operator==(const AppConfig&) const noexcept = default;
};

/// Structured result returned by `parse_app_config()`.
///
/// Invariant: exactly one of `ok()`, `help_requested()`, or `has_error()` is true.
struct AppConfigParseResult {
    AppConfigParseStatus status{AppConfigParseStatus::Error};
    std::optional<AppConfig> config{std::nullopt};
    AppConfigSources sources{};
    std::optional<AppConfigError> error{std::nullopt};

    [[nodiscard]] constexpr bool ok() const noexcept {
        return status == AppConfigParseStatus::Ok && config.has_value() && !error.has_value();
    }

    [[nodiscard]] constexpr bool help_requested() const noexcept {
        return status == AppConfigParseStatus::HelpRequested &&
               !config.has_value() && !error.has_value();
    }

    [[nodiscard]] constexpr bool has_error() const noexcept {
        return status == AppConfigParseStatus::Error &&
               !config.has_value() && error.has_value();
    }

    [[nodiscard]] bool operator==(const AppConfigParseResult&) const noexcept = default;
};

namespace detail {

template <typename T>
struct is_optional_string_value : std::false_type {};

template <>
struct is_optional_string_value<std::optional<std::string>> : std::true_type {};

template <>
struct is_optional_string_value<std::optional<std::string_view>> : std::true_type {};

template <typename T>
struct is_std_function : std::false_type {};

template <typename Signature>
struct is_std_function<std::function<Signature>> : std::true_type {};

} // namespace detail

/// Concept for injected environment variable lookup callables.
///
/// Requires an explicit `std::optional<std::string>` or `std::optional<std::string_view>`
/// return type so callers cannot accidentally pass raw `std::string` or `const char*`
/// helpers (which would conflate unset variables with empty strings or dereference null).
template <typename Fn>
concept EnvLookup =
    std::invocable<const Fn&, std::string_view> &&
    detail::is_optional_string_value<
        std::remove_cvref_t<std::invoke_result_t<const Fn&, std::string_view>>>::value;

/// Convenience type-erased environment lookup callback type.
using EnvLookupCallback = std::function<std::optional<std::string>(std::string_view)>;

/// Pure no-op environment lookup that treats every environment variable as unset.
struct EmptyEnvLookup {
    [[nodiscard]] std::optional<std::string> operator()(std::string_view) const noexcept {
        return std::nullopt;
    }
};

/// Safe process environment lookup helper for explicit opt-in use during startup (MD-10.6.2).
///
/// - Returns `std::nullopt` when `key` is empty, contains `'\0'` or `'='`, or is unset.
/// - Preserves explicitly set empty environment variables as `std::optional<std::string>{""}`.
/// - Never called implicitly by `parse_app_config()`; pass `ProcessEnvLookup{}` explicitly.
/// - Thread-safety: calls `std::getenv`, so invoke during single-threaded startup before
///   concurrent mutations to the process environment.
[[nodiscard]] inline std::optional<std::string> lookup_process_env(std::string_view key) {
    if (key.empty() || key.find('\0') != std::string_view::npos ||
        key.find('=') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string key_z(key);
    const char* const raw = std::getenv(key_z.c_str());
    if (raw == nullptr) {
        return std::nullopt;
    }
    return std::string(raw);
}

/// Explicit opt-in `EnvLookup` adapter backed by `lookup_process_env()`.
struct ProcessEnvLookup {
    [[nodiscard]] std::optional<std::string> operator()(std::string_view key) const {
        return lookup_process_env(key);
    }
};

/// Concept for const-iterable ranges of CLI argument elements convertible to `std::string_view`.
template <typename Range>
concept StringArgRange =
    std::ranges::input_range<const std::remove_reference_t<Range>> &&
    std::convertible_to<
        std::ranges::range_reference_t<const std::remove_reference_t<Range>>,
        std::string_view>;

[[nodiscard]] constexpr bool is_known_execution_mode(ExecutionMode mode) noexcept {
    switch (mode) {
        case ExecutionMode::Paper:
        case ExecutionMode::Live:
            return true;
    }
    return false;
}

/// Non-throwing lookup for a market's default Testnet environment.
[[nodiscard]] constexpr std::optional<Environment>
try_default_environment_for(MarketType market_type) noexcept {
    switch (market_type) {
        case MarketType::Spot:
            return Environment::SpotTestnet;
        case MarketType::UsdMFutures:
            return Environment::FuturesTestnet;
    }
    return std::nullopt;
}

/// Throwing lookup for a market's default Testnet environment.
[[nodiscard]] inline Environment default_environment_for(MarketType market_type) {
    const auto env = try_default_environment_for(market_type);
    if (!env.has_value()) {
        throw std::invalid_argument("Unsupported Binance MarketType enum value.");
    }
    return *env;
}

[[nodiscard]] constexpr std::string_view to_string_view(MarketType market_type) noexcept {
    switch (market_type) {
        case MarketType::Spot:
            return "spot";
        case MarketType::UsdMFutures:
            return "usdm-futures";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::string_view to_string_view(Environment environment) noexcept {
    switch (environment) {
        case Environment::SpotTestnet:
            return "spot-testnet";
        case Environment::FuturesTestnet:
            return "futures-testnet";
        case Environment::Production:
            return "production";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::string_view to_string_view(ExecutionMode mode) noexcept {
    switch (mode) {
        case ExecutionMode::Paper:
            return "paper";
        case ExecutionMode::Live:
            return "live";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::string_view to_string_view(ConfigValueSource source) noexcept {
    switch (source) {
        case ConfigValueSource::Default:
            return "default";
        case ConfigValueSource::Environment:
            return "environment";
        case ConfigValueSource::Cli:
            return "cli";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::string_view to_string_view(AppConfigErrorCode code) noexcept {
    switch (code) {
        case AppConfigErrorCode::InvalidArgumentVector:
            return "InvalidArgumentVector";
        case AppConfigErrorCode::UnknownArgument:
            return "UnknownArgument";
        case AppConfigErrorCode::MissingArgumentValue:
            return "MissingArgumentValue";
        case AppConfigErrorCode::UnexpectedArgumentValue:
            return "UnexpectedArgumentValue";
        case AppConfigErrorCode::InvalidMarket:
            return "InvalidMarket";
        case AppConfigErrorCode::InvalidEnvironment:
            return "InvalidEnvironment";
        case AppConfigErrorCode::InvalidMode:
            return "InvalidMode";
        case AppConfigErrorCode::InvalidCapital:
            return "InvalidCapital";
        case AppConfigErrorCode::InvalidDbPath:
            return "InvalidDbPath";
        case AppConfigErrorCode::IncompatibleMarketEnvironment:
            return "IncompatibleMarketEnvironment";
        case AppConfigErrorCode::LiveTradingNotAllowed:
            return "LiveTradingNotAllowed";
    }
    return "Unknown";
}

namespace detail {

[[nodiscard]] constexpr bool is_trim_whitespace(char ch) noexcept {
    return ch == ' ' || ch == '\t';
}

[[nodiscard]] constexpr bool has_ascii_control_char(std::string_view value) noexcept {
    for (const char ch : value) {
        const auto uc = static_cast<unsigned char>(ch);
        if (uc < 0x20u || uc == 0x7Fu) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr bool has_disallowed_raw_control_char(std::string_view value) noexcept {
    for (const char ch : value) {
        const auto uc = static_cast<unsigned char>(ch);
        if ((uc < 0x20u && ch != '\t') || uc == 0x7Fu) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr std::string_view trim_ascii_whitespace(std::string_view value) noexcept {
    while (!value.empty() && is_trim_whitespace(value.front())) {
        value.remove_prefix(1);
    }
    while (!value.empty() && is_trim_whitespace(value.back())) {
        value.remove_suffix(1);
    }
    return value;
}

[[nodiscard]] constexpr std::optional<std::string_view>
sanitize_raw_value(std::string_view raw) noexcept {
    if (has_disallowed_raw_control_char(raw)) {
        return std::nullopt;
    }
    const std::string_view trimmed = trim_ascii_whitespace(raw);
    if (trimmed.empty() || has_ascii_control_char(trimmed)) {
        return std::nullopt;
    }
    return trimmed;
}

[[nodiscard]] constexpr char to_ascii_lower(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

[[nodiscard]] constexpr bool iequals_ascii(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (to_ascii_lower(lhs[i]) != to_ascii_lower(rhs[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool is_known_cli_flag_name(std::string_view name) noexcept {
    return name == AppConfig::kMarketFlag ||
           name == AppConfig::kEnvironmentFlag ||
           name == AppConfig::kModeFlag ||
           name == AppConfig::kCapitalFlag ||
           name == AppConfig::kDbPathFlag ||
           name == AppConfig::kAllowLiveTradingFlag ||
           name == AppConfig::kHelpFlag;
}

[[nodiscard]] constexpr bool is_known_cli_option_token(std::string_view token) noexcept {
    const std::size_t eq_pos = token.find('=');
    const std::string_view name = (eq_pos == std::string_view::npos) ? token : token.substr(0, eq_pos);
    return is_known_cli_flag_name(name);
}

template <EnvLookup Lookup>
[[nodiscard]] inline std::optional<std::string> invoke_env_lookup(
    const Lookup& lookup,
    std::string_view key) {
    using BareLookup = std::remove_cvref_t<Lookup>;
    if constexpr (std::is_pointer_v<BareLookup> || is_std_function<BareLookup>::value) {
        if (!lookup) {
            return std::nullopt;
        }
    }
    auto value = lookup(key);
    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(value)>, std::optional<std::string>>) {
        return value;
    } else {
        if (!value.has_value()) {
            return std::nullopt;
        }
        return std::string(*value);
    }
}

[[nodiscard]] inline AppConfigParseResult make_error_result(
    AppConfigErrorCode code,
    ConfigValueSource source,
    std::string_view field,
    std::string message) {
    return AppConfigParseResult{
        AppConfigParseStatus::Error,
        std::nullopt,
        AppConfigSources{},
        AppConfigError{code, source, std::string(field), std::move(message)},
    };
}

[[nodiscard]] inline AppConfigParseResult make_help_result() {
    return AppConfigParseResult{
        AppConfigParseStatus::HelpRequested,
        std::nullopt,
        AppConfigSources{},
        std::nullopt,
    };
}

enum class ValueOptionKind {
    Market,
    Environment,
    Mode,
    Capital,
    DbPath
};

struct RawCliOption {
    ValueOptionKind kind;
    std::string_view flag;
    std::string_view value;
};

[[nodiscard]] constexpr std::optional<ValueOptionKind>
classify_value_option(std::string_view flag) noexcept {
    if (flag == AppConfig::kMarketFlag) {
        return ValueOptionKind::Market;
    }
    if (flag == AppConfig::kEnvironmentFlag) {
        return ValueOptionKind::Environment;
    }
    if (flag == AppConfig::kModeFlag) {
        return ValueOptionKind::Mode;
    }
    if (flag == AppConfig::kCapitalFlag) {
        return ValueOptionKind::Capital;
    }
    if (flag == AppConfig::kDbPathFlag) {
        return ValueOptionKind::DbPath;
    }
    return std::nullopt;
}

} // namespace detail

/// Parses a Binance market identifier (case-insensitive, ASCII-trimmed).
///
/// Accepted values:
/// - Spot: `spot`
/// - USD-M Futures: `futures`, `usdm-futures`, `usdm_futures`, `usdmfutures`
[[nodiscard]] constexpr std::optional<MarketType> parse_market_type(std::string_view raw) noexcept {
    const auto sanitized = detail::sanitize_raw_value(raw);
    if (!sanitized.has_value()) {
        return std::nullopt;
    }
    const std::string_view trimmed = *sanitized;
    if (detail::iequals_ascii(trimmed, "spot")) {
        return MarketType::Spot;
    }
    if (detail::iequals_ascii(trimmed, "futures") ||
        detail::iequals_ascii(trimmed, "usdm-futures") ||
        detail::iequals_ascii(trimmed, "usdm_futures") ||
        detail::iequals_ascii(trimmed, "usdmfutures")) {
        return MarketType::UsdMFutures;
    }
    return std::nullopt;
}

/// Parses a Binance environment identifier (case-insensitive, ASCII-trimmed).
///
/// Accepted values:
/// - SpotTestnet: `spot-testnet`, `spot_testnet`, `spottestnet`
/// - FuturesTestnet: `futures-testnet`, `futures_testnet`, `futurestestnet`
/// - Production: `production`
[[nodiscard]] constexpr std::optional<Environment> parse_environment(std::string_view raw) noexcept {
    const auto sanitized = detail::sanitize_raw_value(raw);
    if (!sanitized.has_value()) {
        return std::nullopt;
    }
    const std::string_view trimmed = *sanitized;
    if (detail::iequals_ascii(trimmed, "spot-testnet") ||
        detail::iequals_ascii(trimmed, "spot_testnet") ||
        detail::iequals_ascii(trimmed, "spottestnet")) {
        return Environment::SpotTestnet;
    }
    if (detail::iequals_ascii(trimmed, "futures-testnet") ||
        detail::iequals_ascii(trimmed, "futures_testnet") ||
        detail::iequals_ascii(trimmed, "futurestestnet")) {
        return Environment::FuturesTestnet;
    }
    if (detail::iequals_ascii(trimmed, "production")) {
        return Environment::Production;
    }
    return std::nullopt;
}

/// Parses an execution mode identifier (case-insensitive, ASCII-trimmed).
///
/// Accepted values:
/// - Paper: `paper`, `paper-trading`, `paper_trading`
/// - Live: `live`, `live-trading`, `live_trading`
[[nodiscard]] constexpr std::optional<ExecutionMode>
parse_execution_mode(std::string_view raw) noexcept {
    const auto sanitized = detail::sanitize_raw_value(raw);
    if (!sanitized.has_value()) {
        return std::nullopt;
    }
    const std::string_view trimmed = *sanitized;
    if (detail::iequals_ascii(trimmed, "paper") ||
        detail::iequals_ascii(trimmed, "paper-trading") ||
        detail::iequals_ascii(trimmed, "paper_trading")) {
        return ExecutionMode::Paper;
    }
    if (detail::iequals_ascii(trimmed, "live") ||
        detail::iequals_ascii(trimmed, "live-trading") ||
        detail::iequals_ascii(trimmed, "live_trading")) {
        return ExecutionMode::Live;
    }
    return std::nullopt;
}

/// Parses a strictly positive, finite capital allocation in USD/USDT.
///
/// Locale-independent; rejects empty strings, non-numeric trailing characters,
/// hex floats, NaN/Inf, overflow/underflow, zero, and negative values.
[[nodiscard]] inline std::optional<double> parse_positive_capital_usd(std::string_view raw) noexcept {
    const auto sanitized = detail::sanitize_raw_value(raw);
    if (!sanitized.has_value()) {
        return std::nullopt;
    }
    const std::string_view trimmed = *sanitized;

    // Disallow leading '+' or '-' explicitly: negative values are invalid,
    // and strict decimal parsing avoids ambiguity with signed prefixes.
    if (trimmed.front() == '+' || trimmed.front() == '-') {
        return std::nullopt;
    }

    double value = 0.0;
    const char* const first = trimmed.data();
    const char* const last = trimmed.data() + trimmed.size();
    const auto [ptr, ec] = std::from_chars(first, last, value, std::chars_format::general);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    if (!std::isfinite(value) || value <= 0.0) {
        return std::nullopt;
    }
    return value;
}

/// Validates and normalizes a database path string without touching the filesystem.
///
/// Trims leading/trailing horizontal ASCII whitespace and rejects empty paths or ASCII control chars.
[[nodiscard]] inline std::optional<std::string> parse_db_path(std::string_view raw) {
    const auto sanitized = detail::sanitize_raw_value(raw);
    if (!sanitized.has_value()) {
        return std::nullopt;
    }
    return std::string(*sanitized);
}

/// Formats authoritative CLI usage and environment variable documentation.
[[nodiscard]] inline std::string format_app_config_usage(std::string_view program_name = "quantxcore") {
    const std::string_view prog = program_name.empty() ? std::string_view("quantxcore") : program_name;
    std::string text;
    text.reserve(1024);
    text += "Usage: ";
    text += prog;
    text += " [OPTIONS]\n\n"
            "Precedence: CLI arguments > process environment > defaults\n\n"
            "Options:\n"
            "  --market <spot|futures|usdm-futures>          Market type (env: QUANTXCORE_MARKET, default: spot)\n"
            "  --env <spot-testnet|futures-testnet|production>\n"
            "                                                Binance environment (env: QUANTXCORE_ENVIRONMENT,\n"
            "                                                default: matching market Testnet)\n"
            "  --mode <paper|live>                           Execution mode (env: QUANTXCORE_MODE, default: paper)\n"
            "  --capital <positive-number>                   Allocated capital in USDT (env: QUANTXCORE_CAPITAL,\n"
            "                                                default: 1000.0)\n"
            "  --db-path <path>                              SQLite database path (env: QUANTXCORE_DB_PATH,\n"
            "                                                default: quantxcore_trading.db)\n"
            "  --allow-live-trading                          CLI-only safeguard required when mode is live\n"
            "  --help                                        Show this usage message and exit\n";
    return text;
}

namespace detail {

template <EnvLookup Lookup>
[[nodiscard]] inline AppConfigParseResult parse_app_config_impl(
    std::span<const std::string_view> args,
    const Lookup& env_lookup) {
    bool help_requested = false;
    bool cli_allow_live_trading = false;
    std::vector<RawCliOption> cli_options;
    cli_options.reserve(args.size());

    // Phase 1: Lexical and syntactic CLI validation (order-independent for --help vs unknown args).
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view token = args[i];
        if (token.empty()) {
            return make_error_result(
                AppConfigErrorCode::UnknownArgument,
                ConfigValueSource::Cli,
                token,
                "Unexpected empty CLI argument.");
        }

        const std::size_t eq_pos = token.find('=');
        const std::string_view name =
            (eq_pos == std::string_view::npos) ? token : token.substr(0, eq_pos);
        const bool has_inline_value = (eq_pos != std::string_view::npos);
        const std::string_view inline_value =
            has_inline_value ? token.substr(eq_pos + 1) : std::string_view{};

        if (name == AppConfig::kHelpFlag) {
            if (has_inline_value) {
                return make_error_result(
                    AppConfigErrorCode::UnexpectedArgumentValue,
                    ConfigValueSource::Cli,
                    AppConfig::kHelpFlag,
                    "Option '--help' does not accept a value.");
            }
            help_requested = true;
            continue;
        }

        if (name == AppConfig::kAllowLiveTradingFlag) {
            if (has_inline_value) {
                return make_error_result(
                    AppConfigErrorCode::UnexpectedArgumentValue,
                    ConfigValueSource::Cli,
                    AppConfig::kAllowLiveTradingFlag,
                    "Option '--allow-live-trading' does not accept a value.");
            }
            cli_allow_live_trading = true;
            continue;
        }

        const auto option_kind = classify_value_option(name);
        if (!option_kind.has_value()) {
            return make_error_result(
                AppConfigErrorCode::UnknownArgument,
                ConfigValueSource::Cli,
                token,
                "Unknown CLI argument '" + std::string(token) + "'.");
        }

        std::string_view value;
        if (has_inline_value) {
            // Treat explicit `--opt=` identically to `--opt ""`: both supply an empty value
            // that is validated uniformly in Phase 2 (`InvalidMarket`, `InvalidCapital`, etc.).
            value = inline_value;
        } else {
            if (i + 1 >= args.size() || is_known_cli_option_token(args[i + 1])) {
                return make_error_result(
                    AppConfigErrorCode::MissingArgumentValue,
                    ConfigValueSource::Cli,
                    name,
                    "Option '" + std::string(name) + "' requires a value.");
            }
            value = args[++i];
        }

        cli_options.push_back(RawCliOption{*option_kind, name, value});
    }

    // Phase 2: Validate every CLI option value (last-wins among valid occurrences).
    // Runs before `--help` return so invalid CLI values are never silently masked by `--help`,
    // while environment lookup and cross-field rules are still skipped on `--help`.
    std::optional<MarketType> market;
    std::optional<Environment> environment;
    std::optional<ExecutionMode> mode;
    std::optional<double> capital;
    std::optional<std::string> db_path;
    AppConfigSources sources{};

    for (const auto& opt : cli_options) {
        switch (opt.kind) {
            case ValueOptionKind::Market: {
                const auto parsed = parse_market_type(opt.value);
                if (!parsed.has_value()) {
                    return make_error_result(
                        AppConfigErrorCode::InvalidMarket,
                        ConfigValueSource::Cli,
                        opt.flag,
                        "Invalid market value for '--market'; expected 'spot' or 'futures' ('usdm-futures').");
                }
                market = *parsed;
                sources.market = ConfigValueSource::Cli;
                break;
            }
            case ValueOptionKind::Environment: {
                const auto parsed = parse_environment(opt.value);
                if (!parsed.has_value()) {
                    return make_error_result(
                        AppConfigErrorCode::InvalidEnvironment,
                        ConfigValueSource::Cli,
                        opt.flag,
                        "Invalid environment value for '--env'; expected 'spot-testnet', 'futures-testnet', or 'production'.");
                }
                environment = *parsed;
                sources.environment = ConfigValueSource::Cli;
                break;
            }
            case ValueOptionKind::Mode: {
                const auto parsed = parse_execution_mode(opt.value);
                if (!parsed.has_value()) {
                    return make_error_result(
                        AppConfigErrorCode::InvalidMode,
                        ConfigValueSource::Cli,
                        opt.flag,
                        "Invalid mode value for '--mode'; expected 'paper' or 'live'.");
                }
                mode = *parsed;
                sources.mode = ConfigValueSource::Cli;
                break;
            }
            case ValueOptionKind::Capital: {
                const auto parsed = parse_positive_capital_usd(opt.value);
                if (!parsed.has_value()) {
                    return make_error_result(
                        AppConfigErrorCode::InvalidCapital,
                        ConfigValueSource::Cli,
                        opt.flag,
                        "Invalid capital value for '--capital'; expected a finite positive number.");
                }
                capital = *parsed;
                sources.capital = ConfigValueSource::Cli;
                break;
            }
            case ValueOptionKind::DbPath: {
                auto parsed = parse_db_path(opt.value);
                if (!parsed.has_value()) {
                    return make_error_result(
                        AppConfigErrorCode::InvalidDbPath,
                        ConfigValueSource::Cli,
                        opt.flag,
                        "Invalid database path for '--db-path'; must be non-empty and contain no control characters.");
                }
                db_path = std::move(*parsed);
                sources.db_path = ConfigValueSource::Cli;
                break;
            }
        }
    }

    if (help_requested) {
        return make_help_result();
    }

    if (cli_allow_live_trading) {
        sources.allow_live_trading = ConfigValueSource::Cli;
    }

    // Phase 3: Read process environment only for fields not overridden by CLI.
    if (!market.has_value()) {
        if (const auto raw = invoke_env_lookup(env_lookup, AppConfig::kMarketEnvVar); raw.has_value()) {
            const auto parsed = parse_market_type(*raw);
            if (!parsed.has_value()) {
                return make_error_result(
                    AppConfigErrorCode::InvalidMarket,
                    ConfigValueSource::Environment,
                    AppConfig::kMarketEnvVar,
                    "Invalid market value in QUANTXCORE_MARKET; expected 'spot' or 'futures' ('usdm-futures').");
            }
            market = *parsed;
            sources.market = ConfigValueSource::Environment;
        }
    }

    if (!environment.has_value()) {
        if (const auto raw = invoke_env_lookup(env_lookup, AppConfig::kEnvironmentEnvVar); raw.has_value()) {
            const auto parsed = parse_environment(*raw);
            if (!parsed.has_value()) {
                return make_error_result(
                    AppConfigErrorCode::InvalidEnvironment,
                    ConfigValueSource::Environment,
                    AppConfig::kEnvironmentEnvVar,
                    "Invalid environment value in QUANTXCORE_ENVIRONMENT; expected 'spot-testnet', 'futures-testnet', or 'production'.");
            }
            environment = *parsed;
            sources.environment = ConfigValueSource::Environment;
        }
    }

    if (!mode.has_value()) {
        if (const auto raw = invoke_env_lookup(env_lookup, AppConfig::kModeEnvVar); raw.has_value()) {
            const auto parsed = parse_execution_mode(*raw);
            if (!parsed.has_value()) {
                return make_error_result(
                    AppConfigErrorCode::InvalidMode,
                    ConfigValueSource::Environment,
                    AppConfig::kModeEnvVar,
                    "Invalid mode value in QUANTXCORE_MODE; expected 'paper' or 'live'.");
            }
            mode = *parsed;
            sources.mode = ConfigValueSource::Environment;
        }
    }

    if (!capital.has_value()) {
        if (const auto raw = invoke_env_lookup(env_lookup, AppConfig::kCapitalEnvVar); raw.has_value()) {
            const auto parsed = parse_positive_capital_usd(*raw);
            if (!parsed.has_value()) {
                return make_error_result(
                    AppConfigErrorCode::InvalidCapital,
                    ConfigValueSource::Environment,
                    AppConfig::kCapitalEnvVar,
                    "Invalid capital value in QUANTXCORE_CAPITAL; expected a finite positive number.");
            }
            capital = *parsed;
            sources.capital = ConfigValueSource::Environment;
        }
    }

    if (!db_path.has_value()) {
        if (const auto raw = invoke_env_lookup(env_lookup, AppConfig::kDbPathEnvVar); raw.has_value()) {
            auto parsed = parse_db_path(*raw);
            if (!parsed.has_value()) {
                return make_error_result(
                    AppConfigErrorCode::InvalidDbPath,
                    ConfigValueSource::Environment,
                    AppConfig::kDbPathEnvVar,
                    "Invalid database path in QUANTXCORE_DB_PATH; must be non-empty and contain no control characters.");
            }
            db_path = std::move(*parsed);
            sources.db_path = ConfigValueSource::Environment;
        }
    }

    // Phase 4: Apply defaults (environment defaults to the selected market's Testnet).
    const MarketType resolved_market = market.value_or(MarketType::Spot);
    const Environment resolved_environment =
        environment.value_or(*try_default_environment_for(resolved_market));
    const ExecutionMode resolved_mode = mode.value_or(ExecutionMode::Paper);
    const double resolved_capital = capital.value_or(AppConfig::kDefaultAllocatedCapitalUsd);
    std::string resolved_db_path = db_path.value_or(std::string(AppConfig::kDefaultDbPath));

    // Phase 5: Cross-field invariants.
    const TradingConfig trading_config{resolved_market, resolved_environment};
    if (!trading_config.is_valid() || !try_resolve_binance_endpoints(trading_config).has_value()) {
        const ConfigValueSource conflict_source =
            (sources.market == ConfigValueSource::Cli || sources.environment == ConfigValueSource::Cli)
                ? ConfigValueSource::Cli
                : ConfigValueSource::Environment;
        return make_error_result(
            AppConfigErrorCode::IncompatibleMarketEnvironment,
            conflict_source,
            "trading_config",
            "Incompatible market and environment pair: market '" +
                std::string(to_string_view(resolved_market)) + "' cannot use environment '" +
                std::string(to_string_view(resolved_environment)) + "'.");
    }

    if (resolved_mode == ExecutionMode::Live && !cli_allow_live_trading) {
        const std::string_view mode_field =
            (sources.mode == ConfigValueSource::Cli) ? AppConfig::kModeFlag : AppConfig::kModeEnvVar;
        return make_error_result(
            AppConfigErrorCode::LiveTradingNotAllowed,
            sources.mode,
            mode_field,
            "LIVE execution mode requires the explicit CLI-only '--allow-live-trading' flag.");
    }

    AppConfig config{
        trading_config,
        resolved_mode,
        resolved_capital,
        std::move(resolved_db_path),
        cli_allow_live_trading,
    };

    return AppConfigParseResult{
        AppConfigParseStatus::Ok,
        std::move(config),
        sources,
        std::nullopt,
    };
}

} // namespace detail

/// Pure configuration parser accepting any const-iterable range of string-like CLI arguments
/// (excluding `argv[0]`).
///
/// Safety guarantees:
/// - Prvalue or proxy elements (e.g. `std::views::transform` returning `std::string`) are
///   materialized into owning storage before parsing so `std::string_view` references never dangle.
/// - Ranges of `const char*` / `char*` reject `nullptr` entries with `InvalidArgumentVector`.
/// - `--help` skips environment lookup and cross-field checks, while still rejecting CLI syntax
///   errors and invalid CLI option values consistently.
template <StringArgRange Args, EnvLookup Lookup = EmptyEnvLookup>
[[nodiscard]] inline AppConfigParseResult parse_app_config(
    const Args& args,
    const Lookup& env_lookup = EmptyEnvLookup{}) {
    using BareArgs = std::remove_cvref_t<Args>;
    if constexpr (std::is_same_v<BareArgs, std::span<const std::string_view>> ||
                  std::is_same_v<BareArgs, std::span<std::string_view>>) {
        return detail::parse_app_config_impl(std::span<const std::string_view>(args), env_lookup);
    } else {
        using Ref = std::ranges::range_reference_t<const Args>;
        using BareElem = std::remove_cvref_t<Ref>;
        using NoRefElem = std::remove_reference_t<Ref>;
        constexpr bool kIsForwardRange = std::ranges::forward_range<const Args>;
        constexpr bool kIsCStringPointer =
            std::is_same_v<BareElem, const char*> || std::is_same_v<BareElem, char*>;
        constexpr bool kIsCharArrayLvalue =
            std::is_lvalue_reference_v<Ref> &&
            std::is_bounded_array_v<NoRefElem> &&
            std::is_same_v<std::remove_cv_t<std::remove_extent_t<NoRefElem>>, char>;
        constexpr bool kCanViewWithoutMaterializing =
            kIsForwardRange &&
            (std::is_same_v<BareElem, std::string_view> ||
             (std::is_lvalue_reference_v<Ref> && std::is_same_v<BareElem, std::string>) ||
             kIsCharArrayLvalue);

        if constexpr (kIsCStringPointer) {
            if constexpr (kIsForwardRange) {
                std::vector<std::string_view> views;
                if constexpr (std::ranges::sized_range<const Args>) {
                    views.reserve(std::ranges::size(args));
                }
                std::size_t index = 0;
                for (const auto* arg : args) {
                    if (arg == nullptr) {
                        return detail::make_error_result(
                            AppConfigErrorCode::InvalidArgumentVector,
                            ConfigValueSource::Cli,
                            "args",
                            "Null argument entry in CLI arguments at index " +
                                std::to_string(index) + ".");
                    }
                    views.emplace_back(arg);
                    ++index;
                }
                return detail::parse_app_config_impl(
                    std::span<const std::string_view>(views), env_lookup);
            } else {
                std::vector<std::string> owned;
                if constexpr (std::ranges::sized_range<const Args>) {
                    owned.reserve(std::ranges::size(args));
                }
                std::size_t index = 0;
                for (const auto* arg : args) {
                    if (arg == nullptr) {
                        return detail::make_error_result(
                            AppConfigErrorCode::InvalidArgumentVector,
                            ConfigValueSource::Cli,
                            "args",
                            "Null argument entry in CLI arguments at index " +
                                std::to_string(index) + ".");
                    }
                    owned.emplace_back(arg);
                    ++index;
                }
                std::vector<std::string_view> views;
                views.reserve(owned.size());
                for (const auto& str : owned) {
                    views.emplace_back(str);
                }
                return detail::parse_app_config_impl(
                    std::span<const std::string_view>(views), env_lookup);
            }
        } else if constexpr (kCanViewWithoutMaterializing) {
            std::vector<std::string_view> views;
            if constexpr (std::ranges::sized_range<const Args>) {
                views.reserve(std::ranges::size(args));
            }
            for (const auto& arg : args) {
                views.emplace_back(arg);
            }
            return detail::parse_app_config_impl(
                std::span<const std::string_view>(views), env_lookup);
        } else {
            // Materialize prvalue / proxy elements into owning storage so views never dangle.
            std::vector<std::string> owned;
            if constexpr (std::ranges::sized_range<const Args>) {
                owned.reserve(std::ranges::size(args));
            }
            for (decltype(auto) arg : args) {
                const std::string_view sv(arg);
                owned.emplace_back(sv);
            }
            std::vector<std::string_view> views;
            views.reserve(owned.size());
            for (const auto& str : owned) {
                views.emplace_back(str);
            }
            return detail::parse_app_config_impl(
                std::span<const std::string_view>(views), env_lookup);
        }
    }
}

/// Pure configuration parser accepting a braced initializer list of CLI arguments (excluding `argv[0]`).
template <EnvLookup Lookup = EmptyEnvLookup>
[[nodiscard]] inline AppConfigParseResult parse_app_config(
    std::initializer_list<std::string_view> args,
    const Lookup& env_lookup = EmptyEnvLookup{}) {
    return detail::parse_app_config_impl(
        std::span<const std::string_view>(args.begin(), args.size()), env_lookup);
}

/// Pure configuration parser accepting `main(int argc, char* argv[])` arguments.
///
/// Treats `argv[0]` as the program name and parses `argv[1 .. argc-1]`.
template <EnvLookup Lookup = EmptyEnvLookup>
[[nodiscard]] inline AppConfigParseResult parse_app_config(
    int argc,
    const char* const* argv,
    const Lookup& env_lookup = EmptyEnvLookup{}) {
    if (argc < 0) {
        return detail::make_error_result(
            AppConfigErrorCode::InvalidArgumentVector,
            ConfigValueSource::Cli,
            "argc",
            "Negative argument count (argc < 0).");
    }
    if (argc == 0) {
        return detail::parse_app_config_impl(std::span<const std::string_view>{}, env_lookup);
    }
    if (argv == nullptr) {
        return detail::make_error_result(
            AppConfigErrorCode::InvalidArgumentVector,
            ConfigValueSource::Cli,
            "argv",
            "Null argument vector (argv == nullptr) with non-zero argc.");
    }

    std::vector<std::string_view> views;
    views.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) {
            return detail::make_error_result(
                AppConfigErrorCode::InvalidArgumentVector,
                ConfigValueSource::Cli,
                "argv",
                "Null argument entry in argv at index " + std::to_string(i) + ".");
        }
        views.emplace_back(argv[i]);
    }
    return detail::parse_app_config_impl(std::span<const std::string_view>(views), env_lookup);
}

} // namespace QuantXCore::config
