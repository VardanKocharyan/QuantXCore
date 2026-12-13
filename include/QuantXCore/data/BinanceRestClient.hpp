#ifndef QUANTXCORE_BINANCE_REST_CLIENT_HPP
#define QUANTXCORE_BINANCE_REST_CLIENT_HPP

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

namespace quantxcore::data {

struct OrderBookSnapshot {
    int64_t last_update_id{0};
    std::vector<std::pair<double, double>> bids;
    std::vector<std::pair<double, double>> asks;
};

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
    explicit BinanceRestClient(QuantXCore::config::TradingConfig config = {});
    explicit BinanceRestClient(std::string host,
                               std::string port = "443",
                               std::string depth_snapshot_path = "/api/v3/depth");
    ~BinanceRestClient();

    // Fetch L2 Order Book Snapshot using the resolved depth snapshot path
    // (GET /api/v3/depth for Spot, GET /fapi/v1/depth for USD-M Futures).
    OrderBookSnapshot fetch_order_book_snapshot(const std::string& symbol, int limit = 1000);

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
