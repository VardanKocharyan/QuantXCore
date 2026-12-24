#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/utils/HttpsTransport.hpp"
#include "QuantXCore/utils/TlsUtils.hpp"

#include <boost/beast/http.hpp>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <array>
#include <bit>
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

namespace quantxcore::execution {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;

namespace {
constexpr std::size_t kMaxErrorBodySnippetBytes = 256;
constexpr std::size_t kMaxRequestSymbolLength = 32;
constexpr std::size_t kMaxClientOrderIdLength = 36;
constexpr double kMinExactDecimalValue = 1e-8;
constexpr std::size_t kMaxExactDecimalFractionalDigits = 8;
constexpr std::size_t kMaxExactDecimalFormattedLength = 32;

[[nodiscard]] std::string format_int64_ascii(std::int64_t value) {
    std::array<char, 24> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (ec != std::errc{}) {
        return std::to_string(value);
    }
    return std::string(buffer.data(), static_cast<std::size_t>(ptr - buffer.data()));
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

[[nodiscard]] bool is_valid_client_order_id(std::string_view client_order_id) noexcept {
    if (client_order_id.empty() || client_order_id.size() > kMaxClientOrderIdLength) {
        return false;
    }
    for (const char c : client_order_id) {
        const bool is_upper = (c >= 'A' && c <= 'Z');
        const bool is_lower = (c >= 'a' && c <= 'z');
        const bool is_digit = (c >= '0' && c <= '9');
        const bool is_allowed_punct = (c == '_' || c == '-' || c == '.');
        if (!is_upper && !is_lower && !is_digit && !is_allowed_punct) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr std::optional<std::string_view> order_side_to_wire(
    OrderSide side) noexcept {
    switch (side) {
        case OrderSide::BUY:
            return "BUY";
        case OrderSide::SELL:
            return "SELL";
    }
    return std::nullopt;
}

[[nodiscard]] constexpr std::optional<std::string_view> order_type_to_wire(
    OrderType type) noexcept {
    switch (type) {
        case OrderType::LIMIT:
            return "LIMIT";
        case OrderType::MARKET:
            return "MARKET";
    }
    return std::nullopt;
}

[[nodiscard]] constexpr std::optional<std::string_view> time_in_force_to_wire(
    TimeInForce tif) noexcept {
    switch (tif) {
        case TimeInForce::GTC:
            return "GTC";
        case TimeInForce::IOC:
            return "IOC";
        case TimeInForce::FOK:
            return "FOK";
    }
    return std::nullopt;
}

[[nodiscard]] bool is_printable_non_whitespace_ascii(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        const auto uc = static_cast<unsigned char>(c);
        // Require printable non-whitespace ASCII (0x21-0x7E).
        if (uc <= 0x20U || uc >= 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_printable_ascii(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        const auto uc = static_cast<unsigned char>(c);
        // Require printable ASCII (0x20-0x7E).
        if (uc < 0x20U || uc >= 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_valid_asset_symbol(std::string_view asset) noexcept {
    return is_printable_non_whitespace_ascii(asset);
}

[[nodiscard]] bool is_valid_api_key(std::string_view api_key) noexcept {
    // Reject empty, whitespace-only, embedded whitespace, CR/LF, NUL, and all control/non-ASCII chars.
    return is_printable_non_whitespace_ascii(api_key);
}

struct SigningFailure final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[nodiscard]] std::optional<std::string> try_hmac_sha256_impl(
    std::string_view secret,
    std::string_view payload,
    bool force_failure = false) {
    if (force_failure) {
        return std::nullopt;
    }
    if (secret.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }

    const EVP_MD* const md = EVP_sha256();
    if (md == nullptr) {
        return std::nullopt;
    }
    const int expected_len = EVP_MD_size(md);
    if (expected_len <= 0 || static_cast<unsigned int>(expected_len) > EVP_MAX_MD_SIZE) {
        return std::nullopt;
    }

    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int len = 0;

    unsigned char* const result = HMAC(
        md,
        secret.data(),
        static_cast<int>(secret.size()),
        reinterpret_cast<const unsigned char*>(payload.data()),
        payload.size(),
        digest,
        &len);

    if (result == nullptr || len != static_cast<unsigned int>(expected_len)) {
        OPENSSL_cleanse(digest, sizeof(digest));
        return std::nullopt;
    }

    static constexpr char kHexDigits[] = "0123456789abcdef";
    std::string hex;
    hex.resize(static_cast<std::size_t>(len) * 2U);
    for (unsigned int i = 0; i < len; ++i) {
        hex[static_cast<std::size_t>(i) * 2U] = kHexDigits[(digest[i] >> 4U) & 0x0FU];
        hex[static_cast<std::size_t>(i) * 2U + 1U] = kHexDigits[digest[i] & 0x0FU];
    }

    OPENSSL_cleanse(digest, sizeof(digest));
    if (hex.size() != static_cast<std::size_t>(expected_len) * 2U) {
        return std::nullopt;
    }
    return hex;
}

[[nodiscard]] std::string bound_error_snippet(std::string_view text) {
    if (text.size() <= kMaxErrorBodySnippetBytes) {
        return std::string(text);
    }
    std::string bounded(text.data(), kMaxErrorBodySnippetBytes);
    bounded += "...";
    return bounded;
}

[[nodiscard]] OmsError make_field_error(
    OmsErrorCode code, std::string message, std::string field) {
    return OmsError{
        code,
        std::move(message),
        std::nullopt,
        std::nullopt,
        std::move(field),
    };
}

[[nodiscard]] bool read_non_negative_decimal_string(
    const nlohmann::json& value,
    std::string_view field,
    double& out,
    OmsError& error) {
    if (!value.is_string()) {
        error = make_field_error(
            OmsErrorCode::SchemaError,
            std::string(field) + " must be a decimal string",
            std::string(field));
        return false;
    }

    const std::string& text = value.get_ref<const std::string&>();
    if (text.empty()) {
        error = make_field_error(
            OmsErrorCode::NumericParseError,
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
            OmsErrorCode::NumericParseError,
            std::string(field) + " numeric value overflows or underflows double range",
            std::string(field));
        return false;
    }
    if (ec != std::errc{} || ptr != end || !std::isfinite(parsed)) {
        error = make_field_error(
            OmsErrorCode::NumericParseError,
            std::string(field) + " is not a valid finite decimal number",
            std::string(field));
        return false;
    }

    if (parsed < 0.0 || std::signbit(parsed)) {
        error = make_field_error(
            OmsErrorCode::ValidationError,
            std::string(field) + " must be non-negative",
            std::string(field));
        return false;
    }

    out = parsed;
    return true;
}

[[nodiscard]] bool read_positive_int64_field(
    const nlohmann::json& value,
    std::string_view field,
    std::int64_t& out,
    OmsError& error) {
    if (value.is_number_unsigned()) {
        const auto raw = value.get<std::uint64_t>();
        if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            error = make_field_error(
                OmsErrorCode::NumericParseError,
                std::string(field) + " exceeds int64_t range",
                std::string(field));
            return false;
        }
        if (raw == 0U) {
            error = make_field_error(
                OmsErrorCode::ValidationError,
                std::string(field) + " must be strictly positive",
                std::string(field));
            return false;
        }
        out = static_cast<std::int64_t>(raw);
        return true;
    }
    if (value.is_number_integer()) {
        const auto raw = value.get<std::int64_t>();
        if (raw <= 0) {
            error = make_field_error(
                OmsErrorCode::ValidationError,
                std::string(field) + " must be strictly positive",
                std::string(field));
            return false;
        }
        out = raw;
        return true;
    }
    error = make_field_error(
        OmsErrorCode::SchemaError,
        std::string(field) + " must be an integer",
        std::string(field));
    return false;
}

[[nodiscard]] OrderResponse make_failed_order_response(
    OmsError error, std::string raw_response = {}) {
    OrderResponse res;
    res.success = false;
    res.raw_response = std::move(raw_response);
    res.error = std::move(error);
    return res;
}

[[nodiscard]] OrderResponse make_failed_pre_network_order_response(OmsError error) {
    std::string message = error.message;
    return make_failed_order_response(std::move(error), std::move(message));
}

[[nodiscard]] constexpr OmsErrorCode map_transport_error_code(
    QuantXCore::utils::HttpsErrorCode code) noexcept {
    switch (code) {
        case QuantXCore::utils::HttpsErrorCode::TimeoutError:
            return OmsErrorCode::TimeoutError;
        case QuantXCore::utils::HttpsErrorCode::CancelledError:
            return OmsErrorCode::CancelledError;
        case QuantXCore::utils::HttpsErrorCode::TlsError:
            return OmsErrorCode::TlsError;
        case QuantXCore::utils::HttpsErrorCode::NetworkError:
            return OmsErrorCode::NetworkError;
    }
    return OmsErrorCode::NetworkError;
}

[[nodiscard]] OmsError make_http_error(
    unsigned int status,
    std::string_view body,
    std::optional<QuantXCore::utils::HttpErrorCategory> category,
    std::optional<std::chrono::milliseconds> retry_after,
    std::optional<QuantXCore::utils::RateLimitInfo> rate_limit,
    std::uint32_t attempts,
    bool retry_after_exceeded_max) {
    OmsError err;
    err.code = OmsErrorCode::HttpError;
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

BalanceResult parse_account_balance(const nlohmann::json& data, std::string_view asset) {
    if (!is_valid_asset_symbol(asset)) {
        return BalanceResult::failure(make_field_error(
            OmsErrorCode::ValidationError,
            "Asset symbol must be non-empty printable ASCII without whitespace",
            "asset"));
    }

    if (!data.is_object()) {
        return BalanceResult::failure(OmsError{
            OmsErrorCode::SchemaError,
            "Account response root must be a JSON object",
            std::nullopt,
            std::nullopt,
            std::nullopt,
        });
    }

    const auto balances_it = data.find("balances");
    if (balances_it == data.end()) {
        return BalanceResult::failure(make_field_error(
            OmsErrorCode::SchemaError,
            "Account response is missing required field 'balances'",
            "balances"));
    }
    if (!balances_it->is_array()) {
        return BalanceResult::failure(make_field_error(
            OmsErrorCode::SchemaError,
            "Account response field 'balances' must be an array",
            "balances"));
    }

    std::optional<double> matched_free_balance;
    for (std::size_t i = 0; i < balances_it->size(); ++i) {
        const auto& entry = (*balances_it)[i];
        const std::string entry_field = "balances[" + std::to_string(i) + "]";
        if (!entry.is_object()) {
            return BalanceResult::failure(make_field_error(
                OmsErrorCode::SchemaError,
                entry_field + " must be a JSON object",
                entry_field));
        }

        const auto asset_it = entry.find("asset");
        if (asset_it == entry.end() || !asset_it->is_string()) {
            return BalanceResult::failure(make_field_error(
                OmsErrorCode::SchemaError,
                entry_field + ".asset must be a string",
                entry_field + ".asset"));
        }

        if (asset_it->get_ref<const std::string&>() == asset) {
            if (matched_free_balance.has_value()) {
                return BalanceResult::failure(make_field_error(
                    OmsErrorCode::ValidationError,
                    "Duplicate balance entry for asset '" + std::string(asset) + "'",
                    entry_field + ".asset"));
            }

            const auto free_it = entry.find("free");
            if (free_it == entry.end()) {
                return BalanceResult::failure(make_field_error(
                    OmsErrorCode::SchemaError,
                    entry_field + " is missing required field 'free'",
                    entry_field + ".free"));
            }

            double parsed_free = 0.0;
            OmsError parse_err;
            if (!read_non_negative_decimal_string(
                    *free_it, entry_field + ".free", parsed_free, parse_err)) {
                return BalanceResult::failure(std::move(parse_err));
            }
            matched_free_balance = parsed_free;
        }
    }

    if (!matched_free_balance.has_value()) {
        return BalanceResult::failure(make_field_error(
            OmsErrorCode::AssetNotFound,
            "Requested asset '" + std::string(asset) + "' not found in account balances",
            "balances"));
    }

    return BalanceResult::success(*matched_free_balance);
}

BalanceResult parse_account_balance_json(std::string_view payload, std::string_view asset) {
    if (!is_valid_asset_symbol(asset)) {
        return BalanceResult::failure(make_field_error(
            OmsErrorCode::ValidationError,
            "Asset symbol must be non-empty printable ASCII without whitespace",
            "asset"));
    }

    if (payload.empty()) {
        return BalanceResult::failure(OmsError{
            OmsErrorCode::JsonParseError,
            "Empty account balance response body",
            std::nullopt,
            std::nullopt,
            std::nullopt,
        });
    }

    try {
        const auto parsed = nlohmann::json::parse(payload.begin(), payload.end(), nullptr, false);
        if (parsed.is_discarded()) {
            return BalanceResult::failure(OmsError{
                OmsErrorCode::JsonParseError,
                "Malformed JSON in account balance response body",
                std::nullopt,
                std::nullopt,
                std::nullopt,
            });
        }
        return parse_account_balance(parsed, asset);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        return BalanceResult::failure(OmsError{
            OmsErrorCode::JsonParseError,
            std::string("Failed to parse account balance JSON: ") + e.what(),
            std::nullopt,
            std::nullopt,
            std::nullopt,
        });
    }
}

std::optional<std::string> format_exact_decimal_ascii(double value) {
    if (!std::isfinite(value) || value <= 0.0 || std::signbit(value) ||
        value < kMinExactDecimalValue) {
        return std::nullopt;
    }

    std::array<char, kMaxExactDecimalFormattedLength> buffer{};
    const auto [ptr, ec] = std::to_chars(
        buffer.data(), buffer.data() + buffer.size(), value, std::chars_format::fixed);
    if (ec != std::errc{}) {
        return std::nullopt;
    }

    const std::string_view formatted(
        buffer.data(), static_cast<std::size_t>(ptr - buffer.data()));
    if (formatted.empty() || formatted.size() > kMaxExactDecimalFormattedLength) {
        return std::nullopt;
    }

    std::size_t dot_pos = std::string_view::npos;
    for (std::size_t i = 0; i < formatted.size(); ++i) {
        const char c = formatted[i];
        if (c >= '0' && c <= '9') {
            continue;
        }
        if (c == '.') {
            if (dot_pos != std::string_view::npos) {
                return std::nullopt;
            }
            dot_pos = i;
            continue;
        }
        return std::nullopt;
    }

    if (dot_pos != std::string_view::npos) {
        if (dot_pos == 0 || dot_pos + 1 >= formatted.size()) {
            return std::nullopt;
        }
        const std::size_t fractional_digits = formatted.size() - dot_pos - 1;
        if (fractional_digits > kMaxExactDecimalFractionalDigits) {
            return std::nullopt;
        }
    }

    double roundtrip = 0.0;
    const auto [rt_ptr, rt_ec] = std::from_chars(
        formatted.data(),
        formatted.data() + formatted.size(),
        roundtrip,
        std::chars_format::fixed);
    if (rt_ec != std::errc{} || rt_ptr != formatted.data() + formatted.size()) {
        return std::nullopt;
    }

    static_assert(sizeof(double) == sizeof(std::uint64_t));
    if (std::bit_cast<std::uint64_t>(roundtrip) != std::bit_cast<std::uint64_t>(value)) {
        return std::nullopt;
    }

    return std::string(formatted);
}

OrderResponse parse_order_response(const nlohmann::json& data) {
    if (!data.is_object()) {
        return make_failed_order_response(OmsError{
            OmsErrorCode::SchemaError,
            "Order response root must be a JSON object",
            std::nullopt,
            std::nullopt,
            std::nullopt,
        });
    }

    const auto order_id_it = data.find("orderId");
    if (order_id_it == data.end()) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::SchemaError,
            "Order response is missing required field 'orderId'",
            "orderId"));
    }
    std::int64_t parsed_order_id = 0;
    OmsError field_err;
    if (!read_positive_int64_field(*order_id_it, "orderId", parsed_order_id, field_err)) {
        return make_failed_order_response(std::move(field_err));
    }

    const auto status_it = data.find("status");
    if (status_it == data.end()) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::SchemaError,
            "Order response is missing required field 'status'",
            "status"));
    }
    if (!status_it->is_string()) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::SchemaError,
            "status must be a string",
            "status"));
    }
    const std::string& parsed_status = status_it->get_ref<const std::string&>();
    if (!is_printable_non_whitespace_ascii(parsed_status)) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::ValidationError,
            "status must be a non-empty printable non-whitespace ASCII token",
            "status"));
    }

    const auto executed_qty_it = data.find("executedQty");
    if (executed_qty_it == data.end()) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::SchemaError,
            "Order response is missing required field 'executedQty'",
            "executedQty"));
    }
    double parsed_executed_qty = 0.0;
    if (!read_non_negative_decimal_string(
            *executed_qty_it, "executedQty", parsed_executed_qty, field_err)) {
        return make_failed_order_response(std::move(field_err));
    }

    const auto client_order_id_it = data.find("clientOrderId");
    if (client_order_id_it == data.end()) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::SchemaError,
            "Order response is missing required field 'clientOrderId'",
            "clientOrderId"));
    }
    if (!client_order_id_it->is_string()) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::SchemaError,
            "clientOrderId must be a string",
            "clientOrderId"));
    }
    const std::string& parsed_client_order_id = client_order_id_it->get_ref<const std::string&>();
    if (!is_printable_ascii(parsed_client_order_id)) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::ValidationError,
            "clientOrderId must be a non-empty printable ASCII string",
            "clientOrderId"));
    }

    const auto cumulative_quote_qty_it = data.find("cummulativeQuoteQty");
    if (cumulative_quote_qty_it == data.end()) {
        return make_failed_order_response(make_field_error(
            OmsErrorCode::SchemaError,
            "Order response is missing required field 'cummulativeQuoteQty'",
            "cummulativeQuoteQty"));
    }
    double parsed_cumulative_quote_qty = 0.0;
    if (!read_non_negative_decimal_string(
            *cumulative_quote_qty_it,
            "cummulativeQuoteQty",
            parsed_cumulative_quote_qty,
            field_err)) {
        return make_failed_order_response(std::move(field_err));
    }

    OrderResponse res;
    res.success = true;
    res.order_id = parsed_order_id;
    res.client_order_id = parsed_client_order_id;
    res.status = parsed_status;
    res.executed_qty = parsed_executed_qty;
    res.cumulative_quote_qty = parsed_cumulative_quote_qty;
    return res;
}

OrderResponse parse_order_response_json(std::string_view payload) {
    if (payload.empty()) {
        return make_failed_order_response(
            OmsError{
                OmsErrorCode::JsonParseError,
                "Empty order response body",
                std::nullopt,
                std::nullopt,
                std::nullopt,
            },
            std::string(payload));
    }

    try {
        const auto parsed = nlohmann::json::parse(payload.begin(), payload.end(), nullptr, false);
        if (parsed.is_discarded()) {
            return make_failed_order_response(
                OmsError{
                    OmsErrorCode::JsonParseError,
                    "Malformed JSON in order response body",
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                },
                std::string(payload));
        }

        OrderResponse res = parse_order_response(parsed);
        res.raw_response = std::string(payload);
        return res;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        return make_failed_order_response(
            OmsError{
                OmsErrorCode::JsonParseError,
                std::string("Failed to parse order response JSON: ") + e.what(),
                std::nullopt,
                std::nullopt,
                std::nullopt,
            },
            std::string(payload));
    }
}

std::string BinanceOmsClient::hmac_sha256(const std::string& secret, const std::string& payload) {
    const auto signature = try_hmac_sha256_impl(secret, payload);
    if (!signature.has_value()) {
        throw std::runtime_error("OpenSSL HMAC-SHA256 signing failed");
    }
    return *signature;
}

class BinanceOmsClient::Impl {
public:
    Impl(std::string api_key,
         std::string api_secret,
         QuantXCore::config::TradingConfig config,
         QuantXCore::utils::HttpTimeoutConfig timeouts = {},
         QuantXCore::utils::HttpRetryPolicy retry_policy = {})
        : Impl(std::move(api_key),
               std::move(api_secret),
               config,
               QuantXCore::config::resolve_binance_endpoints(config),
               timeouts,
               retry_policy) {}

    Impl(std::string api_key,
         std::string api_secret,
         QuantXCore::config::TradingConfig config,
         detail::OmsClientConnectionOverride override_opts)
        : Impl(std::move(api_key),
               std::move(api_secret),
               config,
               QuantXCore::config::resolve_binance_endpoints(config),
               std::move(override_opts)) {}

    Impl(std::string api_key,
         std::string api_secret,
         std::string host,
         std::string port,
         QuantXCore::utils::HttpTimeoutConfig timeouts = {},
         QuantXCore::utils::HttpRetryPolicy retry_policy = {})
        : trading_config_(std::nullopt),
          api_key_(std::move(api_key)),
          api_secret_(std::move(api_secret)),
          host_(std::move(host)),
          port_(std::move(port)),
          connect_host_(host_),
          connect_port_(port_),
          tls_host_(host_),
          timeouts_(validated_timeouts(timeouts)),
          retry_policy_(validated_retry_policy(retry_policy)),
          ctx_(QuantXCore::utils::make_client_tls_context()) {}

    Impl(std::string api_key,
         std::string api_secret,
         std::string host,
         std::string port,
         detail::OmsClientConnectionOverride override_opts)
        : trading_config_(std::nullopt),
          api_key_(std::move(api_key)),
          api_secret_(std::move(api_secret)),
          host_(std::move(host)),
          port_(std::move(port)),
          connect_host_(override_opts.connect_host.empty()
                            ? host_
                            : std::move(override_opts.connect_host)),
          connect_port_(override_opts.connect_port.empty()
                            ? port_
                            : std::move(override_opts.connect_port)),
          tls_host_(override_opts.tls_server_host.has_value()
                        ? std::move(*override_opts.tls_server_host)
                        : host_),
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
          force_hmac_failure_(override_opts.force_hmac_failure),
          ctx_(QuantXCore::utils::make_client_tls_context(QuantXCore::utils::TlsClientOptions{
              std::move(override_opts.ca_bundle_path),
              override_opts.use_system_ca,
          })) {}

    ~Impl() {
        cancellation_registry_.cancel_all();
    }

    OrderResponse place_order(const OrderRequest& req, std::stop_token stop_token) {
        if (auto market_err = validate_supported_oms_market(); market_err.has_value()) {
            return make_failed_pre_network_order_response(std::move(*market_err));
        }
        if (auto cred_err = validate_credentials(); cred_err.has_value()) {
            return make_failed_pre_network_order_response(std::move(*cred_err));
        }

        if (!is_valid_request_symbol(req.symbol)) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "symbol must be 1-32 uppercase ASCII characters from [A-Z0-9_-]",
                "symbol"));
        }

        const auto side_wire = order_side_to_wire(req.side);
        if (!side_wire.has_value()) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "side must be a valid OrderSide enum value",
                "side"));
        }

        const auto type_wire = order_type_to_wire(req.type);
        if (!type_wire.has_value()) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "type must be a valid OrderType enum value",
                "type"));
        }

        const auto quantity_wire = format_exact_decimal_ascii(req.quantity);
        if (!quantity_wire.has_value()) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "quantity must be a finite positive decimal >= 1e-8 with at most 8 fractional digits and at most 32 ASCII characters",
                "quantity"));
        }

        std::optional<std::string> price_wire;
        std::optional<std::string_view> tif_wire;
        if (req.type == OrderType::LIMIT) {
            price_wire = format_exact_decimal_ascii(req.price);
            if (!price_wire.has_value()) {
                return make_failed_pre_network_order_response(make_field_error(
                    OmsErrorCode::ValidationError,
                    "price for LIMIT order must be a finite positive decimal >= 1e-8 with at most 8 fractional digits and at most 32 ASCII characters",
                    "price"));
            }

            tif_wire = time_in_force_to_wire(req.time_in_force);
            if (!tif_wire.has_value()) {
                return make_failed_pre_network_order_response(make_field_error(
                    OmsErrorCode::ValidationError,
                    "time_in_force must be a valid TimeInForce enum value",
                    "time_in_force"));
            }
        } else {
            if (!std::isfinite(req.price) || req.price != 0.0 || std::signbit(req.price)) {
                return make_failed_pre_network_order_response(make_field_error(
                    OmsErrorCode::ValidationError,
                    "price must be 0.0 for MARKET orders",
                    "price"));
            }
        }

        if (!req.client_order_id.empty() && !is_valid_client_order_id(req.client_order_id)) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "client_order_id must be 1-36 ASCII characters from [A-Za-z0-9_.-]",
                "client_order_id"));
        }

        std::string base_query;
        base_query.reserve(128);
        base_query += "symbol=";
        base_query += req.symbol;
        base_query += "&side=";
        base_query += *side_wire;
        base_query += "&type=";
        base_query += *type_wire;
        base_query += "&quantity=";
        base_query += *quantity_wire;

        if (req.type == OrderType::LIMIT) {
            base_query += "&price=";
            base_query += *price_wire;
            base_query += "&timeInForce=";
            base_query += *tif_wire;
        }

        if (!req.client_order_id.empty()) {
            base_query += "&newClientOrderId=";
            base_query += req.client_order_id;
        }

        auto build_target = [this, base_query = std::move(base_query)]() {
            const std::int64_t timestamp = current_timestamp_ms();
            const std::string query_str = base_query + "&timestamp=" + format_int64_ascii(timestamp);
            const std::string signature = sign_query_or_throw(query_str);
            return "/api/v3/order?" + query_str + "&signature=" + signature;
        };

        // Never retry non-idempotent order placement.
        return send_http_request(
            http::verb::post, build_target, /*retry_eligible=*/false, std::move(stop_token));
    }

    OrderResponse cancel_order(const std::string& symbol,
                               int64_t order_id,
                               std::stop_token stop_token) {
        if (auto market_err = validate_supported_oms_market(); market_err.has_value()) {
            return make_failed_pre_network_order_response(std::move(*market_err));
        }
        if (auto cred_err = validate_credentials(); cred_err.has_value()) {
            return make_failed_pre_network_order_response(std::move(*cred_err));
        }

        if (!is_valid_request_symbol(symbol)) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "symbol must be 1-32 uppercase ASCII characters from [A-Z0-9_-]",
                "symbol"));
        }

        if (order_id <= 0) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "order_id must be strictly positive",
                "order_id"));
        }

        const std::string order_id_wire = format_int64_ascii(order_id);
        auto build_target = [this, &symbol, &order_id_wire]() {
            const std::int64_t timestamp = current_timestamp_ms();
            const std::string query_str = "symbol=" + symbol +
                                          "&orderId=" + order_id_wire +
                                          "&timestamp=" + format_int64_ascii(timestamp);
            const std::string signature = sign_query_or_throw(query_str);
            return "/api/v3/order?" + query_str + "&signature=" + signature;
        };

        // Never retry order cancellation.
        return send_http_request(
            http::verb::delete_, build_target, /*retry_eligible=*/false, std::move(stop_token));
    }

    OrderResponse query_order(const std::string& symbol,
                              int64_t order_id,
                              std::stop_token stop_token) {
        if (auto market_err = validate_supported_oms_market(); market_err.has_value()) {
            return make_failed_pre_network_order_response(std::move(*market_err));
        }
        if (auto cred_err = validate_credentials(); cred_err.has_value()) {
            return make_failed_pre_network_order_response(std::move(*cred_err));
        }

        if (!is_valid_request_symbol(symbol)) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "symbol must be 1-32 uppercase ASCII characters from [A-Z0-9_-]",
                "symbol"));
        }

        if (order_id <= 0) {
            return make_failed_pre_network_order_response(make_field_error(
                OmsErrorCode::ValidationError,
                "order_id must be strictly positive",
                "order_id"));
        }

        const std::string order_id_wire = format_int64_ascii(order_id);
        auto build_target = [this, &symbol, &order_id_wire]() {
            const std::int64_t timestamp = current_timestamp_ms();
            const std::string query_str = "symbol=" + symbol +
                                          "&orderId=" + order_id_wire +
                                          "&timestamp=" + format_int64_ascii(timestamp);
            const std::string signature = sign_query_or_throw(query_str);
            return "/api/v3/order?" + query_str + "&signature=" + signature;
        };

        // Signed read-only GET: eligible for safe retry with fresh timestamp & signature per attempt.
        return send_http_request(
            http::verb::get, build_target, /*retry_eligible=*/true, std::move(stop_token));
    }

    BalanceResult get_account_balance(const std::string& asset, std::stop_token stop_token) {
        if (auto market_err = validate_supported_oms_market(); market_err.has_value()) {
            return BalanceResult::failure(std::move(*market_err));
        }
        if (auto cred_err = validate_credentials(); cred_err.has_value()) {
            return BalanceResult::failure(std::move(*cred_err));
        }

        if (!is_valid_asset_symbol(asset)) {
            return BalanceResult::failure(make_field_error(
                OmsErrorCode::ValidationError,
                "Asset symbol must be non-empty printable ASCII without whitespace",
                "asset"));
        }

        auto build_target = [this]() {
            const std::int64_t timestamp = current_timestamp_ms();
            const std::string query_str = "timestamp=" + format_int64_ascii(timestamp);
            const std::string signature = sign_query_or_throw(query_str);
            return "/api/v3/account?" + query_str + "&signature=" + signature;
        };

        // Signed read-only GET: eligible for safe retry with fresh timestamp & signature per attempt.
        const auto response_res = send_signed_request(
            http::verb::get, build_target, /*retry_eligible=*/true, std::move(stop_token));
        if (!response_res.ok()) {
            return BalanceResult::failure(response_res.error());
        }

        auto parsed = parse_account_balance_json(response_res.value().body, asset);
        if (!parsed.ok()) {
            parsed.error().attempts = response_res.value().attempts;
            parsed.error().rate_limit = response_res.value().rate_limit;
        }
        return parsed;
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
        return QuantXCore::config::Endpoint{host_, port_};
    }

private:
    struct SignedResponsePayload {
        std::string body;
        std::uint32_t attempts{0};
        std::optional<QuantXCore::utils::RateLimitInfo> rate_limit{std::nullopt};
    };

    [[nodiscard]] static std::int64_t current_timestamp_ms() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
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

    Impl(std::string api_key,
         std::string api_secret,
         QuantXCore::config::TradingConfig config,
         const QuantXCore::config::BinanceEndpoints& endpoints,
         QuantXCore::utils::HttpTimeoutConfig timeouts,
         QuantXCore::utils::HttpRetryPolicy retry_policy)
        : trading_config_(config),
          api_key_(std::move(api_key)),
          api_secret_(std::move(api_secret)),
          host_(endpoints.rest.host),
          port_(endpoints.rest.port),
          connect_host_(host_),
          connect_port_(port_),
          tls_host_(host_),
          timeouts_(validated_timeouts(timeouts)),
          retry_policy_(validated_retry_policy(retry_policy)),
          ctx_(QuantXCore::utils::make_client_tls_context()) {}

    Impl(std::string api_key,
         std::string api_secret,
         QuantXCore::config::TradingConfig config,
         const QuantXCore::config::BinanceEndpoints& endpoints,
         detail::OmsClientConnectionOverride override_opts)
        : trading_config_(config),
          api_key_(std::move(api_key)),
          api_secret_(std::move(api_secret)),
          host_(endpoints.rest.host),
          port_(endpoints.rest.port),
          connect_host_(override_opts.connect_host.empty()
                            ? host_
                            : std::move(override_opts.connect_host)),
          connect_port_(override_opts.connect_port.empty()
                            ? port_
                            : std::move(override_opts.connect_port)),
          tls_host_(override_opts.tls_server_host.has_value()
                        ? std::move(*override_opts.tls_server_host)
                        : host_),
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
          force_hmac_failure_(override_opts.force_hmac_failure),
          ctx_(QuantXCore::utils::make_client_tls_context(QuantXCore::utils::TlsClientOptions{
              std::move(override_opts.ca_bundle_path),
              override_opts.use_system_ca,
          })) {}

    [[nodiscard]] std::optional<OmsError> validate_supported_oms_market() const {
        if (!trading_config_.has_value() ||
            trading_config_->market_type == QuantXCore::config::MarketType::Spot) {
            return std::nullopt;
        }
        std::string message =
            "BinanceOmsClient only supports Spot OMS endpoints (/api/v3/order, /api/v3/account); ";
        if (trading_config_->market_type == QuantXCore::config::MarketType::UsdMFutures) {
            message += "MarketType::UsdMFutures OMS operations are not implemented";
        } else {
            message += "configured MarketType is not supported for OMS operations";
        }
        return make_field_error(
            OmsErrorCode::UnsupportedMarket,
            std::move(message),
            "market_type");
    }

    [[nodiscard]] std::optional<OmsError> validate_credentials() const {
        if (!is_valid_api_key(api_key_)) {
            return make_field_error(
                OmsErrorCode::ValidationError,
                "API key must be non-empty printable non-whitespace ASCII without CR/LF, NUL, or control characters",
                "api_key");
        }
        if (api_secret_.empty() ||
            api_secret_.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return make_field_error(
                OmsErrorCode::ValidationError,
                "API secret must be non-empty and within OpenSSL HMAC key length limits",
                "api_secret");
        }
        return std::nullopt;
    }

    [[nodiscard]] std::string sign_query_or_throw(std::string_view query_str) const {
        const auto signature = try_hmac_sha256_impl(api_secret_, query_str, force_hmac_failure_);
        if (!signature.has_value() || signature->size() != 64U) {
            throw SigningFailure("Failed to compute HMAC-SHA256 request signature");
        }
        return *signature;
    }

    template <typename TargetBuilder>
    OmsResult<SignedResponsePayload> send_signed_request(http::verb method,
                                                         TargetBuilder&& build_target,
                                                         bool retry_eligible,
                                                         std::stop_token stop_token) {
        if (auto market_err = validate_supported_oms_market(); market_err.has_value()) {
            return OmsResult<SignedResponsePayload>::failure(std::move(*market_err));
        }
        if (auto cred_err = validate_credentials(); cred_err.has_value()) {
            return OmsResult<SignedResponsePayload>::failure(std::move(*cred_err));
        }

        try {
            const auto current_timeouts = timeouts();
            const auto current_policy = retry_policy();

            auto make_request = [this, method, &build_target, current_timeouts]() {
                QuantXCore::utils::HttpsRequest request;
                request.method = method;
                request.connect_host = connect_host_;
                request.connect_port = connect_port_;
                request.tls_host = tls_host_;
                request.host_header = host_;
                request.target = build_target();
                request.headers = {
                    {"X-MBX-APIKEY", api_key_},
                    {"Content-Type", "application/x-www-form-urlencoded"},
                };
                request.timeouts = current_timeouts;
                request.test_hooks = test_hooks_;
                return request;
            };

            auto outcome = QuantXCore::utils::execute_https_with_retry(
                ctx_,
                make_request,
                current_policy,
                retry_eligible,
                std::move(stop_token),
                &cancellation_registry_,
                &dns_resolver_);

            if (const auto* err = std::get_if<QuantXCore::utils::HttpsError>(&outcome.result)) {
                OmsError oms_err;
                oms_err.code = map_transport_error_code(err->code);
                oms_err.message = err->message;
                oms_err.attempts = outcome.attempts;
                return OmsResult<SignedResponsePayload>::failure(std::move(oms_err));
            }

            auto& response = std::get<QuantXCore::utils::HttpsResponse>(outcome.result);
            if (response.status != static_cast<unsigned int>(http::status::ok)) {
                return OmsResult<SignedResponsePayload>::failure(make_http_error(
                    response.status,
                    response.body,
                    outcome.http_category,
                    outcome.retry_after,
                    outcome.rate_limit,
                    outcome.attempts,
                    outcome.retry_after_exceeded_max));
            }

            return OmsResult<SignedResponsePayload>::success(SignedResponsePayload{
                std::move(response.body),
                outcome.attempts,
                outcome.rate_limit,
            });
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const SigningFailure& e) {
            return OmsResult<SignedResponsePayload>::failure(make_field_error(
                OmsErrorCode::ValidationError,
                e.what(),
                "signature"));
        } catch (const std::exception& e) {
            return OmsResult<SignedResponsePayload>::failure(OmsError{
                OmsErrorCode::NetworkError,
                std::string("Unexpected OMS client failure: ") + e.what(),
                std::nullopt,
                std::nullopt,
                std::nullopt,
            });
        }
    }

    template <typename TargetBuilder>
    OrderResponse send_http_request(http::verb method,
                                    TargetBuilder&& build_target,
                                    bool retry_eligible,
                                    std::stop_token stop_token) {
        const auto payload_res = send_signed_request(
            method, std::forward<TargetBuilder>(build_target), retry_eligible, std::move(stop_token));
        if (!payload_res.ok()) {
            OrderResponse res_out;
            res_out.success = false;
            res_out.error = payload_res.error();
            res_out.raw_response = payload_res.error().message;
            return res_out;
        }

        OrderResponse res_out = parse_order_response_json(payload_res.value().body);
        if (!res_out.success && res_out.error.has_value()) {
            res_out.error->attempts = payload_res.value().attempts;
            res_out.error->rate_limit = payload_res.value().rate_limit;
        }
        return res_out;
    }

    std::optional<QuantXCore::config::TradingConfig> trading_config_;
    std::string api_key_;
    std::string api_secret_;
    std::string host_;
    std::string port_;
    std::string connect_host_;
    std::string connect_port_;
    std::string tls_host_;
    mutable std::mutex timeouts_mu_;
    QuantXCore::utils::HttpTimeoutConfig timeouts_;
    QuantXCore::utils::HttpRetryPolicy retry_policy_;
    QuantXCore::utils::HttpsTransportTestHooks test_hooks_;
    bool force_hmac_failure_{false};
    QuantXCore::utils::HttpCancellationRegistry cancellation_registry_;
    QuantXCore::utils::DnsResolverService dns_resolver_;
    ssl::context ctx_;
};

BinanceOmsClient::BinanceOmsClient(std::string api_key,
                                   std::string api_secret,
                                   QuantXCore::config::TradingConfig config,
                                   QuantXCore::utils::HttpTimeoutConfig timeouts,
                                   QuantXCore::utils::HttpRetryPolicy retry_policy)
    : impl_(std::make_unique<Impl>(
          std::move(api_key), std::move(api_secret), config, timeouts, retry_policy)) {}

BinanceOmsClient::BinanceOmsClient(std::string api_key,
                                   std::string api_secret,
                                   std::string host,
                                   std::string port,
                                   QuantXCore::utils::HttpTimeoutConfig timeouts,
                                   QuantXCore::utils::HttpRetryPolicy retry_policy)
    : impl_(std::make_unique<Impl>(std::move(api_key),
                                   std::move(api_secret),
                                   std::move(host),
                                   std::move(port),
                                   timeouts,
                                   retry_policy)) {}

BinanceOmsClient::BinanceOmsClient(TestConstructorTag, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BinanceOmsClient::~BinanceOmsClient() = default;

OrderResponse BinanceOmsClient::place_order(const OrderRequest& req, std::stop_token stop_token) {
    return impl_->place_order(req, std::move(stop_token));
}
OrderResponse BinanceOmsClient::cancel_order(const std::string& symbol,
                                             int64_t order_id,
                                             std::stop_token stop_token) {
    return impl_->cancel_order(symbol, order_id, std::move(stop_token));
}
OrderResponse BinanceOmsClient::query_order(const std::string& symbol,
                                            int64_t order_id,
                                            std::stop_token stop_token) {
    return impl_->query_order(symbol, order_id, std::move(stop_token));
}
BalanceResult BinanceOmsClient::get_account_balance(const std::string& asset,
                                                    std::stop_token stop_token) {
    return impl_->get_account_balance(asset, std::move(stop_token));
}

void BinanceOmsClient::set_timeouts(QuantXCore::utils::HttpTimeoutConfig timeouts) {
    impl_->set_timeouts(timeouts);
}

QuantXCore::utils::HttpTimeoutConfig BinanceOmsClient::timeouts() const {
    return impl_->timeouts();
}

void BinanceOmsClient::set_retry_policy(QuantXCore::utils::HttpRetryPolicy retry_policy) {
    impl_->set_retry_policy(retry_policy);
}

QuantXCore::utils::HttpRetryPolicy BinanceOmsClient::retry_policy() const {
    return impl_->retry_policy();
}

void BinanceOmsClient::cancel_all() noexcept {
    impl_->cancel_all();
}

std::optional<QuantXCore::config::TradingConfig> BinanceOmsClient::trading_config() const noexcept {
    return impl_->trading_config();
}

QuantXCore::config::Endpoint BinanceOmsClient::resolved_endpoint() const noexcept {
    return impl_->resolved_endpoint();
}

std::unique_ptr<BinanceOmsClient> detail::make_binance_oms_client_for_test(
    std::string api_key,
    std::string api_secret,
    QuantXCore::config::TradingConfig config,
    OmsClientConnectionOverride override_opts) {
    auto impl = std::make_unique<BinanceOmsClient::Impl>(
        std::move(api_key),
        std::move(api_secret),
        config,
        std::move(override_opts));
    return std::make_unique<BinanceOmsClient>(
        BinanceOmsClient::TestConstructorTag{}, std::move(impl));
}

std::unique_ptr<BinanceOmsClient> detail::make_binance_oms_client_for_test(
    std::string api_key,
    std::string api_secret,
    std::string host,
    std::string port,
    OmsClientConnectionOverride override_opts) {
    auto impl = std::make_unique<BinanceOmsClient::Impl>(
        std::move(api_key),
        std::move(api_secret),
        std::move(host),
        std::move(port),
        std::move(override_opts));
    return std::make_unique<BinanceOmsClient>(
        BinanceOmsClient::TestConstructorTag{}, std::move(impl));
}

} // namespace quantxcore::execution
