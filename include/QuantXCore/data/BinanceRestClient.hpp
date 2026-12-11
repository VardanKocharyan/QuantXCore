#ifndef QUANTXCORE_BINANCE_REST_CLIENT_HPP
#define QUANTXCORE_BINANCE_REST_CLIENT_HPP

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <nlohmann/json.hpp>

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
    std::string host,
    std::string port,
    RestClientConnectionOverride override_opts);

} // namespace detail

class BinanceRestClient {
public:
    BinanceRestClient(std::string host = "api.binance.com", std::string port = "443");
    ~BinanceRestClient();

    // Fetch L2 Order Book Snapshot (GET /api/v3/depth)
    OrderBookSnapshot fetch_order_book_snapshot(const std::string& symbol, int limit = 1000);

private:
    class Impl;
    struct TestConstructorTag {};
    std::unique_ptr<Impl> impl_;

    friend std::unique_ptr<BinanceRestClient> detail::make_binance_rest_client_for_test(
        std::string host,
        std::string port,
        detail::RestClientConnectionOverride override_opts);

public:
    BinanceRestClient(TestConstructorTag, std::unique_ptr<Impl> impl);
};

} // namespace quantxcore::data

#endif // QUANTXCORE_BINANCE_REST_CLIENT_HPP
