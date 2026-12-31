#ifndef QUANTXCORE_BINANCE_REST_CLIENT_HPP
#define QUANTXCORE_BINANCE_REST_CLIENT_HPP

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

#include <nlohmann/json.hpp>

#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/OrderBookSync.hpp"
#include "QuantXCore/utils/HttpRetryPolicy.hpp"
#include "QuantXCore/utils/HttpTimeoutConfig.hpp"

namespace QuantXCore::utils {
class DnsResolverService;
}

namespace quantxcore::data {

/// Machine-readable error classification for Market Data REST requests and parsing.
enum class RestErrorCode {
    TimeoutError,       ///< Bounded DNS, connect, TLS handshake, HTTP write, or HTTP read timeout expired
    CancelledError,     ///< Request cancelled via std::stop_token, client cancel_all(), or local abort/shutdown (e.g. client/resolver shutdown)
    TlsError,           ///< TLS configuration, handshake, certificate, or hostname verification failure
    NetworkError,       ///< DNS resolution, TCP connect, or transport I/O failure
    HttpError,          ///< Non-200 HTTP status returned by the server
    JsonParseError,     ///< Response body is empty or not valid JSON
    SchemaError,        ///< Valid JSON, but missing required fields, wrong types, or invalid structure
    NumericParseError,  ///< Malformed numeric text, trailing characters, overflow/underflow, NaN, or infinity
    ValidationError,    ///< Validly parsed values violating semantic constraints (e.g. non-positive price/qty/ID or invalid metadata)
};

[[nodiscard]] constexpr std::string_view to_string(RestErrorCode code) noexcept {
    switch (code) {
        case RestErrorCode::TimeoutError:
            return "TimeoutError";
        case RestErrorCode::CancelledError:
            return "CancelledError";
        case RestErrorCode::TlsError:
            return "TlsError";
        case RestErrorCode::NetworkError:
            return "NetworkError";
        case RestErrorCode::HttpError:
            return "HttpError";
        case RestErrorCode::JsonParseError:
            return "JsonParseError";
        case RestErrorCode::SchemaError:
            return "SchemaError";
        case RestErrorCode::NumericParseError:
            return "NumericParseError";
        case RestErrorCode::ValidationError:
            return "ValidationError";
    }
    return "Unknown";
}

/// Structured error returned by BinanceRestClient and snapshot parsing helpers.
struct RestError {
    RestErrorCode code{RestErrorCode::NetworkError};
    std::string message;
    std::optional<unsigned int> http_status{std::nullopt};
    std::optional<std::int64_t> exchange_code{std::nullopt};
    std::optional<std::string> field{std::nullopt};
    std::optional<QuantXCore::utils::HttpErrorCategory> http_category{std::nullopt};
    std::optional<std::chrono::milliseconds> retry_after{std::nullopt};
    std::optional<QuantXCore::utils::RateLimitInfo> rate_limit{std::nullopt};
    std::uint32_t attempts{0};

    [[nodiscard]] bool operator==(const RestError&) const = default;
};

/// Atomic result type holding either a parsed value `T` or a structured `RestError`.
template <typename T>
    requires(!std::same_as<std::remove_cvref_t<T>, RestError>)
class RestResult {
public:
    [[nodiscard]] static RestResult success(T value) {
        return RestResult(std::in_place_type<T>, std::move(value));
    }

    [[nodiscard]] static RestResult failure(RestError error) {
        return RestResult(std::in_place_type<RestError>, std::move(error));
    }

    [[nodiscard]] bool ok() const noexcept {
        return std::holds_alternative<T>(storage_);
    }

    [[nodiscard]] bool has_error() const noexcept {
        return std::holds_alternative<RestError>(storage_);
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

    [[nodiscard]] const RestError& error() const& {
        return std::get<RestError>(storage_);
    }

    [[nodiscard]] RestError& error() & {
        return std::get<RestError>(storage_);
    }

    [[nodiscard]] RestError&& error() && {
        return std::get<RestError>(std::move(storage_));
    }

private:
    template <typename U, typename... Args>
    explicit RestResult(std::in_place_type_t<U> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    std::variant<T, RestError> storage_;
};

using DepthSnapshotResult = RestResult<QuantXCore::data::DepthSnapshot>;

/// Atomically parses and validates a Binance REST L2 depth snapshot JSON object.
/// On any schema, numeric parsing, or value validation error, returns a RestError without exposing partial data.
[[nodiscard]] DepthSnapshotResult parse_depth_snapshot(
    const nlohmann::json& data,
    std::string_view symbol = {},
    std::optional<std::int64_t> received_time_ms = std::nullopt);

/// Atomically parses and validates a raw Binance REST L2 depth snapshot JSON string.
/// On any JSON, schema, numeric parsing, or value validation error, returns a RestError without exposing partial data.
[[nodiscard]] DepthSnapshotResult parse_depth_snapshot_json(
    std::string_view payload,
    std::string_view symbol = {},
    std::optional<std::int64_t> received_time_ms = std::nullopt);

class BinanceRestClient;

namespace detail {

// Internal connection override for deterministic offline TLS/HTTPS tests.
// Leaves TLS peer verification and hostname verification unconditionally enabled.
struct RestClientConnectionOverride {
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
    std::optional<QuantXCore::utils::HttpRetryPolicy> retry_policy = std::nullopt;
};

std::unique_ptr<BinanceRestClient> make_binance_rest_client_for_test(
    QuantXCore::config::TradingConfig config,
    RestClientConnectionOverride override_opts);

std::unique_ptr<BinanceRestClient> make_binance_rest_client_for_test(
    std::string host,
    std::string port,
    RestClientConnectionOverride override_opts);

} // namespace detail

class BinanceRestClient {
public:
    explicit BinanceRestClient(
        QuantXCore::config::TradingConfig config = {},
        QuantXCore::utils::HttpTimeoutConfig timeouts = {},
        QuantXCore::utils::HttpRetryPolicy retry_policy = {});
    explicit BinanceRestClient(
        std::string host,
        std::string port = "443",
        std::string depth_snapshot_path = "/api/v3/depth",
        QuantXCore::utils::HttpTimeoutConfig timeouts = {},
        QuantXCore::utils::HttpRetryPolicy retry_policy = {});
    // Cancels and drains already in-flight requests before destroying internal TLS/DNS
    // resources. Callers must not initiate new calls concurrently with destroying the client.
    ~BinanceRestClient();

    // Fetch L2 Order Book Snapshot using the resolved depth snapshot path
    // (GET /api/v3/depth for Spot, GET /fapi/v1/depth for USD-M Futures).
    [[nodiscard]] DepthSnapshotResult fetch_order_book_snapshot(
        const std::string& symbol,
        int limit = 1000,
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
    // while this BinanceRestClient instance remains alive.
    [[nodiscard]] QuantXCore::config::Endpoint resolved_endpoint() const noexcept;
    [[nodiscard]] std::string_view depth_snapshot_path() const noexcept;

private:
    class Impl;
    struct TestConstructorTag {};
    std::unique_ptr<Impl> impl_;

    friend std::unique_ptr<BinanceRestClient> detail::make_binance_rest_client_for_test(
        QuantXCore::config::TradingConfig config,
        detail::RestClientConnectionOverride override_opts);

    friend std::unique_ptr<BinanceRestClient> detail::make_binance_rest_client_for_test(
        std::string host,
        std::string port,
        detail::RestClientConnectionOverride override_opts);

public:
    BinanceRestClient(TestConstructorTag, std::unique_ptr<Impl> impl);
};

} // namespace quantxcore::data

#endif // QUANTXCORE_BINANCE_REST_CLIENT_HPP
