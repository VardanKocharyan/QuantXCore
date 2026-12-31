#include "QuantXCore/data/BinanceRestClient.hpp"
#include "QuantXCore/utils/EndpointValidation.hpp"
#include "QuantXCore/utils/HttpsTransport.hpp"
#include "QuantXCore/utils/TlsUtils.hpp"

#include <boost/beast/http.hpp>

#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace quantxcore::data {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;

namespace {

// Unix epoch millisecond bounds matching BinanceEventParser:
//   [2001-09-09T01:46:40.000Z, 2100-01-01T00:00:00.000Z]
constexpr std::int64_t kMinEpochMs = 1'000'000'000'000LL;
constexpr std::int64_t kMaxEpochMs = 4'102'444'800'000LL;
constexpr std::size_t kMaxErrorBodySnippetBytes = 256;
constexpr std::size_t kMaxRequestSymbolLength = 32;
constexpr int kMinSpotDepthLimit = 1;
constexpr int kMaxSpotDepthLimit = 5000;
constexpr std::string_view kSpotDepthSnapshotPath = "/api/v3/depth";
constexpr std::string_view kFuturesDepthSnapshotPath = "/fapi/v1/depth";

[[nodiscard]] std::string_view validate_depth_snapshot_path(std::string_view path) {
    if (path == kSpotDepthSnapshotPath) {
        return kSpotDepthSnapshotPath;
    }
    if (path == kFuturesDepthSnapshotPath) {
        return kFuturesDepthSnapshotPath;
    }
    throw std::invalid_argument(
        "Invalid Binance depth snapshot path: must be exactly '/api/v3/depth' or '/fapi/v1/depth'.");
}

[[nodiscard]] constexpr bool is_valid_timestamp_ms(std::int64_t value) noexcept {
    return value >= kMinEpochMs && value <= kMaxEpochMs;
}

[[nodiscard]] bool is_valid_request_symbol(std::string_view symbol) noexcept {
    if (symbol.empty() || symbol.size() > kMaxRequestSymbolLength) {
        return false;
    }
    for (const char c : symbol) {
        const bool is_upper = (c >= 'A' && c <= 'Z');
        const bool is_digit = (c >= '0' && c <= '9');
        const bool is_sep = (c == '_' || c == '-');
        if (!is_upper && !is_digit && !is_sep) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool is_valid_spot_depth_limit(int limit) noexcept {
    return limit >= kMinSpotDepthLimit && limit <= kMaxSpotDepthLimit;
}

[[nodiscard]] constexpr bool is_valid_futures_depth_limit(int limit) noexcept {
    switch (limit) {
        case 5:
        case 10:
        case 20:
        case 50:
        case 100:
        case 500:
        case 1000:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] std::string format_int_ascii(int value) {
    std::array<char, 16> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (ec != std::errc{}) {
        return std::to_string(value);
    }
    return std::string(buffer.data(), static_cast<std::size_t>(ptr - buffer.data()));
}

[[nodiscard]] bool is_valid_symbol_metadata(std::string_view symbol) noexcept {
    if (symbol.empty()) {
        return false;
    }
    for (const char c : symbol) {
        const auto uc = static_cast<unsigned char>(c);
        // Require printable non-whitespace ASCII (0x21-0x7E); matches BinanceEventParser/OrderBookSync.
        if (uc <= 0x20U || uc >= 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string bound_error_snippet(std::string_view text) {
    if (text.size() <= kMaxErrorBodySnippetBytes) {
        return std::string(text);
    }
    std::string bounded(text.data(), kMaxErrorBodySnippetBytes);
    bounded += "...";
    return bounded;
}

[[nodiscard]] RestError make_field_error(
    RestErrorCode code, std::string message, std::string field) {
    return RestError{
        code,
        std::move(message),
        std::nullopt,
        std::nullopt,
        std::move(field),
    };
}

[[nodiscard]] bool read_unsigned_field(
    const nlohmann::json& value,
    std::string_view field,
    std::uint64_t& out,
    RestError& error) {
    if (value.is_number_unsigned()) {
        out = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) {
            error = make_field_error(
                RestErrorCode::ValidationError,
                std::string(field) + " must be non-negative",
                std::string(field));
            return false;
        }
        out = static_cast<std::uint64_t>(signed_value);
        return true;
    }
    error = make_field_error(
        RestErrorCode::SchemaError,
        std::string(field) + " must be an integer",
        std::string(field));
    return false;
}

[[nodiscard]] bool read_timestamp_field(
    const nlohmann::json& value,
    std::string_view field,
    std::int64_t& out,
    RestError& error) {
    std::uint64_t raw{};
    if (!read_unsigned_field(value, field, raw, error)) {
        return false;
    }
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        error = make_field_error(
            RestErrorCode::ValidationError,
            std::string(field) + " timestamp exceeds int64 range",
            std::string(field));
        return false;
    }
    const auto candidate = static_cast<std::int64_t>(raw);
    if (!is_valid_timestamp_ms(candidate)) {
        error = make_field_error(
            RestErrorCode::ValidationError,
            std::string(field) + " timestamp is outside valid Unix epoch millisecond bounds",
            std::string(field));
        return false;
    }
    out = candidate;
    return true;
}

[[nodiscard]] bool read_positive_decimal_string(
    const nlohmann::json& value,
    std::string_view field,
    double& out,
    RestError& error) {
    if (!value.is_string()) {
        error = make_field_error(
            RestErrorCode::SchemaError,
            std::string(field) + " must be a decimal string",
            std::string(field));
        return false;
    }

    const std::string& text = value.get_ref<const std::string&>();
    if (text.empty()) {
        error = make_field_error(
            RestErrorCode::NumericParseError,
            std::string(field) + " must not be empty",
            std::string(field));
        return false;
    }

    double parsed = 0.0;
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, std::chars_format::general);
    if (ec == std::errc::result_out_of_range) {
        error = make_field_error(
            RestErrorCode::NumericParseError,
            std::string(field) + " numeric value overflows or underflows double range",
            std::string(field));
        return false;
    }
    if (ec != std::errc{} || ptr != end || !std::isfinite(parsed)) {
        error = make_field_error(
            RestErrorCode::NumericParseError,
            std::string(field) + " is not a valid finite decimal number",
            std::string(field));
        return false;
    }

    if (parsed <= 0.0 || std::signbit(parsed)) {
        error = make_field_error(
            RestErrorCode::ValidationError,
            std::string(field) + " must be strictly positive",
            std::string(field));
        return false;
    }

    out = parsed;
    return true;
}

[[nodiscard]] bool read_levels(
    const nlohmann::json& value,
    std::string_view side_name,
    std::vector<QuantXCore::data::DepthLevel>& out,
    RestError& error) {
    if (!value.is_array()) {
        error = make_field_error(
            RestErrorCode::SchemaError,
            std::string(side_name) + " must be an array",
            std::string(side_name));
        return false;
    }

    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto& item = value[i];
        const std::string level_field = std::string(side_name) + "[" + std::to_string(i) + "]";
        if (!item.is_array() || item.size() != 2) {
            error = make_field_error(
                RestErrorCode::SchemaError,
                level_field + " must be a 2-element [price, quantity] array",
                level_field);
            return false;
        }

        QuantXCore::data::DepthLevel level{};
        if (!read_positive_decimal_string(item[0], level_field + "[0]", level.price, error) ||
            !read_positive_decimal_string(item[1], level_field + "[1]", level.quantity, error)) {
            return false;
        }
        out.push_back(level);
    }

    return true;
}

[[nodiscard]] constexpr RestErrorCode map_transport_error_code(
    QuantXCore::utils::HttpsErrorCode code) noexcept {
    switch (code) {
        case QuantXCore::utils::HttpsErrorCode::TimeoutError:
            return RestErrorCode::TimeoutError;
        case QuantXCore::utils::HttpsErrorCode::CancelledError:
            return RestErrorCode::CancelledError;
        case QuantXCore::utils::HttpsErrorCode::TlsError:
            return RestErrorCode::TlsError;
        case QuantXCore::utils::HttpsErrorCode::NetworkError:
            return RestErrorCode::NetworkError;
    }
    return RestErrorCode::NetworkError;
}

[[nodiscard]] RestError make_http_error(
    unsigned int status,
    std::string_view body,
    std::optional<QuantXCore::utils::HttpErrorCategory> category,
    std::optional<std::chrono::milliseconds> retry_after,
    std::optional<QuantXCore::utils::RateLimitInfo> rate_limit,
    std::uint32_t attempts,
    bool retry_after_exceeded_max) {
    RestError err;
    err.code = RestErrorCode::HttpError;
    err.http_status = status;
    err.http_category = category.value_or(QuantXCore::utils::classify_http_status(status));
    err.retry_after = retry_after;
    err.rate_limit = std::move(rate_limit);
    err.attempts = attempts;

    std::string detail;
    if (!body.empty()) {
        try {
            const auto parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
            if (!parsed.is_discarded() && parsed.is_object()) {
                if (const auto code_it = parsed.find("code"); code_it != parsed.end()) {
                    if (code_it->is_number_unsigned()) {
                        const auto unsigned_code = code_it->get<std::uint64_t>();
                        if (unsigned_code <=
                            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                            err.exchange_code = static_cast<std::int64_t>(unsigned_code);
                        }
                    } else if (code_it->is_number_integer()) {
                        err.exchange_code = code_it->get<std::int64_t>();
                    }
                }
                if (const auto msg_it = parsed.find("msg");
                    msg_it != parsed.end() && msg_it->is_string()) {
                    detail = bound_error_snippet(msg_it->get_ref<const std::string&>());
                }
            }
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception&) {
            // Fall through to raw body snippet below.
        }

        if (detail.empty()) {
            detail = bound_error_snippet(body);
        }
    }

    err.message = "HTTP status " + std::to_string(status);
    if (err.exchange_code.has_value()) {
        err.message += " (Binance code " + std::to_string(*err.exchange_code) + ")";
    }
    if (!detail.empty()) {
        err.message += ": " + detail;
    }
    if (retry_after_exceeded_max && err.retry_after.has_value()) {
        err.message += "; Retry-After " + std::to_string(err.retry_after->count()) +
                       "ms exceeds configured max_retry_after";
    }
    return err;
}

} // namespace

DepthSnapshotResult parse_depth_snapshot(
    const nlohmann::json& data,
    std::string_view symbol,
    std::optional<std::int64_t> received_time_ms) {
    try {
        if (!symbol.empty() && !is_valid_symbol_metadata(symbol)) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::ValidationError,
                "symbol must be printable non-whitespace ASCII",
                "symbol"));
        }

        if (received_time_ms.has_value() && !is_valid_timestamp_ms(*received_time_ms)) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::ValidationError,
                "received_time_ms is outside valid Unix epoch millisecond bounds",
                "received_time_ms"));
        }

        if (!data.is_object()) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::SchemaError,
                "Depth snapshot payload must be a JSON object",
                "$"));
        }

        // Parse into a local candidate so any failure leaves no partial snapshot exposed.
        QuantXCore::data::DepthSnapshot candidate;
        RestError error;

        const auto last_update_it = data.find("lastUpdateId");
        if (last_update_it == data.end()) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::SchemaError,
                "Missing required field 'lastUpdateId'",
                "lastUpdateId"));
        }
        if (!read_unsigned_field(*last_update_it, "lastUpdateId", candidate.last_update_id, error)) {
            return DepthSnapshotResult::failure(std::move(error));
        }
        if (candidate.last_update_id == 0) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::ValidationError,
                "lastUpdateId must be strictly positive",
                "lastUpdateId"));
        }

        if (const auto event_time_it = data.find("E"); event_time_it != data.end()) {
            std::int64_t event_time{};
            if (!read_timestamp_field(*event_time_it, "E", event_time, error)) {
                return DepthSnapshotResult::failure(std::move(error));
            }
            candidate.event_time_ms = event_time;
        }

        if (const auto tx_time_it = data.find("T"); tx_time_it != data.end()) {
            std::int64_t tx_time{};
            if (!read_timestamp_field(*tx_time_it, "T", tx_time, error)) {
                return DepthSnapshotResult::failure(std::move(error));
            }
            candidate.transaction_time_ms = tx_time;
        }

        const auto bids_it = data.find("bids");
        if (bids_it == data.end()) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::SchemaError,
                "Missing required field 'bids'",
                "bids"));
        }
        if (!read_levels(*bids_it, "bids", candidate.bids, error)) {
            return DepthSnapshotResult::failure(std::move(error));
        }

        const auto asks_it = data.find("asks");
        if (asks_it == data.end()) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::SchemaError,
                "Missing required field 'asks'",
                "asks"));
        }
        if (!read_levels(*asks_it, "asks", candidate.asks, error)) {
            return DepthSnapshotResult::failure(std::move(error));
        }

        candidate.received_time_ms = received_time_ms;
        if (!symbol.empty()) {
            candidate.symbol.assign(symbol.data(), symbol.size());
        }

        return DepthSnapshotResult::success(std::move(candidate));
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        return DepthSnapshotResult::failure(RestError{
            RestErrorCode::SchemaError,
            std::string("Unexpected error while validating depth snapshot: ") + e.what(),
            std::nullopt,
            std::nullopt,
            std::nullopt,
        });
    }
}

DepthSnapshotResult parse_depth_snapshot_json(
    std::string_view payload,
    std::string_view symbol,
    std::optional<std::int64_t> received_time_ms) {
    if (payload.empty()) {
        return DepthSnapshotResult::failure(RestError{
            RestErrorCode::JsonParseError,
            "Depth snapshot response body is empty",
            std::nullopt,
            std::nullopt,
            std::nullopt,
        });
    }

    try {
        const auto parsed = nlohmann::json::parse(payload.begin(), payload.end(), nullptr, false);
        if (parsed.is_discarded()) {
            return DepthSnapshotResult::failure(RestError{
                RestErrorCode::JsonParseError,
                "Malformed JSON in depth snapshot response body",
                std::nullopt,
                std::nullopt,
                std::nullopt,
            });
        }
        return parse_depth_snapshot(parsed, symbol, received_time_ms);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        return DepthSnapshotResult::failure(RestError{
            RestErrorCode::JsonParseError,
            std::string("Failed to parse depth snapshot JSON: ") + e.what(),
            std::nullopt,
            std::nullopt,
            std::nullopt,
        });
    }
}

class BinanceRestClient::Impl {
public:
    explicit Impl(QuantXCore::config::TradingConfig config,
                  QuantXCore::utils::HttpTimeoutConfig timeouts = {},
                  QuantXCore::utils::HttpRetryPolicy retry_policy = {})
        : Impl(config,
               QuantXCore::config::resolve_binance_endpoints(config),
               timeouts,
               retry_policy) {}

    Impl(QuantXCore::config::TradingConfig config,
         detail::RestClientConnectionOverride override_opts)
        : Impl(config,
               QuantXCore::config::resolve_binance_endpoints(config),
               std::move(override_opts)) {}

    Impl(std::string host,
         std::string port,
         std::string depth_snapshot_path,
         QuantXCore::utils::HttpTimeoutConfig timeouts = {},
         QuantXCore::utils::HttpRetryPolicy retry_policy = {})
        : Impl(std::nullopt,
               QuantXCore::utils::validate_https_endpoint(host, port),
               validate_depth_snapshot_path(depth_snapshot_path),
               timeouts,
               retry_policy) {}

    Impl(std::string host,
         std::string port,
         std::string depth_snapshot_path,
         detail::RestClientConnectionOverride override_opts)
        : Impl(std::nullopt,
               QuantXCore::utils::validate_https_endpoint(host, port),
               validate_depth_snapshot_path(depth_snapshot_path),
               std::move(override_opts)) {}

    ~Impl() {
        shutdown();
    }

    void shutdown() noexcept {
        cancellation_registry_.shutdown_and_drain();
    }

    DepthSnapshotResult fetch_order_book_snapshot(const std::string& symbol,
                                                  int limit,
                                                  std::stop_token stop_token) {
        if (!is_valid_request_symbol(symbol)) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::ValidationError,
                "symbol must be 1-32 uppercase ASCII characters from [A-Z0-9_-]",
                "symbol"));
        }

        const bool futures_depth = is_futures_depth_endpoint();
        const bool valid_limit =
            futures_depth ? is_valid_futures_depth_limit(limit) : is_valid_spot_depth_limit(limit);
        if (!valid_limit) {
            return DepthSnapshotResult::failure(make_field_error(
                RestErrorCode::ValidationError,
                futures_depth
                    ? "limit for USD-M Futures depth snapshot must be one of {5, 10, 20, 50, 100, 500, 1000}"
                    : "limit for Spot depth snapshot must be in range [1, 5000]",
                "limit"));
        }

        try {
            const auto current_timeouts = timeouts();
            const auto current_policy = retry_policy();
            std::string target;
            target.reserve(depth_snapshot_path_.size() + 8U + symbol.size() + 7U + 12U);
            target.append(depth_snapshot_path_);
            target.append("?symbol=");
            target.append(symbol);
            target.append("&limit=");
            target.append(format_int_ascii(limit));

            auto make_request = [this, &target, current_timeouts]() {
                QuantXCore::utils::HttpsRequest request;
                request.method = http::verb::get;
                request.connect_host = connect_host_;
                request.connect_port = connect_port_;
                request.tls_host = tls_host_;
                request.host_header = endpoint_.host_header;
                request.target = target;
                request.timeouts = current_timeouts;
                request.test_hooks = test_hooks_;
                return request;
            };

            auto outcome = QuantXCore::utils::execute_https_with_retry(
                ctx_,
                make_request,
                current_policy,
                /*retry_eligible=*/true,
                std::move(stop_token),
                &cancellation_registry_,
                &dns_resolver_);

            if (const auto* err = std::get_if<QuantXCore::utils::HttpsError>(&outcome.result)) {
                RestError rest_err;
                rest_err.code = map_transport_error_code(err->code);
                rest_err.message = err->message;
                rest_err.attempts = outcome.attempts;
                return DepthSnapshotResult::failure(std::move(rest_err));
            }

            const auto& response = std::get<QuantXCore::utils::HttpsResponse>(outcome.result);
            if (response.status != static_cast<unsigned int>(http::status::ok)) {
                return DepthSnapshotResult::failure(make_http_error(
                    response.status,
                    response.body,
                    outcome.http_category,
                    outcome.retry_after,
                    outcome.rate_limit,
                    outcome.attempts,
                    outcome.retry_after_exceeded_max));
            }

            auto parsed = parse_depth_snapshot_json(response.body, symbol, response.received_time_ms);
            if (!parsed.ok()) {
                parsed.error().attempts = outcome.attempts;
                parsed.error().rate_limit = outcome.rate_limit;
            }
            return parsed;
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception& e) {
            return DepthSnapshotResult::failure(RestError{
                RestErrorCode::NetworkError,
                std::string("Unexpected REST client failure: ") + e.what(),
                std::nullopt,
                std::nullopt,
                std::nullopt,
            });
        }
    }

    void set_timeouts(QuantXCore::utils::HttpTimeoutConfig new_timeouts) {
        QuantXCore::utils::validate_http_timeout_config(new_timeouts);
        std::lock_guard<std::mutex> lock(timeouts_mu_);
        timeouts_ = new_timeouts;
    }

    [[nodiscard]] QuantXCore::utils::HttpTimeoutConfig timeouts() const {
        std::lock_guard<std::mutex> lock(timeouts_mu_);
        return timeouts_;
    }

    void set_retry_policy(QuantXCore::utils::HttpRetryPolicy new_policy) {
        QuantXCore::utils::validate_http_retry_policy(new_policy);
        std::lock_guard<std::mutex> lock(timeouts_mu_);
        retry_policy_ = new_policy;
    }

    [[nodiscard]] QuantXCore::utils::HttpRetryPolicy retry_policy() const {
        std::lock_guard<std::mutex> lock(timeouts_mu_);
        return retry_policy_;
    }

    void cancel_all() noexcept {
        cancellation_registry_.cancel_all();
    }

    [[nodiscard]] std::optional<QuantXCore::config::TradingConfig> trading_config() const noexcept {
        return trading_config_;
    }

    [[nodiscard]] QuantXCore::config::Endpoint resolved_endpoint() const noexcept {
        return QuantXCore::config::Endpoint{endpoint_.host, endpoint_.port};
    }

    [[nodiscard]] std::string_view depth_snapshot_path() const noexcept {
        return depth_snapshot_path_;
    }

private:
    [[nodiscard]] bool is_futures_depth_endpoint() const noexcept {
        if (trading_config_.has_value()) {
            return trading_config_->market_type == QuantXCore::config::MarketType::UsdMFutures;
        }
        return depth_snapshot_path_ == kFuturesDepthSnapshotPath;
    }

    static QuantXCore::utils::HttpTimeoutConfig validated_timeouts(
        QuantXCore::utils::HttpTimeoutConfig cfg) {
        QuantXCore::utils::validate_http_timeout_config(cfg);
        return cfg;
    }

    static QuantXCore::utils::HttpRetryPolicy validated_retry_policy(
        QuantXCore::utils::HttpRetryPolicy policy) {
        QuantXCore::utils::validate_http_retry_policy(policy);
        return policy;
    }

    Impl(QuantXCore::config::TradingConfig config,
         const QuantXCore::config::BinanceEndpoints& endpoints,
         QuantXCore::utils::HttpTimeoutConfig timeouts,
         QuantXCore::utils::HttpRetryPolicy retry_policy)
        : Impl(std::optional<QuantXCore::config::TradingConfig>(config),
               QuantXCore::utils::validate_https_endpoint(
                   endpoints.rest.host, endpoints.rest.port),
               validate_depth_snapshot_path(endpoints.depth_snapshot_path),
               timeouts,
               retry_policy) {}

    Impl(QuantXCore::config::TradingConfig config,
         const QuantXCore::config::BinanceEndpoints& endpoints,
         detail::RestClientConnectionOverride override_opts)
        : Impl(std::optional<QuantXCore::config::TradingConfig>(config),
               QuantXCore::utils::validate_https_endpoint(
                   endpoints.rest.host, endpoints.rest.port),
               validate_depth_snapshot_path(endpoints.depth_snapshot_path),
               std::move(override_opts)) {}

    Impl(std::optional<QuantXCore::config::TradingConfig> config,
         QuantXCore::utils::ValidatedHttpsEndpoint endpoint,
         std::string_view depth_snapshot_path,
         QuantXCore::utils::HttpTimeoutConfig timeouts,
         QuantXCore::utils::HttpRetryPolicy retry_policy)
        : trading_config_(config),
          endpoint_(std::move(endpoint)),
          depth_snapshot_path_(depth_snapshot_path),
          connect_host_(endpoint_.host),
          connect_port_(endpoint_.port),
          tls_host_(endpoint_.host),
          timeouts_(validated_timeouts(timeouts)),
          retry_policy_(validated_retry_policy(retry_policy)),
          ctx_(QuantXCore::utils::make_client_tls_context()) {}

    Impl(std::optional<QuantXCore::config::TradingConfig> config,
         QuantXCore::utils::ValidatedHttpsEndpoint endpoint,
         std::string_view depth_snapshot_path,
         detail::RestClientConnectionOverride override_opts)
        : trading_config_(config),
          endpoint_(std::move(endpoint)),
          depth_snapshot_path_(depth_snapshot_path),
          connect_host_(override_opts.connect_host.empty()
                            ? endpoint_.host
                            : std::move(override_opts.connect_host)),
          connect_port_(override_opts.connect_port.empty()
                            ? endpoint_.port
                            : std::move(override_opts.connect_port)),
          tls_host_(override_opts.tls_server_host.has_value()
                        ? std::move(*override_opts.tls_server_host)
                        : endpoint_.host),
          timeouts_(validated_timeouts(
              override_opts.timeouts.value_or(QuantXCore::utils::HttpTimeoutConfig{}))),
          retry_policy_(validated_retry_policy(
              override_opts.retry_policy.value_or(QuantXCore::utils::HttpRetryPolicy{}))),
          test_hooks_{
              override_opts.simulated_dns_delay,
              override_opts.simulated_connect_delay,
              std::move(override_opts.custom_dns_resolver),
              override_opts.force_timeout_before_dns_completion,
              override_opts.force_timeout_before_connect_completion,
              override_opts.force_timeout_before_handshake_completion,
          },
          ctx_(QuantXCore::utils::make_client_tls_context(QuantXCore::utils::TlsClientOptions{
              std::move(override_opts.ca_bundle_path),
              override_opts.use_system_ca,
          })) {}

    std::optional<QuantXCore::config::TradingConfig> trading_config_;
    QuantXCore::utils::ValidatedHttpsEndpoint endpoint_;
    std::string_view depth_snapshot_path_;
    std::string connect_host_;
    std::string connect_port_;
    std::string tls_host_;
    mutable std::mutex timeouts_mu_;
    QuantXCore::utils::HttpTimeoutConfig timeouts_;
    QuantXCore::utils::HttpRetryPolicy retry_policy_;
    QuantXCore::utils::HttpsTransportTestHooks test_hooks_;
    ssl::context ctx_;
    QuantXCore::utils::DnsResolverService dns_resolver_;
    // Declared last so it is destroyed first, cancelling and draining all in-flight
    // operations before dns_resolver_ and ctx_ are torn down.
    QuantXCore::utils::HttpCancellationRegistry cancellation_registry_;
};

BinanceRestClient::BinanceRestClient(QuantXCore::config::TradingConfig config,
                                     QuantXCore::utils::HttpTimeoutConfig timeouts,
                                     QuantXCore::utils::HttpRetryPolicy retry_policy)
    : impl_(std::make_unique<Impl>(config, timeouts, retry_policy)) {}

BinanceRestClient::BinanceRestClient(std::string host,
                                     std::string port,
                                     std::string depth_snapshot_path,
                                     QuantXCore::utils::HttpTimeoutConfig timeouts,
                                     QuantXCore::utils::HttpRetryPolicy retry_policy)
    : impl_(std::make_unique<Impl>(
          std::move(host), std::move(port), std::move(depth_snapshot_path), timeouts, retry_policy)) {}

BinanceRestClient::BinanceRestClient(TestConstructorTag, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BinanceRestClient::~BinanceRestClient() {
    if (impl_) {
        impl_->shutdown();
    }
}

DepthSnapshotResult BinanceRestClient::fetch_order_book_snapshot(
    const std::string& symbol, int limit, std::stop_token stop_token) {
    return impl_->fetch_order_book_snapshot(symbol, limit, std::move(stop_token));
}

void BinanceRestClient::set_timeouts(QuantXCore::utils::HttpTimeoutConfig timeouts) {
    impl_->set_timeouts(timeouts);
}

QuantXCore::utils::HttpTimeoutConfig BinanceRestClient::timeouts() const {
    return impl_->timeouts();
}

void BinanceRestClient::set_retry_policy(QuantXCore::utils::HttpRetryPolicy retry_policy) {
    impl_->set_retry_policy(retry_policy);
}

QuantXCore::utils::HttpRetryPolicy BinanceRestClient::retry_policy() const {
    return impl_->retry_policy();
}

void BinanceRestClient::cancel_all() noexcept {
    impl_->cancel_all();
}

std::optional<QuantXCore::config::TradingConfig> BinanceRestClient::trading_config() const noexcept {
    return impl_->trading_config();
}

QuantXCore::config::Endpoint BinanceRestClient::resolved_endpoint() const noexcept {
    return impl_->resolved_endpoint();
}

std::string_view BinanceRestClient::depth_snapshot_path() const noexcept {
    return impl_->depth_snapshot_path();
}

std::unique_ptr<BinanceRestClient> detail::make_binance_rest_client_for_test(
    QuantXCore::config::TradingConfig config,
    RestClientConnectionOverride override_opts) {
    auto impl = std::make_unique<BinanceRestClient::Impl>(config, std::move(override_opts));
    return std::make_unique<BinanceRestClient>(
        BinanceRestClient::TestConstructorTag{}, std::move(impl));
}

std::unique_ptr<BinanceRestClient> detail::make_binance_rest_client_for_test(
    std::string host,
    std::string port,
    RestClientConnectionOverride override_opts) {
    auto impl = std::make_unique<BinanceRestClient::Impl>(
        std::move(host), std::move(port), "/api/v3/depth", std::move(override_opts));
    return std::make_unique<BinanceRestClient>(
        BinanceRestClient::TestConstructorTag{}, std::move(impl));
}

} // namespace quantxcore::data
