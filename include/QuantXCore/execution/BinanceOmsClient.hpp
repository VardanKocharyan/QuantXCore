#ifndef QUANTXCORE_BINANCE_OMS_CLIENT_HPP
#define QUANTXCORE_BINANCE_OMS_CLIENT_HPP

#include <chrono>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <nlohmann/json.hpp>

#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/utils/HttpRetryPolicy.hpp"
#include "QuantXCore/utils/HttpTimeoutConfig.hpp"

namespace QuantXCore::utils {
class DnsResolverService;
}

namespace quantxcore::execution {

/// Machine-readable error classification for OMS REST requests and payload parsing.
enum class OmsErrorCode {
    TimeoutError,       ///< Bounded DNS, connect, TLS handshake, HTTP write, or HTTP read timeout expired
    CancelledError,     ///< Request cancelled via std::stop_token, client cancel_all(), or local abort/shutdown (e.g. client/resolver shutdown)
    TlsError,           ///< TLS configuration, handshake, certificate, or hostname verification failure
    NetworkError,       ///< DNS resolution, TCP connect, or transport I/O failure
    HttpError,          ///< Non-200 HTTP status returned by the exchange
    JsonParseError,     ///< Response body is empty or not valid JSON
    SchemaError,        ///< Valid JSON, but missing required fields, wrong types, or invalid structure
    AssetNotFound,      ///< Valid balances payload, but requested asset is absent
    NumericParseError,  ///< Malformed numeric text, trailing characters, overflow/underflow, NaN, or infinity
    ValidationError,    ///< Validly parsed values violating semantic constraints (e.g. negative balance or invalid asset)
    UnsupportedMarket,  ///< Requested OMS operation is not supported for the configured MarketType
};

[[nodiscard]] constexpr std::string_view to_string(OmsErrorCode code) noexcept {
    switch (code) {
        case OmsErrorCode::TimeoutError:
            return "TimeoutError";
        case OmsErrorCode::CancelledError:
            return "CancelledError";
        case OmsErrorCode::TlsError:
            return "TlsError";
        case OmsErrorCode::NetworkError:
            return "NetworkError";
        case OmsErrorCode::HttpError:
            return "HttpError";
        case OmsErrorCode::JsonParseError:
            return "JsonParseError";
        case OmsErrorCode::SchemaError:
            return "SchemaError";
        case OmsErrorCode::AssetNotFound:
            return "AssetNotFound";
        case OmsErrorCode::NumericParseError:
            return "NumericParseError";
        case OmsErrorCode::ValidationError:
            return "ValidationError";
        case OmsErrorCode::UnsupportedMarket:
            return "UnsupportedMarket";
    }
    return "Unknown";
}

/// Structured error returned by BinanceOmsClient operations and parsers.
struct OmsError {
    OmsErrorCode code{OmsErrorCode::NetworkError};
    std::string message;
    std::optional<unsigned int> http_status{std::nullopt};
    std::optional<std::int64_t> exchange_code{std::nullopt};
    std::optional<std::string> field{std::nullopt};
    std::optional<QuantXCore::utils::HttpErrorCategory> http_category{std::nullopt};
    std::optional<std::chrono::milliseconds> retry_after{std::nullopt};
    std::optional<QuantXCore::utils::RateLimitInfo> rate_limit{std::nullopt};
    std::uint32_t attempts{0};

    [[nodiscard]] bool operator==(const OmsError&) const = default;
};

/// Atomic result type holding either a parsed value `T` or a structured `OmsError`.
template <typename T>
    requires(!std::same_as<std::remove_cvref_t<T>, OmsError>)
class OmsResult {
public:
    [[nodiscard]] static OmsResult success(T value) {
        return OmsResult(std::in_place_type<T>, std::move(value));
    }

    [[nodiscard]] static OmsResult failure(OmsError error) {
        return OmsResult(std::in_place_type<OmsError>, std::move(error));
    }

    [[nodiscard]] bool ok() const noexcept {
        return std::holds_alternative<T>(storage_);
    }

    [[nodiscard]] bool has_error() const noexcept {
        return std::holds_alternative<OmsError>(storage_);
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return ok();
    }

    [[nodiscard]] const T& value() const& {
        return std::get<T>(storage_);
    }

    [[nodiscard]] T& value() & {
        return std::get<T>(storage_);
    }

    [[nodiscard]] T&& value() && {
        return std::get<T>(std::move(storage_));
    }

    [[nodiscard]] const OmsError& error() const& {
        return std::get<OmsError>(storage_);
    }

    [[nodiscard]] OmsError& error() & {
        return std::get<OmsError>(storage_);
    }

    [[nodiscard]] OmsError&& error() && {
        return std::get<OmsError>(std::move(storage_));
    }

private:
    template <typename U, typename... Args>
    explicit OmsResult(std::in_place_type_t<U> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    std::variant<T, OmsError> storage_;
};

using BalanceResult = OmsResult<double>;

/// Atomically parses and validates a Binance Spot account payload JSON object
/// for the requested asset's free balance. Never collapses errors to 0.0.
[[nodiscard]] BalanceResult parse_account_balance(
    const nlohmann::json& data,
    std::string_view asset = "USDT");

/// Atomically parses and validates a raw Binance Spot account JSON response string
/// for the requested asset's free balance. Never collapses errors to 0.0.
[[nodiscard]] BalanceResult parse_account_balance_json(
    std::string_view payload,
    std::string_view asset = "USDT");

enum class OrderSide { BUY, SELL };
enum class OrderType { LIMIT, MARKET };
enum class TimeInForce { GTC, IOC, FOK };

struct OrderRequest {
    std::string symbol;
    OrderSide side;
    OrderType type;
    double quantity;
    double price{0.0};
    TimeInForce time_in_force{TimeInForce::GTC};
    std::string client_order_id;
};

struct OrderResponse {
    bool success{false};
    int64_t order_id{0};
    std::string client_order_id;
    std::string status;
    double executed_qty{0.0};
    double cumulative_quote_qty{0.0};
    std::string raw_response;
    std::optional<OmsError> error{std::nullopt};
};

/// Formats a strictly positive finite `double` as an exact, locale-independent
/// fixed-point ASCII decimal string without rounding, truncation, or exchange
/// quantization.
///
/// Enforces:
/// - finite value >= 1e-8 (rejects NaN, +/-inf, <= 0, -0.0, and values < 1e-8)
/// - shortest fixed-point `std::to_chars` representation (no precision argument)
/// - at most 8 fractional digits
/// - at most 32 formatted ASCII characters (accepts 1e31, rejects 1e32)
/// - bit-exact IEEE-754 round-trip via `std::from_chars`
[[nodiscard]] std::optional<std::string> format_exact_decimal_ascii(double value);

/// Atomically parses and validates a Binance Spot order response JSON object.
/// On failure, all parsed response fields remain default-initialized and `error`
/// describes the exact failure classification and field.
[[nodiscard]] OrderResponse parse_order_response(const nlohmann::json& data);

/// Atomically parses and validates a raw Binance Spot order JSON response string.
/// Preserves `payload` verbatim in `raw_response` on both success and failure.
[[nodiscard]] OrderResponse parse_order_response_json(std::string_view payload);

class BinanceOmsClient;

namespace detail {

// Internal connection override for deterministic offline TLS/HTTPS tests.
// Leaves TLS peer verification and hostname verification unconditionally enabled.
struct OmsClientConnectionOverride {
    std::string connect_host;
    std::string connect_port;
    std::optional<std::string> tls_server_host = std::nullopt;
    std::optional<std::filesystem::path> ca_bundle_path = std::nullopt;
    bool use_system_ca{false};
    std::optional<QuantXCore::utils::HttpTimeoutConfig> timeouts = std::nullopt;
    std::optional<std::chrono::milliseconds> simulated_dns_delay = std::nullopt;
    std::optional<std::chrono::milliseconds> simulated_connect_delay = std::nullopt;
    std::shared_ptr<QuantXCore::utils::DnsResolverService> custom_dns_resolver{nullptr};
    bool force_timeout_before_dns_completion{false};
    bool force_timeout_before_connect_completion{false};
    bool force_timeout_before_handshake_completion{false};
    bool force_hmac_failure{false};
    std::optional<QuantXCore::utils::HttpRetryPolicy> retry_policy = std::nullopt;
};

std::unique_ptr<BinanceOmsClient> make_binance_oms_client_for_test(
    std::string api_key,
    std::string api_secret,
    QuantXCore::config::TradingConfig config,
    OmsClientConnectionOverride override_opts);

std::unique_ptr<BinanceOmsClient> make_binance_oms_client_for_test(
    std::string api_key,
    std::string api_secret,
    std::string host,
    std::string port,
    OmsClientConnectionOverride override_opts);

} // namespace detail

// Binance REST OMS client with centralized endpoint resolution and MD-06 TLS verification.
//
// Market support (MD-07.5):
// - Spot TradingConfig (SpotTestnet, Production) and custom-host constructors execute
//   Spot REST OMS operations (/api/v3/order, /api/v3/account).
// - Constructing with a valid MarketType::UsdMFutures TradingConfig succeeds and resolves
//   the Futures REST endpoint metadata via BinanceEndpoints (trading_config(),
//   resolved_endpoint()), but all OMS operations (place_order, cancel_order, query_order,
//   get_account_balance) fail closed at operation time with OmsErrorCode::UnsupportedMarket
//   (field="market_type", attempts=0) before signing, retry, DNS, TCP, TLS, or HTTP I/O.
class BinanceOmsClient {
public:
    BinanceOmsClient(std::string api_key,
                     std::string api_secret,
                     QuantXCore::config::TradingConfig config = {},
                     QuantXCore::utils::HttpTimeoutConfig timeouts = {},
                     QuantXCore::utils::HttpRetryPolicy retry_policy = {});
    BinanceOmsClient(std::string api_key,
                     std::string api_secret,
                     std::string host,
                     std::string port,
                     QuantXCore::utils::HttpTimeoutConfig timeouts = {},
                     QuantXCore::utils::HttpRetryPolicy retry_policy = {});
    template <typename Host>
        requires std::convertible_to<Host, std::string_view>
    BinanceOmsClient(std::string api_key,
                     std::string api_secret,
                     Host&& host)
        : BinanceOmsClient(std::move(api_key),
                           std::move(api_secret),
                           std::string(std::forward<Host>(host)),
                           "443") {}
    // Cancels and drains already in-flight requests before destroying internal TLS/DNS
    // resources. Callers must not initiate new calls concurrently with destroying the client.
    ~BinanceOmsClient();

    // Send New Order (POST /api/v3/order).
    // Fails closed with OmsErrorCode::UnsupportedMarket when configured for MarketType::UsdMFutures.
    OrderResponse place_order(const OrderRequest& req, std::stop_token stop_token = {});

    // Cancel Order (DELETE /api/v3/order).
    // Fails closed with OmsErrorCode::UnsupportedMarket when configured for MarketType::UsdMFutures.
    OrderResponse cancel_order(const std::string& symbol,
                               int64_t order_id,
                               std::stop_token stop_token = {});

    // Query Order Status (GET /api/v3/order).
    // Fails closed with OmsErrorCode::UnsupportedMarket when configured for MarketType::UsdMFutures.
    OrderResponse query_order(const std::string& symbol,
                              int64_t order_id,
                              std::stop_token stop_token = {});

    // Get Account Balance (GET /api/v3/account) -> Returns requested asset free balance
    // or a structured OmsError on unsupported market, transport, HTTP, JSON, schema,
    // numeric, or validation failure.
    [[nodiscard]] BalanceResult get_account_balance(const std::string& asset = "USDT",
                                                    std::stop_token stop_token = {});

    void set_timeouts(QuantXCore::utils::HttpTimeoutConfig timeouts);
    [[nodiscard]] QuantXCore::utils::HttpTimeoutConfig timeouts() const;

    void set_retry_policy(QuantXCore::utils::HttpRetryPolicy retry_policy);
    [[nodiscard]] QuantXCore::utils::HttpRetryPolicy retry_policy() const;

    // Cancels all currently in-flight requests on this client instance without
    // affecting subsequent requests.
    void cancel_all() noexcept;

    [[nodiscard]] std::optional<QuantXCore::config::TradingConfig> trading_config() const noexcept;

    // Non-owning views into the client's immutable endpoint strings; valid only
    // while this BinanceOmsClient instance remains alive.
    [[nodiscard]] QuantXCore::config::Endpoint resolved_endpoint() const noexcept;

    // Utility: HMAC-SHA256 Signer
    static std::string hmac_sha256(const std::string& secret, const std::string& payload);

private:
    class Impl;
    struct TestConstructorTag {};
    std::unique_ptr<Impl> impl_;

    friend std::unique_ptr<BinanceOmsClient> detail::make_binance_oms_client_for_test(
        std::string api_key,
        std::string api_secret,
        QuantXCore::config::TradingConfig config,
        detail::OmsClientConnectionOverride override_opts);

    friend std::unique_ptr<BinanceOmsClient> detail::make_binance_oms_client_for_test(
        std::string api_key,
        std::string api_secret,
        std::string host,
        std::string port,
        detail::OmsClientConnectionOverride override_opts);

public:
    BinanceOmsClient(TestConstructorTag, std::unique_ptr<Impl> impl);
};

} // namespace quantxcore::execution

#endif // QUANTXCORE_BINANCE_OMS_CLIENT_HPP
