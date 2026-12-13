#ifndef QUANTXCORE_BINANCE_OMS_CLIENT_HPP
#define QUANTXCORE_BINANCE_OMS_CLIENT_HPP

#include <concepts>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"

namespace quantxcore::execution {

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
};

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
// Note: Constructing with a Futures TradingConfig resolves the Futures REST host/port
// and TLS SNI/hostname verification target via BinanceEndpoints, but does not imply
// Futures OMS order/account API support. Current REST paths remain Spot-specific
// (/api/v3/order, /api/v3/account) until dedicated Futures OMS support is implemented.
class BinanceOmsClient {
public:
    BinanceOmsClient(std::string api_key,
                     std::string api_secret,
                     QuantXCore::config::TradingConfig config = {});
    BinanceOmsClient(std::string api_key,
                     std::string api_secret,
                     std::string host,
                     std::string port);
    template <typename Host>
        requires std::convertible_to<Host, std::string_view>
    BinanceOmsClient(std::string api_key,
                     std::string api_secret,
                     Host&& host)
        : BinanceOmsClient(std::move(api_key),
                           std::move(api_secret),
                           std::string(std::forward<Host>(host)),
                           "443") {}
    ~BinanceOmsClient();

    // Send New Order (POST /api/v3/order)
    OrderResponse place_order(const OrderRequest& req);

    // Cancel Order (DELETE /api/v3/order)
    OrderResponse cancel_order(const std::string& symbol, int64_t order_id);

    // Query Order Status (GET /api/v3/order)
    OrderResponse query_order(const std::string& symbol, int64_t order_id);

    // Get Account Balance (GET /api/v3/account) -> Returns USDT free balance
    double get_account_balance(const std::string& asset = "USDT");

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
