#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/utils/TlsUtils.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/version.hpp>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/ssl.h>

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <limits>
#include <new>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace quantxcore::execution {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

namespace {
constexpr std::size_t kMaxErrorBodySnippetBytes = 256;

std::string format_double(double val, int precision = 8) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(precision) << val;
    std::string str = oss.str();
    str.erase(str.find_last_not_of('0') + 1, std::string::npos);
    if (str.back() == '.') {
        str.pop_back();
    }
    return str;
}

[[nodiscard]] bool is_valid_asset_symbol(std::string_view asset) noexcept {
    if (asset.empty()) {
        return false;
    }
    for (const char c : asset) {
        const auto uc = static_cast<unsigned char>(c);
        // Require printable non-whitespace ASCII (0x21-0x7E).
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

[[nodiscard]] bool is_tls_error_code(const beast::error_code& ec) noexcept {
    if (ec.category() == net::error::get_ssl_category()) {
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        const auto packed = static_cast<unsigned long>(ec.value());
        if (ERR_GET_LIB(packed) == ERR_LIB_SSL &&
            ERR_GET_REASON(packed) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
            return false;
        }
#endif
        return true;
    }
    if (ec.category() == ssl::error::get_stream_category()) {
        return ec != ssl::error::stream_truncated &&
               ec != ssl::error::unspecified_system_error;
    }
    return false;
}

[[nodiscard]] OmsError make_http_error(unsigned int status, std::string_view body) {
    OmsError err;
    err.code = OmsErrorCode::HttpError;
    err.http_status = status;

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

std::string BinanceOmsClient::hmac_sha256(const std::string& secret, const std::string& payload) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;

    HMAC(EVP_sha256(),
         secret.data(), static_cast<int>(secret.length()),
         reinterpret_cast<const unsigned char*>(payload.data()), payload.length(),
         digest, &len);

    std::ostringstream oss;
    for (unsigned int i = 0; i < len; ++i) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digest[i]);
    }

    return oss.str();
}

class BinanceOmsClient::Impl {
public:
    Impl(std::string api_key,
         std::string api_secret,
         QuantXCore::config::TradingConfig config)
        : Impl(std::move(api_key),
               std::move(api_secret),
               config,
               QuantXCore::config::resolve_binance_endpoints(config)) {}

    Impl(std::string api_key,
         std::string api_secret,
         QuantXCore::config::TradingConfig config,
         detail::OmsClientConnectionOverride override_opts)
        : Impl(std::move(api_key),
               std::move(api_secret),
               config,
               QuantXCore::config::resolve_binance_endpoints(config),
               std::move(override_opts)) {}

    Impl(std::string api_key, std::string api_secret, std::string host, std::string port)
        : trading_config_(std::nullopt),
          api_key_(std::move(api_key)),
          api_secret_(std::move(api_secret)),
          host_(std::move(host)),
          port_(std::move(port)),
          connect_host_(host_),
          connect_port_(port_),
          tls_host_(host_),
          ioc_(),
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
          ioc_(),
          ctx_(QuantXCore::utils::make_client_tls_context(QuantXCore::utils::TlsClientOptions{
              std::move(override_opts.ca_bundle_path),
              override_opts.use_system_ca,
          })) {}

    OrderResponse place_order(const OrderRequest& req) {
        std::stringstream query;
        int64_t timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        query << "symbol=" << req.symbol
              << "&side=" << (req.side == OrderSide::BUY ? "BUY" : "SELL")
              << "&type=" << (req.type == OrderType::LIMIT ? "LIMIT" : "MARKET")
              << "&quantity=" << format_double(req.quantity, 6);

        if (req.type == OrderType::LIMIT) {
            query << "&price=" << format_double(req.price, 2);
            query << "&timeInForce=";
            switch (req.time_in_force) {
                case TimeInForce::GTC: query << "GTC"; break;
                case TimeInForce::IOC: query << "IOC"; break;
                case TimeInForce::FOK: query << "FOK"; break;
            }
        }

        if (!req.client_order_id.empty()) {
            query << "&newClientOrderId=" << req.client_order_id;
        }

        query << "&timestamp=" << timestamp;

        std::string query_str = query.str();
        std::string signature = BinanceOmsClient::hmac_sha256(api_secret_, query_str);
        std::string full_target = "/api/v3/order?" + query_str + "&signature=" + signature;

        return send_http_request(http::verb::post, full_target);
    }

    OrderResponse cancel_order(const std::string& symbol, int64_t order_id) {
        int64_t timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        std::string query_str = "symbol=" + symbol + "&orderId=" + std::to_string(order_id) +
                                "&timestamp=" + std::to_string(timestamp);
        std::string signature = BinanceOmsClient::hmac_sha256(api_secret_, query_str);
        std::string full_target = "/api/v3/order?" + query_str + "&signature=" + signature;

        return send_http_request(http::verb::delete_, full_target);
    }

    OrderResponse query_order(const std::string& symbol, int64_t order_id) {
        int64_t timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        std::string query_str = "symbol=" + symbol + "&orderId=" + std::to_string(order_id) +
                                "&timestamp=" + std::to_string(timestamp);
        std::string signature = BinanceOmsClient::hmac_sha256(api_secret_, query_str);
        std::string full_target = "/api/v3/order?" + query_str + "&signature=" + signature;

        return send_http_request(http::verb::get, full_target);
    }

    BalanceResult get_account_balance(const std::string& asset) {
        if (!is_valid_asset_symbol(asset)) {
            return BalanceResult::failure(make_field_error(
                OmsErrorCode::ValidationError,
                "Asset symbol must be non-empty printable ASCII without whitespace",
                "asset"));
        }

        int64_t timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        std::string query_str = "timestamp=" + std::to_string(timestamp);
        std::string signature = BinanceOmsClient::hmac_sha256(api_secret_, query_str);
        std::string full_target = "/api/v3/account?" + query_str + "&signature=" + signature;

        const auto body_res = send_signed_get_request(full_target);
        if (!body_res.ok()) {
            return BalanceResult::failure(body_res.error());
        }

        return parse_account_balance_json(body_res.value(), asset);
    }

    [[nodiscard]] std::optional<QuantXCore::config::TradingConfig> trading_config() const noexcept {
        return trading_config_;
    }

    [[nodiscard]] QuantXCore::config::Endpoint resolved_endpoint() const noexcept {
        return QuantXCore::config::Endpoint{host_, port_};
    }

private:
    Impl(std::string api_key,
         std::string api_secret,
         QuantXCore::config::TradingConfig config,
         const QuantXCore::config::BinanceEndpoints& endpoints)
        : trading_config_(config),
          api_key_(std::move(api_key)),
          api_secret_(std::move(api_secret)),
          host_(endpoints.rest.host),
          port_(endpoints.rest.port),
          connect_host_(host_),
          connect_port_(port_),
          tls_host_(host_),
          ioc_(),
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
          ioc_(),
          ctx_(QuantXCore::utils::make_client_tls_context(QuantXCore::utils::TlsClientOptions{
              std::move(override_opts.ca_bundle_path),
              override_opts.use_system_ca,
          })) {}

    OmsResult<std::string> send_signed_get_request(const std::string& target) {
        try {
            // Use a per-request io_context so concurrent get_account_balance() calls
            // never race with each other or with order requests sharing ioc_.
            net::io_context local_ioc;
            tcp::resolver resolver(local_ioc);
            ssl::stream<tcp::socket> stream(local_ioc, ctx_);

            try {
                QuantXCore::utils::configure_client_tls_session(stream, tls_host_);
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception& e) {
                return OmsResult<std::string>::failure(OmsError{
                    OmsErrorCode::TlsError,
                    std::string("TLS session configuration failed: ") + e.what(),
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                });
            }

            beast::error_code ec;
            const auto results = resolver.resolve(connect_host_, connect_port_, ec);
            if (ec) {
                return OmsResult<std::string>::failure(OmsError{
                    OmsErrorCode::NetworkError,
                    "DNS resolution failed: " + ec.message(),
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                });
            }

            net::connect(stream.next_layer(), results, ec);
            if (ec) {
                return OmsResult<std::string>::failure(OmsError{
                    OmsErrorCode::NetworkError,
                    "TCP connection failed: " + ec.message(),
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                });
            }

            stream.handshake(ssl::stream_base::client, ec);
            if (ec) {
                return OmsResult<std::string>::failure(OmsError{
                    is_tls_error_code(ec) ? OmsErrorCode::TlsError : OmsErrorCode::NetworkError,
                    "TLS handshake failed: " + ec.message(),
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                });
            }

            http::request<http::string_body> req{http::verb::get, target, 11};
            req.set(http::field::host, host_);
            req.set(http::field::user_agent, BOOST_BEAST_VERSION_STRING);
            req.set("X-MBX-APIKEY", api_key_);
            req.set(http::field::content_type, "application/x-www-form-urlencoded");

            http::write(stream, req, ec);
            if (ec) {
                return OmsResult<std::string>::failure(OmsError{
                    is_tls_error_code(ec) ? OmsErrorCode::TlsError : OmsErrorCode::NetworkError,
                    "HTTP request write failed: " + ec.message(),
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                });
            }

            beast::flat_buffer buffer;
            http::response<http::string_body> res;
            http::read(stream, buffer, res, ec);
            if (ec) {
                return OmsResult<std::string>::failure(OmsError{
                    is_tls_error_code(ec) ? OmsErrorCode::TlsError : OmsErrorCode::NetworkError,
                    "HTTP response read failed: " + ec.message(),
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                });
            }

            beast::error_code shutdown_ec;
            stream.shutdown(shutdown_ec);

            if (res.result() != http::status::ok) {
                return OmsResult<std::string>::failure(
                    make_http_error(res.result_int(), res.body()));
            }

            return OmsResult<std::string>::success(std::move(res.body()));
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception& e) {
            return OmsResult<std::string>::failure(OmsError{
                OmsErrorCode::NetworkError,
                std::string("Unexpected OMS client failure: ") + e.what(),
                std::nullopt,
                std::nullopt,
                std::nullopt,
            });
        }
    }

    OrderResponse send_http_request(http::verb method, const std::string& target) {
        OrderResponse res_out;
        try {
            tcp::resolver resolver(ioc_);
            ssl::stream<tcp::socket> stream(ioc_, ctx_);

            QuantXCore::utils::configure_client_tls_session(stream, tls_host_);

            auto const results = resolver.resolve(connect_host_, connect_port_);
            net::connect(stream.next_layer(), results);
            stream.handshake(ssl::stream_base::client);

            http::request<http::string_body> req{method, target, 11};
            req.set(http::field::host, host_);
            req.set(http::field::user_agent, BOOST_BEAST_VERSION_STRING);
            req.set("X-MBX-APIKEY", api_key_);
            req.set(http::field::content_type, "application/x-www-form-urlencoded");

            http::write(stream, req);

            beast::flat_buffer buffer;
            http::response<http::string_body> res;
            http::read(stream, buffer, res);

            beast::error_code ec;
            stream.shutdown(ec);

            res_out.raw_response = res.body();
            if (res.result() == http::status::ok) {
                res_out.success = true;
                auto json = nlohmann::json::parse(res.body());
                if (json.contains("orderId")) res_out.order_id = json["orderId"].get<int64_t>();
                if (json.contains("status")) res_out.status = json["status"].get<std::string>();
                if (json.contains("executedQty")) res_out.executed_qty = std::stod(json["executedQty"].get<std::string>());
            } else {
                res_out.success = false;
            }
        } catch (const std::exception& e) {
            res_out.success = false;
            res_out.raw_response = std::string("Exception: ") + e.what();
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
    net::io_context ioc_;
    ssl::context ctx_;
};

BinanceOmsClient::BinanceOmsClient(std::string api_key,
                                   std::string api_secret,
                                   QuantXCore::config::TradingConfig config)
    : impl_(std::make_unique<Impl>(std::move(api_key), std::move(api_secret), config)) {}

BinanceOmsClient::BinanceOmsClient(std::string api_key, std::string api_secret, std::string host, std::string port)
    : impl_(std::make_unique<Impl>(std::move(api_key), std::move(api_secret), std::move(host), std::move(port))) {}

BinanceOmsClient::BinanceOmsClient(TestConstructorTag, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BinanceOmsClient::~BinanceOmsClient() = default;

OrderResponse BinanceOmsClient::place_order(const OrderRequest& req) { return impl_->place_order(req); }
OrderResponse BinanceOmsClient::cancel_order(const std::string& symbol, int64_t order_id) { return impl_->cancel_order(symbol, order_id); }
OrderResponse BinanceOmsClient::query_order(const std::string& symbol, int64_t order_id) { return impl_->query_order(symbol, order_id); }
BalanceResult BinanceOmsClient::get_account_balance(const std::string& asset) { return impl_->get_account_balance(asset); }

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
