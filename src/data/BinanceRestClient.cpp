#include "QuantXCore/data/BinanceRestClient.hpp"
#include "QuantXCore/utils/TlsUtils.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/version.hpp>
#include <iostream>
#include <utility>

namespace quantxcore::data {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

class BinanceRestClient::Impl {
public:
    explicit Impl(QuantXCore::config::TradingConfig config)
        : Impl(config, QuantXCore::config::resolve_binance_endpoints(config)) {}

    Impl(QuantXCore::config::TradingConfig config,
         detail::RestClientConnectionOverride override_opts)
        : Impl(config,
               QuantXCore::config::resolve_binance_endpoints(config),
               std::move(override_opts)) {}

    Impl(std::string host, std::string port, std::string depth_snapshot_path)
        : trading_config_(std::nullopt),
          host_(std::move(host)),
          port_(std::move(port)),
          depth_snapshot_path_(std::move(depth_snapshot_path)),
          connect_host_(host_),
          connect_port_(port_),
          tls_host_(host_),
          ioc_(),
          ctx_(QuantXCore::utils::make_client_tls_context()) {}

    Impl(std::string host,
         std::string port,
         std::string depth_snapshot_path,
         detail::RestClientConnectionOverride override_opts)
        : trading_config_(std::nullopt),
          host_(std::move(host)),
          port_(std::move(port)),
          depth_snapshot_path_(std::move(depth_snapshot_path)),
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

    OrderBookSnapshot fetch_order_book_snapshot(const std::string& symbol, int limit) {
        OrderBookSnapshot snapshot;
        try {
            tcp::resolver resolver(ioc_);
            ssl::stream<tcp::socket> stream(ioc_, ctx_);

            QuantXCore::utils::configure_client_tls_session(stream, tls_host_);

            auto const results = resolver.resolve(connect_host_, connect_port_);
            net::connect(stream.next_layer(), results);
            stream.handshake(ssl::stream_base::client);

            // Target URI: <depth_snapshot_path>?symbol=BTCUSDT&limit=1000
            std::string target = depth_snapshot_path_ + "?symbol=" + symbol + "&limit=" + std::to_string(limit);

            http::request<http::string_body> req{http::verb::get, target, 11};
            req.set(http::field::host, host_);
            req.set(http::field::user_agent, BOOST_BEAST_VERSION_STRING);

            http::write(stream, req);

            beast::flat_buffer buffer;
            http::response<http::string_body> res;
            http::read(stream, buffer, res);

            beast::error_code ec;
            stream.shutdown(ec);

            if (res.result() == http::status::ok) {
                auto json_data = nlohmann::json::parse(res.body());
                snapshot.last_update_id = json_data.at("lastUpdateId").get<int64_t>();

                for (const auto& item : json_data.at("bids")) {
                    double price = std::stod(item[0].get<std::string>());
                    double qty = std::stod(item[1].get<std::string>());
                    snapshot.bids.emplace_back(price, qty);
                }

                for (const auto& item : json_data.at("asks")) {
                    double price = std::stod(item[0].get<std::string>());
                    double qty = std::stod(item[1].get<std::string>());
                    snapshot.asks.emplace_back(price, qty);
                }
            } else {
                std::cerr << "[BinanceRestClient] HTTP Error: " << res.result_int() << " - " << res.body() << std::endl;
            }

        } catch (const std::exception& e) {
            std::cerr << "[BinanceRestClient] Exception: " << e.what() << std::endl;
        }

        return snapshot;
    }

    [[nodiscard]] std::optional<QuantXCore::config::TradingConfig> trading_config() const noexcept {
        return trading_config_;
    }

    [[nodiscard]] QuantXCore::config::Endpoint resolved_endpoint() const noexcept {
        return QuantXCore::config::Endpoint{host_, port_};
    }

    [[nodiscard]] std::string_view depth_snapshot_path() const noexcept {
        return depth_snapshot_path_;
    }

private:
    Impl(QuantXCore::config::TradingConfig config,
         const QuantXCore::config::BinanceEndpoints& endpoints)
        : trading_config_(config),
          host_(endpoints.rest.host),
          port_(endpoints.rest.port),
          depth_snapshot_path_(endpoints.depth_snapshot_path),
          connect_host_(host_),
          connect_port_(port_),
          tls_host_(host_),
          ioc_(),
          ctx_(QuantXCore::utils::make_client_tls_context()) {}

    Impl(QuantXCore::config::TradingConfig config,
         const QuantXCore::config::BinanceEndpoints& endpoints,
         detail::RestClientConnectionOverride override_opts)
        : trading_config_(config),
          host_(endpoints.rest.host),
          port_(endpoints.rest.port),
          depth_snapshot_path_(endpoints.depth_snapshot_path),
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

    std::optional<QuantXCore::config::TradingConfig> trading_config_;
    std::string host_;
    std::string port_;
    std::string depth_snapshot_path_;
    std::string connect_host_;
    std::string connect_port_;
    std::string tls_host_;
    net::io_context ioc_;
    ssl::context ctx_;
};

BinanceRestClient::BinanceRestClient(QuantXCore::config::TradingConfig config)
    : impl_(std::make_unique<Impl>(config)) {}

BinanceRestClient::BinanceRestClient(std::string host,
                                     std::string port,
                                     std::string depth_snapshot_path)
    : impl_(std::make_unique<Impl>(
          std::move(host), std::move(port), std::move(depth_snapshot_path))) {}

BinanceRestClient::BinanceRestClient(TestConstructorTag, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

BinanceRestClient::~BinanceRestClient() = default;

OrderBookSnapshot BinanceRestClient::fetch_order_book_snapshot(const std::string& symbol, int limit) {
    return impl_->fetch_order_book_snapshot(symbol, limit);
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
