#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <variant>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <gtest/gtest.h>

#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/BinanceRestClient.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/utils/HttpTimeoutConfig.hpp"
#include "QuantXCore/utils/HttpsTransport.hpp"
#include "QuantXCore/utils/TlsUtils.hpp"

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
using tcp = asio::ip::tcp;
using namespace std::chrono_literals;

using QuantXCore::config::Environment;
using QuantXCore::config::MarketType;
using QuantXCore::config::TradingConfig;
using QuantXCore::utils::DnsResolverService;
using QuantXCore::utils::HttpRequestPhase;
using QuantXCore::utils::HttpsError;
using QuantXCore::utils::HttpsErrorCode;
using QuantXCore::utils::HttpsRequest;
using QuantXCore::utils::HttpsResponse;
using QuantXCore::utils::HttpTimeoutConfig;
using QuantXCore::utils::is_valid_http_timeout_config;
using QuantXCore::utils::validate_http_timeout_config;
using quantxcore::data::BinanceRestClient;
using quantxcore::data::RestErrorCode;
using quantxcore::execution::BinanceOmsClient;
using quantxcore::execution::OmsErrorCode;
using quantxcore::execution::OrderRequest;
using quantxcore::execution::OrderSide;
using quantxcore::execution::OrderType;

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const noexcept { ::EVP_PKEY_free(p); }
};
struct X509Deleter {
    void operator()(X509* x) const noexcept { ::X509_free(x); }
};
struct X509ExtDeleter {
    void operator()(X509_EXTENSION* ext) const noexcept { ::X509_EXTENSION_free(ext); }
};
struct BioDeleter {
    void operator()(BIO* b) const noexcept { ::BIO_free(b); }
};

using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using X509ExtPtr = std::unique_ptr<X509_EXTENSION, X509ExtDeleter>;
using BioPtr = std::unique_ptr<BIO, BioDeleter>;

struct TestCertKeyPair {
    X509Ptr cert;
    EvpPkeyPtr key;
};

EvpPkeyPtr make_test_ec_key() {
    EvpPkeyPtr key(::EVP_EC_gen("P-256"));
    if (!key) {
        throw std::runtime_error("EVP_EC_gen(P-256) failed");
    }
    return key;
}

void add_test_x509_ext(X509* issuer, X509* subject, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    ::X509V3_set_ctx(&ctx, issuer, subject, nullptr, nullptr, 0);
    X509ExtPtr ext(::X509V3_EXT_conf_nid(nullptr, &ctx, nid, value));
    if (!ext || ::X509_add_ext(subject, ext.get(), -1) != 1) {
        throw std::runtime_error("Failed to add X509 extension");
    }
}

TestCertKeyPair make_test_ca(const std::string& cn, long serial) {
    EvpPkeyPtr key = make_test_ec_key();
    X509Ptr cert(::X509_new());
    if (!cert ||
        ::X509_set_version(cert.get(), 2) != 1 ||
        ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), serial) != 1 ||
        ::X509_time_adj_ex(::X509_getm_notBefore(cert.get()), 0, -3600, nullptr) == nullptr ||
        ::X509_time_adj_ex(::X509_getm_notAfter(cert.get()), 0, 86400, nullptr) == nullptr ||
        ::X509_set_pubkey(cert.get(), key.get()) != 1) {
        throw std::runtime_error("Failed to initialize test CA certificate");
    }

    X509_NAME* name = ::X509_get_subject_name(cert.get());
    if (::X509_NAME_add_entry_by_txt(
            name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(cn.c_str()),
            static_cast<int>(cn.size()), -1, 0) != 1 ||
        ::X509_set_issuer_name(cert.get(), name) != 1) {
        throw std::runtime_error("Failed to set test CA subject/issuer");
    }

    add_test_x509_ext(cert.get(), cert.get(), NID_basic_constraints, "critical,CA:TRUE");
    add_test_x509_ext(cert.get(), cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign");
    add_test_x509_ext(cert.get(), cert.get(), NID_subject_key_identifier, "hash");

    if (::X509_sign(cert.get(), key.get(), ::EVP_sha256()) == 0) {
        throw std::runtime_error("X509_sign failed for test CA");
    }
    return TestCertKeyPair{std::move(cert), std::move(key)};
}

TestCertKeyPair make_test_leaf(const TestCertKeyPair& ca,
                               const std::string& cn,
                               const std::string& san,
                               long serial) {
    EvpPkeyPtr key = make_test_ec_key();
    X509Ptr cert(::X509_new());
    if (!cert ||
        ::X509_set_version(cert.get(), 2) != 1 ||
        ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), serial) != 1 ||
        ::X509_time_adj_ex(::X509_getm_notBefore(cert.get()), 0, -3600, nullptr) == nullptr ||
        ::X509_time_adj_ex(::X509_getm_notAfter(cert.get()), 0, 86400, nullptr) == nullptr ||
        ::X509_set_pubkey(cert.get(), key.get()) != 1) {
        throw std::runtime_error("Failed to initialize test leaf certificate");
    }

    X509_NAME* subject = ::X509_get_subject_name(cert.get());
    if (::X509_NAME_add_entry_by_txt(
            subject, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(cn.c_str()),
            static_cast<int>(cn.size()), -1, 0) != 1 ||
        ::X509_set_issuer_name(cert.get(), ::X509_get_subject_name(ca.cert.get())) != 1) {
        throw std::runtime_error("Failed to set test leaf subject/issuer");
    }

    add_test_x509_ext(ca.cert.get(), cert.get(), NID_basic_constraints, "critical,CA:FALSE");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_key_usage, "critical,digitalSignature");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_ext_key_usage, "serverAuth");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_subject_alt_name, san.c_str());

    if (::X509_sign(cert.get(), ca.key.get(), ::EVP_sha256()) == 0) {
        throw std::runtime_error("X509_sign failed for test leaf");
    }
    return TestCertKeyPair{std::move(cert), std::move(key)};
}

std::string cert_to_pem(X509* cert) {
    BioPtr bio(::BIO_new(::BIO_s_mem()));
    if (!bio || ::PEM_write_bio_X509(bio.get(), cert) != 1) {
        throw std::runtime_error("PEM_write_bio_X509 failed");
    }
    char* data = nullptr;
    const long len = ::BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(len));
}

std::string key_to_pem(EVP_PKEY* key) {
    BioPtr bio(::BIO_new(::BIO_s_mem()));
    if (!bio ||
        ::PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        throw std::runtime_error("PEM_write_bio_PrivateKey failed");
    }
    char* data = nullptr;
    const long len = ::BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(len));
}

void write_text_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Failed to open temp file for writing: " + path.string());
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out) {
        throw std::runtime_error("Failed to write temp file: " + path.string());
    }
}

enum class ConnectionScript {
    RespondOk,
    StallBeforeTlsHandshake,
    StallAfterHandshakeNeverRead,
    StallAfterReadNeverRespond,
    StallMidHttpResponse,
    RespondWithoutTlsShutdown,
};

struct ScriptedConnection {
    ConnectionScript behavior{ConnectionScript::RespondOk};
    std::string response_body;
};

/// Multi-connection local TLS server for deterministic offline timeout/cancellation tests.
/// Each accepted connection runs on its own worker thread so stalled connections never
/// block subsequent or concurrent connections.
class ControllableTlsServer {
public:
    ControllableTlsServer(const TestCertKeyPair& leaf,
                          std::vector<ScriptedConnection> scripts,
                          ScriptedConnection fallback = {ConnectionScript::RespondOk, "{}"})
        : ssl_ctx_(ssl::context::tls_server),
          acceptor_(ioc_, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)),
          scripts_(scripts.begin(), scripts.end()),
          fallback_(std::move(fallback)) {
        const std::string cert_pem = cert_to_pem(leaf.cert.get());
        const std::string key_pem = key_to_pem(leaf.key.get());
        ssl_ctx_.use_certificate_chain(asio::buffer(cert_pem));
        ssl_ctx_.use_private_key(asio::buffer(key_pem), ssl::context::pem);

        port_ = acceptor_.local_endpoint().port();
        start_accept();
        accept_thread_ = std::thread([this] { ioc_.run(); });
    }

    ~ControllableTlsServer() { stop(); }

    ControllableTlsServer(const ControllableTlsServer&) = delete;
    ControllableTlsServer& operator=(const ControllableTlsServer&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    [[nodiscard]] int accepted_connections() const noexcept {
        return accepted_connections_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool wait_for_accepted(int expected_count, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [this, expected_count] {
            return accepted_connections_.load(std::memory_order_acquire) >= expected_count;
        });
    }

    [[nodiscard]] bool wait_for_requests_read(int expected_count,
                                              std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [this, expected_count] {
            return requests_read_.load(std::memory_order_acquire) >= expected_count;
        });
    }

    void release_stalled() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            release_stalled_ = true;
        }
        cv_.notify_all();
    }

    void stop() {
        if (stopped_.exchange(true)) {
            return;
        }
        release_stalled();
        asio::post(ioc_, [this] {
            boost::system::error_code ec;
            acceptor_.close(ec);
        });
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        std::vector<std::thread> workers;
        {
            std::lock_guard<std::mutex> lock(workers_mu_);
            workers.swap(workers_);
        }
        for (auto& w : workers) {
            if (w.joinable()) {
                w.join();
            }
        }
    }

private:
    ScriptedConnection next_script() {
        std::lock_guard<std::mutex> lock(mu_);
        if (!scripts_.empty()) {
            auto s = std::move(scripts_.front());
            scripts_.pop_front();
            return s;
        }
        return fallback_;
    }

    void wait_until_released() {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_for(lock, 10s, [this] { return release_stalled_ || stopped_.load(); });
    }

    void start_accept() {
        acceptor_.async_accept([this](const boost::system::error_code& ec, tcp::socket socket) {
            if (ec || stopped_.load(std::memory_order_acquire)) {
                return;
            }

            {
                std::lock_guard<std::mutex> lock(mu_);
                accepted_connections_.fetch_add(1, std::memory_order_release);
            }
            cv_.notify_all();

            ScriptedConnection script = next_script();
            {
                std::lock_guard<std::mutex> wlock(workers_mu_);
                workers_.emplace_back(
                    [this, sock = std::move(socket), s = std::move(script)]() mutable {
                        handle_connection(std::move(sock), s);
                    });
            }

            start_accept();
        });
    }

    void handle_connection(tcp::socket socket, const ScriptedConnection& script) {
        if (script.behavior == ConnectionScript::StallBeforeTlsHandshake) {
            wait_until_released();
            boost::system::error_code ignore_ec;
            socket.close(ignore_ec);
            return;
        }

        if (script.behavior == ConnectionScript::StallAfterHandshakeNeverRead) {
            boost::system::error_code opt_ec;
            socket.set_option(asio::socket_base::receive_buffer_size(4096), opt_ec);
        }

        ssl::stream<tcp::socket> stream(std::move(socket), ssl_ctx_);
        boost::system::error_code ec;
        stream.handshake(ssl::stream_base::server, ec);
        if (ec) {
            return;
        }

        if (script.behavior == ConnectionScript::StallAfterHandshakeNeverRead) {
            wait_until_released();
            boost::system::error_code ignore_ec;
            stream.next_layer().close(ignore_ec);
            return;
        }

        beast::flat_buffer buffer;
        http::request<http::string_body> req;
        http::read(stream, buffer, req, ec);
        if (ec) {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            requests_read_.fetch_add(1, std::memory_order_release);
        }
        cv_.notify_all();

        if (script.behavior == ConnectionScript::StallAfterReadNeverRespond) {
            wait_until_released();
            boost::system::error_code ignore_ec;
            stream.next_layer().close(ignore_ec);
            return;
        }

        if (script.behavior == ConnectionScript::StallMidHttpResponse) {
            const std::string partial =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: 512\r\n\r\n"
                "{\"lastUpdateId\":100";
            asio::write(stream, asio::buffer(partial), ec);
            wait_until_released();
            boost::system::error_code ignore_ec;
            stream.next_layer().close(ignore_ec);
            return;
        }

        http::response<http::string_body> res{http::status::ok, req.version()};
        res.set(http::field::content_type, "application/json");
        res.keep_alive(false);
        res.body() = script.response_body;
        res.prepare_payload();
        http::write(stream, res, ec);
        if (ec) {
            return;
        }

        if (script.behavior == ConnectionScript::RespondWithoutTlsShutdown) {
            wait_until_released();
            boost::system::error_code ignore_ec;
            stream.next_layer().close(ignore_ec);
            return;
        }

        stream.shutdown(ec);
    }

    asio::io_context ioc_;
    ssl::context ssl_ctx_;
    tcp::acceptor acceptor_;
    std::uint16_t port_{0};
    std::atomic<bool> stopped_{false};
    std::atomic<int> accepted_connections_{0};
    std::atomic<int> requests_read_{0};

    std::mutex mu_;
    std::condition_variable cv_;
    bool release_stalled_{false};
    std::deque<ScriptedConnection> scripts_;
    ScriptedConnection fallback_;

    std::mutex workers_mu_;
    std::vector<std::thread> workers_;
    std::thread accept_thread_;
};

const std::string kValidDepthSnapshotJson =
    R"({"lastUpdateId":1027024,"bids":[["50000.00","1.50"]],"asks":[["50001.00","2.00"]]})";

const std::string kValidBalanceJson =
    R"({"balances":[{"asset":"USDT","free":"1234.56","locked":"0.00"}]})";

const std::string kValidOrderJson =
    R"({"orderId":987654,"clientOrderId":"cid-timeout-987654","status":"NEW","executedQty":"0.00000000","cummulativeQuoteQty":"0.00000000"})";

class HttpTimeoutCancellationFixture : public ::testing::Test {
protected:
    void SetUp() override {
        std::random_device rd;
        temp_dir_ = std::filesystem::temp_directory_path() /
                    ("quantxcore_timeout_test_" + std::to_string(rd()));
        std::filesystem::create_directories(temp_dir_);

        ca_ = make_test_ca("QuantXCore Timeout Test CA", 1001);
        spot_leaf_ = make_test_leaf(
            ca_, "testnet.binance.vision", "DNS:testnet.binance.vision,DNS:localhost,IP:127.0.0.1",
            1002);
        futures_leaf_ = make_test_leaf(
            ca_, "demo-fapi.binance.com", "DNS:demo-fapi.binance.com,DNS:localhost,IP:127.0.0.1",
            1003);

        ca_path_ = temp_dir_ / "ca.pem";
        write_text_file(ca_path_, cert_to_pem(ca_.cert.get()));
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    std::unique_ptr<BinanceRestClient> make_rest_client(
        std::uint16_t port,
        HttpTimeoutConfig timeouts = {},
        TradingConfig config = TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        std::optional<std::chrono::milliseconds> dns_delay = std::nullopt,
        std::optional<std::chrono::milliseconds> connect_delay = std::nullopt) {
        quantxcore::data::detail::RestClientConnectionOverride opts;
        opts.connect_host = "127.0.0.1";
        opts.connect_port = std::to_string(port);
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.timeouts = timeouts;
        opts.simulated_dns_delay = dns_delay;
        opts.simulated_connect_delay = connect_delay;
        return quantxcore::data::detail::make_binance_rest_client_for_test(config, std::move(opts));
    }

    std::unique_ptr<BinanceOmsClient> make_oms_client(
        std::uint16_t port,
        HttpTimeoutConfig timeouts = {},
        TradingConfig config = TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        std::optional<std::chrono::milliseconds> dns_delay = std::nullopt,
        std::optional<std::chrono::milliseconds> connect_delay = std::nullopt) {
        quantxcore::execution::detail::OmsClientConnectionOverride opts;
        opts.connect_host = "127.0.0.1";
        opts.connect_port = std::to_string(port);
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.timeouts = timeouts;
        opts.simulated_dns_delay = dns_delay;
        opts.simulated_connect_delay = connect_delay;
        return quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key", "test_api_secret", config, std::move(opts));
    }

    std::filesystem::path temp_dir_;
    std::filesystem::path ca_path_;
    TestCertKeyPair ca_;
    TestCertKeyPair spot_leaf_;
    TestCertKeyPair futures_leaf_;
};

TEST(HttpTimeoutConfigPropertyTest, ValidationAcceptsAllPositiveAndRejectsAnyNonPositive) {
    const std::array<std::chrono::milliseconds, 3> candidates{-1ms, 0ms, 1ms};

    int valid_count = 0;
    int invalid_count = 0;

    for (auto dns : candidates) {
        for (auto conn : candidates) {
            for (auto tls : candidates) {
                for (auto wr : candidates) {
                    for (auto rd : candidates) {
                        for (auto sd : candidates) {
                            const HttpTimeoutConfig cfg{dns, conn, tls, wr, rd, sd};
                            const bool expected_valid =
                                dns > 0ms && conn > 0ms && tls > 0ms &&
                                wr > 0ms && rd > 0ms && sd > 0ms;

                            EXPECT_EQ(is_valid_http_timeout_config(cfg), expected_valid);
                            if (expected_valid) {
                                EXPECT_NO_THROW(validate_http_timeout_config(cfg));
                                ++valid_count;
                            } else {
                                EXPECT_THROW(validate_http_timeout_config(cfg),
                                             std::invalid_argument);
                                ++invalid_count;
                            }
                        }
                    }
                }
            }
        }
    }

    EXPECT_EQ(valid_count, 1);
    EXPECT_EQ(invalid_count, 728);
}

TEST(HttpTimeoutConfigPropertyTest, ClientSetTimeoutsRejectsInvalidAndPreservesPrevious) {
    BinanceRestClient rest_client;
    const auto initial_rest = rest_client.timeouts();
    HttpTimeoutConfig bad = initial_rest;
    bad.read_timeout = 0ms;
    EXPECT_THROW(rest_client.set_timeouts(bad), std::invalid_argument);
    EXPECT_EQ(rest_client.timeouts(), initial_rest);

    BinanceOmsClient oms_client("k", "s");
    const auto initial_oms = oms_client.timeouts();
    bad = initial_oms;
    bad.dns_timeout = -5ms;
    EXPECT_THROW(oms_client.set_timeouts(bad), std::invalid_argument);
    EXPECT_EQ(oms_client.timeouts(), initial_oms);
}

TEST(HttpErrorClassificationTest, ErrorCodeNamesCoverTimeoutAndCancelledUniquely) {
    const std::array<HttpsErrorCode, 4> transport_codes{
        HttpsErrorCode::TimeoutError,
        HttpsErrorCode::CancelledError,
        HttpsErrorCode::TlsError,
        HttpsErrorCode::NetworkError,
    };
    std::set<std::string_view> transport_names;
    for (const auto code : transport_codes) {
        const auto name = QuantXCore::utils::to_string(code);
        EXPECT_FALSE(name.empty());
        EXPECT_NE(name, "Unknown");
        EXPECT_TRUE(transport_names.insert(name).second);
    }

    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::TimeoutError), "TimeoutError");
    EXPECT_EQ(quantxcore::data::to_string(RestErrorCode::CancelledError), "CancelledError");
    EXPECT_EQ(quantxcore::execution::to_string(OmsErrorCode::TimeoutError), "TimeoutError");
    EXPECT_EQ(quantxcore::execution::to_string(OmsErrorCode::CancelledError), "CancelledError");
}

TEST_F(HttpTimeoutCancellationFixture, RestClientDnsTimeoutReturnsTimeoutError) {
    ControllableTlsServer server(spot_leaf_, {});
    HttpTimeoutConfig cfg;
    cfg.dns_timeout = 40ms;

    auto client = make_rest_client(
        server.port(), cfg, TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        /*dns_delay=*/500ms);

    const auto start = std::chrono::steady_clock::now();
    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 10);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, RestErrorCode::TimeoutError);
    EXPECT_NE(result.error().message.find("DNS resolution"), std::string::npos);
    EXPECT_LT(elapsed, 400ms);
    EXPECT_EQ(server.accepted_connections(), 0);
}

TEST_F(HttpTimeoutCancellationFixture, OmsClientDnsTimeoutReturnsTimeoutError) {
    ControllableTlsServer server(spot_leaf_, {});
    HttpTimeoutConfig cfg;
    cfg.dns_timeout = 40ms;

    auto client = make_oms_client(
        server.port(), cfg, TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        /*dns_delay=*/500ms);

    const auto balance = client->get_account_balance("USDT");
    ASSERT_TRUE(balance.has_error());
    EXPECT_EQ(balance.error().code, OmsErrorCode::TimeoutError);
    EXPECT_NE(balance.error().message.find("DNS resolution"), std::string::npos);

    const auto order = client->query_order("BTCUSDT", 42);
    EXPECT_FALSE(order.success);
    ASSERT_TRUE(order.error.has_value());
    EXPECT_EQ(order.error->code, OmsErrorCode::TimeoutError);
    EXPECT_EQ(server.accepted_connections(), 0);
}

TEST_F(HttpTimeoutCancellationFixture, RestAndOmsTcpConnectTimeoutReturnsTimeoutError) {
    ControllableTlsServer server(spot_leaf_, {});
    HttpTimeoutConfig cfg;
    cfg.connect_timeout = 40ms;

    auto rest_client = make_rest_client(
        server.port(), cfg, TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        std::nullopt, /*connect_delay=*/500ms);

    const auto rest_res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
    ASSERT_TRUE(rest_res.has_error());
    EXPECT_EQ(rest_res.error().code, RestErrorCode::TimeoutError);
    EXPECT_NE(rest_res.error().message.find("TCP connection"), std::string::npos);

    auto oms_client = make_oms_client(
        server.port(), cfg, TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        std::nullopt, /*connect_delay=*/500ms);

    const auto oms_res = oms_client->get_account_balance("USDT");
    ASSERT_TRUE(oms_res.has_error());
    EXPECT_EQ(oms_res.error().code, OmsErrorCode::TimeoutError);
    EXPECT_NE(oms_res.error().message.find("TCP connection"), std::string::npos);
}

TEST_F(HttpTimeoutCancellationFixture, RestClientTlsHandshakeTimeoutClassifiedAsTimeoutNotTls) {
    ControllableTlsServer server(
        spot_leaf_, {{ConnectionScript::StallBeforeTlsHandshake, ""}});
    HttpTimeoutConfig cfg;
    cfg.tls_handshake_timeout = 50ms;

    auto client = make_rest_client(server.port(), cfg);
    const auto start = std::chrono::steady_clock::now();
    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 10);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, RestErrorCode::TimeoutError);
    EXPECT_NE(result.error().message.find("TLS handshake"), std::string::npos);
    EXPECT_LT(elapsed, 500ms);
    EXPECT_EQ(server.accepted_connections(), 1);
}

TEST_F(HttpTimeoutCancellationFixture, OmsClientTlsHandshakeTimeoutForBalanceAndOrder) {
    ControllableTlsServer server(
        spot_leaf_,
        {{ConnectionScript::StallBeforeTlsHandshake, ""},
         {ConnectionScript::StallBeforeTlsHandshake, ""}});
    HttpTimeoutConfig cfg;
    cfg.tls_handshake_timeout = 50ms;

    auto client = make_oms_client(server.port(), cfg);

    const auto balance = client->get_account_balance("USDT");
    ASSERT_TRUE(balance.has_error());
    EXPECT_EQ(balance.error().code, OmsErrorCode::TimeoutError);
    EXPECT_NE(balance.error().message.find("TLS handshake"), std::string::npos);

    OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = OrderSide::BUY;
    req.type = OrderType::MARKET;
    req.quantity = 0.01;
    const auto order = client->place_order(req);
    EXPECT_FALSE(order.success);
    ASSERT_TRUE(order.error.has_value());
    EXPECT_EQ(order.error->code, OmsErrorCode::TimeoutError);
}

TEST_F(HttpTimeoutCancellationFixture, TransportHttpWriteTimeoutOnStalledReader) {
    ControllableTlsServer server(
        spot_leaf_, {{ConnectionScript::StallAfterHandshakeNeverRead, ""}});

    auto ssl_ctx = QuantXCore::utils::make_client_tls_context(
        QuantXCore::utils::TlsClientOptions{ca_path_, false});

    HttpsRequest req;
    req.method = http::verb::post;
    req.connect_host = "127.0.0.1";
    req.connect_port = std::to_string(server.port());
    req.tls_host = "testnet.binance.vision";
    req.host_header = "testnet.binance.vision";
    req.target = "/api/v3/order";
    // Large payload guaranteed to exceed loopback TCP send + receive buffers when peer stops reading.
    req.body.assign(16U * 1024U * 1024U, 'A');
    req.timeouts.write_timeout = 80ms;
    req.timeouts.read_timeout = 2000ms;

    const auto start = std::chrono::steady_clock::now();
    const auto result = QuantXCore::utils::execute_https_request(ssl_ctx, req);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    const auto* err = std::get_if<HttpsError>(&result);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->code, HttpsErrorCode::TimeoutError);
    EXPECT_EQ(err->phase, HttpRequestPhase::HttpWrite);
    EXPECT_LT(elapsed, 1000ms);
}

TEST_F(HttpTimeoutCancellationFixture, RestClientHttpReadTimeoutOnSilentAndPartialServer) {
    ControllableTlsServer server(
        spot_leaf_,
        {{ConnectionScript::StallAfterReadNeverRespond, ""},
         {ConnectionScript::StallMidHttpResponse, ""}});
    HttpTimeoutConfig cfg;
    cfg.read_timeout = 50ms;

    auto client = make_rest_client(server.port(), cfg);

    const auto silent_res = client->fetch_order_book_snapshot("BTCUSDT", 10);
    ASSERT_TRUE(silent_res.has_error());
    EXPECT_EQ(silent_res.error().code, RestErrorCode::TimeoutError);
    EXPECT_NE(silent_res.error().message.find("HTTP response read"), std::string::npos);

    const auto partial_res = client->fetch_order_book_snapshot("BTCUSDT", 10);
    ASSERT_TRUE(partial_res.has_error());
    EXPECT_EQ(partial_res.error().code, RestErrorCode::TimeoutError);
    EXPECT_NE(partial_res.error().message.find("HTTP response read"), std::string::npos);
}

TEST_F(HttpTimeoutCancellationFixture, OmsClientHttpReadTimeoutOnBalanceAndOrder) {
    ControllableTlsServer server(
        spot_leaf_,
        {{ConnectionScript::StallAfterReadNeverRespond, ""},
         {ConnectionScript::StallAfterReadNeverRespond, ""}});
    HttpTimeoutConfig cfg;
    cfg.read_timeout = 50ms;

    auto client = make_oms_client(server.port(), cfg);

    const auto balance = client->get_account_balance("USDT");
    ASSERT_TRUE(balance.has_error());
    EXPECT_EQ(balance.error().code, OmsErrorCode::TimeoutError);

    const auto cancel_res = client->cancel_order("BTCUSDT", 12345);
    EXPECT_FALSE(cancel_res.success);
    ASSERT_TRUE(cancel_res.error.has_value());
    EXPECT_EQ(cancel_res.error->code, OmsErrorCode::TimeoutError);
}

TEST_F(HttpTimeoutCancellationFixture, StalledTlsShutdownIsBoundedAndStillReturnsValidResponse) {
    ControllableTlsServer rest_server(
        spot_leaf_, {{ConnectionScript::RespondWithoutTlsShutdown, kValidDepthSnapshotJson}});
    ControllableTlsServer oms_server(
        spot_leaf_, {{ConnectionScript::RespondWithoutTlsShutdown, kValidBalanceJson}});

    HttpTimeoutConfig cfg;
    cfg.shutdown_timeout = 40ms;

    auto rest_client = make_rest_client(rest_server.port(), cfg);
    const auto rest_start = std::chrono::steady_clock::now();
    const auto rest_res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
    const auto rest_elapsed = std::chrono::steady_clock::now() - rest_start;

    ASSERT_TRUE(rest_res.ok());
    EXPECT_EQ(rest_res.value().last_update_id, 1027024U);
    EXPECT_LT(rest_elapsed, 500ms);

    auto oms_client = make_oms_client(oms_server.port(), cfg);
    const auto oms_start = std::chrono::steady_clock::now();
    const auto oms_res = oms_client->get_account_balance("USDT");
    const auto oms_elapsed = std::chrono::steady_clock::now() - oms_start;

    ASSERT_TRUE(oms_res.ok());
    EXPECT_DOUBLE_EQ(oms_res.value(), 1234.56);
    EXPECT_LT(oms_elapsed, 500ms);
}

TEST_F(HttpTimeoutCancellationFixture, RestClientRecoversCleanlyAfterTimeoutOnSpotAndFutures) {
    // Spot Testnet recovery
    {
        ControllableTlsServer server(
            spot_leaf_,
            {{ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
        HttpTimeoutConfig cfg;
        cfg.read_timeout = 50ms;

        auto client = make_rest_client(
            server.port(), cfg, TradingConfig{MarketType::Spot, Environment::SpotTestnet});

        const auto first = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(first.has_error());
        EXPECT_EQ(first.error().code, RestErrorCode::TimeoutError);

        const auto second = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(second.ok());
        EXPECT_EQ(second.value().last_update_id, 1027024U);
        EXPECT_EQ(client->depth_snapshot_path(), "/api/v3/depth");
    }

    // Futures Testnet recovery
    {
        ControllableTlsServer server(
            futures_leaf_,
            {{ConnectionScript::StallBeforeTlsHandshake, ""},
             {ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
        HttpTimeoutConfig cfg;
        cfg.tls_handshake_timeout = 50ms;

        auto client = make_rest_client(
            server.port(), cfg, TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet});

        const auto first = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(first.has_error());
        EXPECT_EQ(first.error().code, RestErrorCode::TimeoutError);

        const auto second = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(second.ok());
        EXPECT_EQ(second.value().last_update_id, 1027024U);
        EXPECT_EQ(client->depth_snapshot_path(), "/fapi/v1/depth");
    }
}

TEST_F(HttpTimeoutCancellationFixture, OmsClientRecoversCleanlyAfterTimeout) {
    ControllableTlsServer server(
        spot_leaf_,
        {{ConnectionScript::StallBeforeTlsHandshake, ""},
         {ConnectionScript::RespondOk, kValidBalanceJson},
         {ConnectionScript::RespondOk, kValidOrderJson}});
    HttpTimeoutConfig cfg;
    cfg.tls_handshake_timeout = 50ms;

    auto client = make_oms_client(server.port(), cfg);

    const auto first = client->get_account_balance("USDT");
    ASSERT_TRUE(first.has_error());
    EXPECT_EQ(first.error().code, OmsErrorCode::TimeoutError);

    const auto second = client->get_account_balance("USDT");
    ASSERT_TRUE(second.ok());
    EXPECT_DOUBLE_EQ(second.value(), 1234.56);

    const auto third = client->query_order("BTCUSDT", 987654);
    EXPECT_TRUE(third.success);
    EXPECT_FALSE(third.error.has_value());
    EXPECT_EQ(third.order_id, 987654);
}

TEST_F(HttpTimeoutCancellationFixture, PreCancelledStopTokenReturnsCancelledWithoutConnecting) {
    ControllableTlsServer server(spot_leaf_, {});
    std::stop_source stop_source;
    stop_source.request_stop();

    auto rest_client = make_rest_client(server.port());
    const auto rest_res =
        rest_client->fetch_order_book_snapshot("BTCUSDT", 10, stop_source.get_token());
    ASSERT_TRUE(rest_res.has_error());
    EXPECT_EQ(rest_res.error().code, RestErrorCode::CancelledError);

    auto oms_client = make_oms_client(server.port());
    const auto oms_res = oms_client->get_account_balance("USDT", stop_source.get_token());
    ASSERT_TRUE(oms_res.has_error());
    EXPECT_EQ(oms_res.error().code, OmsErrorCode::CancelledError);

    const auto order_res = oms_client->query_order("BTCUSDT", 1, stop_source.get_token());
    EXPECT_FALSE(order_res.success);
    ASSERT_TRUE(order_res.error.has_value());
    EXPECT_EQ(order_res.error->code, OmsErrorCode::CancelledError);

    EXPECT_EQ(server.accepted_connections(), 0);
}

TEST_F(HttpTimeoutCancellationFixture, StopTokenCancelsStalledRestReadBeforeTimeout) {
    ControllableTlsServer server(
        spot_leaf_, {{ConnectionScript::StallAfterReadNeverRespond, ""}});
    HttpTimeoutConfig cfg;
    cfg.read_timeout = 5000ms;

    auto client = make_rest_client(server.port(), cfg);
    std::stop_source stop_source;

    std::thread canceller([&] {
        ASSERT_TRUE(server.wait_for_requests_read(1, 2000ms));
        stop_source.request_stop();
    });

    const auto start = std::chrono::steady_clock::now();
    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 10, stop_source.get_token());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    canceller.join();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, RestErrorCode::CancelledError);
    EXPECT_LT(elapsed, 1500ms);
}

TEST_F(HttpTimeoutCancellationFixture, StopTokenCancelsStalledOmsHandshakeAndReadBeforeTimeout) {
    ControllableTlsServer server(
        spot_leaf_,
        {{ConnectionScript::StallBeforeTlsHandshake, ""},
         {ConnectionScript::StallAfterReadNeverRespond, ""}});
    HttpTimeoutConfig cfg;
    cfg.tls_handshake_timeout = 5000ms;
    cfg.read_timeout = 5000ms;

    auto client = make_oms_client(server.port(), cfg);

    // Cancel during stalled TLS handshake
    {
        std::stop_source stop_source;
        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_accepted(1, 2000ms));
            std::this_thread::sleep_for(20ms);
            stop_source.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->get_account_balance("USDT", stop_source.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::CancelledError);
        EXPECT_LT(elapsed, 1500ms);
    }

    // Cancel during stalled HTTP read on place_order
    {
        std::stop_source stop_source;
        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests_read(1, 2000ms));
            stop_source.request_stop();
        });

        OrderRequest req;
        req.symbol = "BTCUSDT";
        req.side = OrderSide::BUY;
        req.type = OrderType::MARKET;
        req.quantity = 0.01;

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->place_order(req, stop_source.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        EXPECT_FALSE(res.success);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::CancelledError);
        EXPECT_LT(elapsed, 1500ms);
    }
}

TEST_F(HttpTimeoutCancellationFixture, StopTokenCancelsStalledDnsResolutionPromptly) {
    ControllableTlsServer server(spot_leaf_, {});
    HttpTimeoutConfig cfg;
    cfg.dns_timeout = 5000ms;

    auto client = make_rest_client(
        server.port(), cfg, TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        /*dns_delay=*/5000ms);

    std::stop_source stop_source;
    std::thread canceller([&] {
        std::this_thread::sleep_for(30ms);
        stop_source.request_stop();
    });

    const auto start = std::chrono::steady_clock::now();
    const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10, stop_source.get_token());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    canceller.join();

    ASSERT_TRUE(res.has_error());
    EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
    EXPECT_LT(elapsed, 1500ms);
}

TEST_F(HttpTimeoutCancellationFixture, ClientCancelAllCancelsInFlightAndAllowsSubsequentRequests) {
    // BinanceRestClient::cancel_all()
    {
        ControllableTlsServer server(
            spot_leaf_,
            {{ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
        HttpTimeoutConfig cfg;
        cfg.read_timeout = 5000ms;

        auto client = make_rest_client(server.port(), cfg);
        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests_read(1, 2000ms));
            client->cancel_all();
        });

        const auto first = client->fetch_order_book_snapshot("BTCUSDT", 10);
        canceller.join();
        ASSERT_TRUE(first.has_error());
        EXPECT_EQ(first.error().code, RestErrorCode::CancelledError);

        const auto second = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(second.ok());
        EXPECT_EQ(second.value().last_update_id, 1027024U);
    }

    // BinanceOmsClient::cancel_all()
    {
        ControllableTlsServer server(
            spot_leaf_,
            {{ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::RespondOk, kValidBalanceJson}});
        HttpTimeoutConfig cfg;
        cfg.read_timeout = 5000ms;

        auto client = make_oms_client(server.port(), cfg);
        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests_read(1, 2000ms));
            client->cancel_all();
        });

        const auto first = client->get_account_balance("USDT");
        canceller.join();
        ASSERT_TRUE(first.has_error());
        EXPECT_EQ(first.error().code, OmsErrorCode::CancelledError);

        const auto second = client->get_account_balance("USDT");
        ASSERT_TRUE(second.ok());
        EXPECT_DOUBLE_EQ(second.value(), 1234.56);
    }
}

TEST_F(HttpTimeoutCancellationFixture, RestClientConcurrentRequestsAreSafeUnderMixedOutcomes) {
    ControllableTlsServer ok_server(
        spot_leaf_, {}, ScriptedConnection{ConnectionScript::RespondOk, kValidDepthSnapshotJson});
    ControllableTlsServer stall_server(
        spot_leaf_, {}, ScriptedConnection{ConnectionScript::StallAfterReadNeverRespond, ""});

    HttpTimeoutConfig ok_cfg;
    ok_cfg.read_timeout = 2000ms;
    auto ok_client = make_rest_client(ok_server.port(), ok_cfg);

    HttpTimeoutConfig short_cfg;
    short_cfg.read_timeout = 60ms;
    auto timeout_client = make_rest_client(stall_server.port(), short_cfg);

    HttpTimeoutConfig long_cfg;
    long_cfg.read_timeout = 5000ms;
    auto cancel_client = make_rest_client(stall_server.port(), long_cfg);

    std::atomic<int> ok_count{0};
    std::atomic<int> timeout_count{0};
    std::atomic<int> cancel_count{0};
    std::stop_source shared_stop;

    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            const auto res = ok_client->fetch_order_book_snapshot("BTCUSDT", 10);
            if (res.ok() && res.value().last_update_id == 1027024U) {
                ok_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            const auto res = timeout_client->fetch_order_book_snapshot("BTCUSDT", 10);
            if (res.has_error() && res.error().code == RestErrorCode::TimeoutError) {
                timeout_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            const auto res =
                cancel_client->fetch_order_book_snapshot("BTCUSDT", 10, shared_stop.get_token());
            if (res.has_error() && res.error().code == RestErrorCode::CancelledError) {
                cancel_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    std::thread stop_trigger([&] {
        std::this_thread::sleep_for(40ms);
        shared_stop.request_stop();
    });

    for (auto& t : threads) {
        t.join();
    }
    stop_trigger.join();

    EXPECT_EQ(ok_count.load(), 4);
    EXPECT_EQ(timeout_count.load(), 4);
    EXPECT_EQ(cancel_count.load(), 4);
}

TEST_F(HttpTimeoutCancellationFixture, OmsClientConcurrentBalanceAndOrderRequestsAreSafe) {
    ControllableTlsServer balance_server(
        spot_leaf_, {}, ScriptedConnection{ConnectionScript::RespondOk, kValidBalanceJson});
    ControllableTlsServer order_server(
        spot_leaf_, {}, ScriptedConnection{ConnectionScript::RespondOk, kValidOrderJson});
    ControllableTlsServer stall_server(
        spot_leaf_, {}, ScriptedConnection{ConnectionScript::StallAfterReadNeverRespond, ""});

    auto balance_client = make_oms_client(balance_server.port());
    auto order_client = make_oms_client(order_server.port());

    HttpTimeoutConfig short_cfg;
    short_cfg.read_timeout = 60ms;
    auto timeout_client = make_oms_client(stall_server.port(), short_cfg);

    std::atomic<int> balance_ok{0};
    std::atomic<int> order_ok{0};
    std::atomic<int> timed_out{0};

    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            const auto res = balance_client->get_account_balance("USDT");
            if (res.ok() && res.value() == 1234.56) {
                balance_ok.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            const auto res = order_client->query_order("BTCUSDT", 987654);
            if (res.success && !res.error.has_value() && res.order_id == 987654) {
                order_ok.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            const auto res = timeout_client->get_account_balance("USDT");
            if (res.has_error() && res.error().code == OmsErrorCode::TimeoutError) {
                timed_out.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    EXPECT_EQ(balance_ok.load(), 4);
    EXPECT_EQ(order_ok.load(), 4);
    EXPECT_EQ(timed_out.load(), 4);
}

TEST_F(HttpTimeoutCancellationFixture, TimeoutVsSuccessCompletionRaceDoesNotAdvanceOrSubmitOrder) {
    // 1. DNS timeout-vs-success race: must return TimeoutError and never connect.
    {
        ControllableTlsServer server(
            spot_leaf_, {{ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
        quantxcore::data::detail::RestClientConnectionOverride opts;
        opts.connect_host = "127.0.0.1";
        opts.connect_port = std::to_string(server.port());
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.force_timeout_before_dns_completion = true;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10);

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::TimeoutError);
        EXPECT_NE(res.error().message.find("DNS resolution"), std::string::npos);
        EXPECT_EQ(server.accepted_connections(), 0);
    }

    // 2. TCP connect timeout-vs-success race: must return TimeoutError and never send HTTP request.
    {
        ControllableTlsServer server(
            spot_leaf_, {{ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
        quantxcore::data::detail::RestClientConnectionOverride opts;
        opts.connect_host = "127.0.0.1";
        opts.connect_port = std::to_string(server.port());
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.force_timeout_before_connect_completion = true;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10);

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::TimeoutError);
        EXPECT_NE(res.error().message.find("TCP connection"), std::string::npos);
        EXPECT_FALSE(server.wait_for_requests_read(1, 50ms));
    }

    // 3. OMS place_order timeout-vs-success race at connect and handshake:
    //    must NEVER submit the HTTP order request.
    for (const bool at_handshake : {false, true}) {
        ControllableTlsServer server(
            spot_leaf_, {{ConnectionScript::RespondOk, kValidOrderJson}});
        quantxcore::execution::detail::OmsClientConnectionOverride opts;
        opts.connect_host = "127.0.0.1";
        opts.connect_port = std::to_string(server.port());
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.force_timeout_before_connect_completion = !at_handshake;
        opts.force_timeout_before_handshake_completion = at_handshake;

        auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key", "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));

        OrderRequest req;
        req.symbol = "BTCUSDT";
        req.side = OrderSide::BUY;
        req.type = OrderType::MARKET;
        req.quantity = 0.01;
        const auto res = client->place_order(req);

        EXPECT_FALSE(res.success);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::TimeoutError);
        EXPECT_FALSE(server.wait_for_requests_read(1, 50ms));
    }
}

TEST_F(HttpTimeoutCancellationFixture, BlockedDnsWorkerReturnsPromptlyOnTimeoutAndCancellation) {
    std::mutex mu;
    std::condition_variable cv;
    bool release_workers = false;
    std::atomic<int> blocked_workers{0};

    auto resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/2,
        /*max_queue_size=*/8,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            blocked_workers.fetch_add(1, std::memory_order_release);
            cv.notify_all();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_workers; });
            blocked_workers.fetch_sub(1, std::memory_order_release);
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        ~ReleaseGuard() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_workers};

    // Timeout while worker is genuinely blocked inside DNS resolution.
    {
        quantxcore::data::detail::RestClientConnectionOverride opts;
        opts.connect_host = "blocked.invalid";
        opts.connect_port = "443";
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.timeouts = HttpTimeoutConfig{40ms, 500ms, 500ms, 500ms, 500ms, 500ms};
        opts.custom_dns_resolver = resolver;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10);
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::TimeoutError);
        EXPECT_LT(elapsed, 400ms);
        EXPECT_GE(blocked_workers.load(std::memory_order_acquire), 1);
    }

    // Cancellation while second worker is genuinely blocked inside DNS resolution.
    {
        quantxcore::execution::detail::OmsClientConnectionOverride opts;
        opts.connect_host = "blocked.invalid";
        opts.connect_port = "443";
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.timeouts = HttpTimeoutConfig{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};
        opts.custom_dns_resolver = resolver;

        auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key", "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));

        std::stop_source stop_source;
        std::thread canceller([&] {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 2s, [&] {
                return blocked_workers.load(std::memory_order_acquire) >= 2;
            });
            stop_source.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->get_account_balance("USDT", stop_source.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::CancelledError);
        EXPECT_LT(elapsed, 500ms);
        EXPECT_GE(blocked_workers.load(std::memory_order_acquire), 2);
    }
}

TEST_F(HttpTimeoutCancellationFixture, RealInFlightAsyncConnectTimeoutAndCancellation) {
    // Create a local listening socket with backlog=1 and never call accept().
    // Fill its accept queue with non-blocking client sockets so subsequent real
    // async_connect() calls stall in-flight in the kernel SYN_SENT state.
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listen_fd, 0);

    std::vector<int> filler_fds;
    struct FdGuard {
        int lfd;
        std::vector<int>& fds;
        ~FdGuard() {
            for (const int fd : fds) {
                if (fd >= 0) ::close(fd);
            }
            if (lfd >= 0) ::close(lfd);
        }
    } fd_guard{listen_fd, filler_fds};

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ASSERT_EQ(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(::listen(listen_fd, 1), 0);

    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len), 0);
    const std::uint16_t stalled_port = ::ntohs(addr.sin_port);

    bool queue_saturated = false;
    for (int i = 0; i < 64; ++i) {
        const int cfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        ASSERT_GE(cfd, 0);
        filler_fds.push_back(cfd);

        const int rc = ::connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc == 0) {
            continue;
        }
        if (errno == EINPROGRESS) {
            pollfd pfd{cfd, POLLOUT, 0};
            const int prc = ::poll(&pfd, 1, 30);
            if (prc == 0) {
                queue_saturated = true;
                break;
            }
        }
    }
    ASSERT_TRUE(queue_saturated) << "Failed to saturate local loopback accept queue";

    // 1. Real in-flight async_connect() timeout on BinanceRestClient.
    {
        HttpTimeoutConfig cfg;
        cfg.connect_timeout = 60ms;
        auto client = make_rest_client(stalled_port, cfg);

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10);
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::TimeoutError);
        EXPECT_NE(res.error().message.find("TCP connection"), std::string::npos);
        EXPECT_LT(elapsed, 600ms);
    }

    // 2. Real in-flight async_connect() cancellation on BinanceOmsClient.
    {
        HttpTimeoutConfig cfg;
        cfg.connect_timeout = 5000ms;
        auto client = make_oms_client(stalled_port, cfg);

        std::stop_source stop_source;
        std::thread canceller([&] {
            std::this_thread::sleep_for(40ms);
            stop_source.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->get_account_balance("USDT", stop_source.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::CancelledError);
        EXPECT_NE(res.error().message.find("TCP connection"), std::string::npos);
        EXPECT_LT(elapsed, 1000ms);
    }
}

TEST_F(HttpTimeoutCancellationFixture, SuccessfulRequestAfterStopTokenCancellation) {
    // BinanceRestClient
    {
        ControllableTlsServer server(
            spot_leaf_,
            {{ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
        HttpTimeoutConfig cfg;
        cfg.read_timeout = 5000ms;
        auto client = make_rest_client(server.port(), cfg);

        std::stop_source stop_source;
        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests_read(1, 2000ms));
            stop_source.request_stop();
        });
        const auto first =
            client->fetch_order_book_snapshot("BTCUSDT", 10, stop_source.get_token());
        canceller.join();
        ASSERT_TRUE(first.has_error());
        EXPECT_EQ(first.error().code, RestErrorCode::CancelledError);

        const auto second = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(second.ok());
        EXPECT_EQ(second.value().last_update_id, 1027024U);
    }

    // BinanceOmsClient
    {
        ControllableTlsServer server(
            spot_leaf_,
            {{ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::RespondOk, kValidBalanceJson}});
        HttpTimeoutConfig cfg;
        cfg.read_timeout = 5000ms;
        auto client = make_oms_client(server.port(), cfg);

        std::stop_source stop_source;
        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests_read(1, 2000ms));
            stop_source.request_stop();
        });
        const auto first = client->get_account_balance("USDT", stop_source.get_token());
        canceller.join();
        ASSERT_TRUE(first.has_error());
        EXPECT_EQ(first.error().code, OmsErrorCode::CancelledError);

        const auto second = client->get_account_balance("USDT");
        ASSERT_TRUE(second.ok());
        EXPECT_DOUBLE_EQ(second.value(), 1234.56);
    }
}

TEST_F(HttpTimeoutCancellationFixture, MultipleConcurrentRequestsCancelledViaCancelAllThenRecover) {
    // BinanceRestClient: 4 concurrent stalled requests cancelled together, then 5th succeeds.
    {
        ControllableTlsServer server(
            spot_leaf_,
            {{ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
        HttpTimeoutConfig cfg;
        cfg.read_timeout = 5000ms;
        auto client = make_rest_client(server.port(), cfg);

        std::atomic<int> cancelled_count{0};
        std::vector<std::thread> workers;
        for (int i = 0; i < 4; ++i) {
            workers.emplace_back([&] {
                const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10);
                if (res.has_error() && res.error().code == RestErrorCode::CancelledError) {
                    cancelled_count.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }

        ASSERT_TRUE(server.wait_for_requests_read(4, 2000ms));
        client->cancel_all();
        for (auto& w : workers) {
            w.join();
        }
        EXPECT_EQ(cancelled_count.load(), 4);

        const auto recovery = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(recovery.ok());
        EXPECT_EQ(recovery.value().last_update_id, 1027024U);
    }

    // BinanceOmsClient: 4 concurrent stalled requests cancelled together, then 5th succeeds.
    {
        ControllableTlsServer server(
            spot_leaf_,
            {{ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::StallAfterReadNeverRespond, ""},
             {ConnectionScript::RespondOk, kValidBalanceJson}});
        HttpTimeoutConfig cfg;
        cfg.read_timeout = 5000ms;
        auto client = make_oms_client(server.port(), cfg);

        std::atomic<int> cancelled_count{0};
        std::vector<std::thread> workers;
        for (int i = 0; i < 4; ++i) {
            workers.emplace_back([&] {
                const auto res = client->get_account_balance("USDT");
                if (res.has_error() && res.error().code == OmsErrorCode::CancelledError) {
                    cancelled_count.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }

        ASSERT_TRUE(server.wait_for_requests_read(4, 2000ms));
        client->cancel_all();
        for (auto& w : workers) {
            w.join();
        }
        EXPECT_EQ(cancelled_count.load(), 4);

        const auto recovery = client->get_account_balance("USDT");
        ASSERT_TRUE(recovery.ok());
        EXPECT_DOUBLE_EQ(recovery.value(), 1234.56);
    }
}

TEST_F(HttpTimeoutCancellationFixture, InvalidTimeoutsRejectedByConstructorsAndDirectTransport) {
    HttpTimeoutConfig bad_cfg;
    bad_cfg.connect_timeout = 0ms;

    EXPECT_THROW((void)BinanceRestClient(TradingConfig{}, bad_cfg), std::invalid_argument);
    EXPECT_THROW(
        (void)BinanceRestClient("testnet.binance.vision", "443", "/api/v3/depth", bad_cfg),
        std::invalid_argument);
    EXPECT_THROW((void)BinanceOmsClient("k", "s", TradingConfig{}, bad_cfg), std::invalid_argument);
    EXPECT_THROW(
        (void)BinanceOmsClient("k", "s", "testnet.binance.vision", "443", bad_cfg),
        std::invalid_argument);

    ControllableTlsServer server(spot_leaf_, {});
    auto ssl_ctx = QuantXCore::utils::make_client_tls_context(
        QuantXCore::utils::TlsClientOptions{ca_path_, false});

    HttpsRequest req;
    req.connect_host = "127.0.0.1";
    req.connect_port = std::to_string(server.port());
    req.tls_host = "testnet.binance.vision";
    req.host_header = "testnet.binance.vision";
    req.target = "/api/v3/depth?symbol=BTCUSDT&limit=5";
    req.timeouts = bad_cfg;

    const auto res = QuantXCore::utils::execute_https_request(ssl_ctx, req);
    const auto* err = std::get_if<HttpsError>(&res);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->code, HttpsErrorCode::NetworkError);
    EXPECT_EQ(err->phase, HttpRequestPhase::Init);
    EXPECT_EQ(server.accepted_connections(), 0);
}

TEST_F(HttpTimeoutCancellationFixture, ConcurrentSetTimeoutsAndReadsDuringActiveRequests) {
    ControllableTlsServer rest_server(
        spot_leaf_, {}, ScriptedConnection{ConnectionScript::RespondOk, kValidDepthSnapshotJson});
    ControllableTlsServer oms_server(
        spot_leaf_, {}, ScriptedConnection{ConnectionScript::RespondOk, kValidBalanceJson});

    auto rest_client = make_rest_client(rest_server.port());
    auto oms_client = make_oms_client(oms_server.port());

    std::atomic<bool> done{false};
    std::atomic<int> rest_ok{0};
    std::atomic<int> oms_ok{0};

    std::thread config_mutator([&] {
        for (int i = 0; i < 40 && !done.load(std::memory_order_acquire); ++i) {
            HttpTimeoutConfig cfg;
            cfg.read_timeout = (i % 2 == 0) ? 2000ms : 3000ms;
            rest_client->set_timeouts(cfg);
            oms_client->set_timeouts(cfg);
            EXPECT_TRUE(is_valid_http_timeout_config(rest_client->timeouts()));
            EXPECT_TRUE(is_valid_http_timeout_config(oms_client->timeouts()));

            HttpTimeoutConfig invalid = cfg;
            invalid.write_timeout = 0ms;
            EXPECT_THROW(rest_client->set_timeouts(invalid), std::invalid_argument);
            EXPECT_THROW(oms_client->set_timeouts(invalid), std::invalid_argument);
        }
    });

    std::vector<std::thread> requesters;
    for (int i = 0; i < 3; ++i) {
        requesters.emplace_back([&] {
            for (int j = 0; j < 4; ++j) {
                const auto r = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
                if (r.ok()) rest_ok.fetch_add(1, std::memory_order_relaxed);
                const auto b = oms_client->get_account_balance("USDT");
                if (b.ok()) oms_ok.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (auto& t : requesters) {
        t.join();
    }
    done.store(true, std::memory_order_release);
    config_mutator.join();

    EXPECT_EQ(rest_ok.load(), 12);
    EXPECT_EQ(oms_ok.load(), 12);
}

TEST_F(HttpTimeoutCancellationFixture, TlsShutdownCancellationCompletesPromptly) {
    ControllableTlsServer rest_server(
        spot_leaf_, {{ConnectionScript::RespondWithoutTlsShutdown, kValidDepthSnapshotJson}});
    ControllableTlsServer oms_server(
        spot_leaf_, {{ConnectionScript::RespondWithoutTlsShutdown, kValidBalanceJson}});

    HttpTimeoutConfig cfg;
    cfg.shutdown_timeout = 5000ms;

    // Cancel during stalled TLS shutdown on BinanceRestClient
    {
        auto client = make_rest_client(rest_server.port(), cfg);
        std::stop_source stop_source;
        std::thread canceller([&] {
            ASSERT_TRUE(rest_server.wait_for_requests_read(1, 2000ms));
            std::this_thread::sleep_for(30ms);
            stop_source.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10, stop_source.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_TRUE(res.ok());
        EXPECT_EQ(res.value().last_update_id, 1027024U);
        EXPECT_LT(elapsed, 1500ms);
    }

    // Cancel during stalled TLS shutdown on BinanceOmsClient
    {
        auto client = make_oms_client(oms_server.port(), cfg);
        std::stop_source stop_source;
        std::thread canceller([&] {
            ASSERT_TRUE(oms_server.wait_for_requests_read(1, 2000ms));
            std::this_thread::sleep_for(30ms);
            stop_source.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->get_account_balance("USDT", stop_source.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_TRUE(res.ok());
        EXPECT_DOUBLE_EQ(res.value(), 1234.56);
        EXPECT_LT(elapsed, 1500ms);
    }
}

TEST_F(HttpTimeoutCancellationFixture, OmsPlaceCancelAndQueryOrderCancellationBehavior) {
    ControllableTlsServer server(
        spot_leaf_,
        {{ConnectionScript::StallAfterReadNeverRespond, ""},
         {ConnectionScript::StallAfterReadNeverRespond, ""},
         {ConnectionScript::StallAfterReadNeverRespond, ""}});
    HttpTimeoutConfig cfg;
    cfg.read_timeout = 5000ms;
    auto client = make_oms_client(server.port(), cfg);

    OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = OrderSide::BUY;
    req.type = OrderType::MARKET;
    req.quantity = 0.01;

    // Pre-cancelled stop_token for all three order methods
    {
        std::stop_source pre_stopped;
        pre_stopped.request_stop();

        const auto p = client->place_order(req, pre_stopped.get_token());
        EXPECT_FALSE(p.success);
        ASSERT_TRUE(p.error.has_value());
        EXPECT_EQ(p.error->code, OmsErrorCode::CancelledError);

        const auto c = client->cancel_order("BTCUSDT", 101, pre_stopped.get_token());
        EXPECT_FALSE(c.success);
        ASSERT_TRUE(c.error.has_value());
        EXPECT_EQ(c.error->code, OmsErrorCode::CancelledError);

        const auto q = client->query_order("BTCUSDT", 101, pre_stopped.get_token());
        EXPECT_FALSE(q.success);
        ASSERT_TRUE(q.error.has_value());
        EXPECT_EQ(q.error->code, OmsErrorCode::CancelledError);

        EXPECT_EQ(server.accepted_connections(), 0);
    }

    // Mid-flight cancellation for place_order, cancel_order, and query_order
    {
        std::stop_source stop_place;
        std::thread t1([&] {
            ASSERT_TRUE(server.wait_for_requests_read(1, 2000ms));
            stop_place.request_stop();
        });
        const auto p = client->place_order(req, stop_place.get_token());
        t1.join();
        EXPECT_FALSE(p.success);
        ASSERT_TRUE(p.error.has_value());
        EXPECT_EQ(p.error->code, OmsErrorCode::CancelledError);
    }

    {
        std::stop_source stop_cancel;
        std::thread t2([&] {
            ASSERT_TRUE(server.wait_for_requests_read(2, 2000ms));
            stop_cancel.request_stop();
        });
        const auto c = client->cancel_order("BTCUSDT", 202, stop_cancel.get_token());
        t2.join();
        EXPECT_FALSE(c.success);
        ASSERT_TRUE(c.error.has_value());
        EXPECT_EQ(c.error->code, OmsErrorCode::CancelledError);
    }

    {
        std::stop_source stop_query;
        std::thread t3([&] {
            ASSERT_TRUE(server.wait_for_requests_read(3, 2000ms));
            stop_query.request_stop();
        });
        const auto q = client->query_order("BTCUSDT", 303, stop_query.get_token());
        t3.join();
        EXPECT_FALSE(q.success);
        ASSERT_TRUE(q.error.has_value());
        EXPECT_EQ(q.error->code, OmsErrorCode::CancelledError);
    }
}

TEST_F(HttpTimeoutCancellationFixture, DnsQueueSaturationFailsFastWithNetworkError) {
    std::mutex mu;
    std::condition_variable cv;
    bool release_worker = false;
    std::atomic<bool> worker_blocked{false};

    auto resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/1,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_blocked.store(true, std::memory_order_release);
            cv.notify_all();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_worker; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        ~ReleaseGuard() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_worker};

    // 1. Occupy the single worker thread.
    asio::io_context dummy_ioc;
    auto in_flight_job = resolver->submit(
        dummy_ioc, "in-flight.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(in_flight_job, nullptr);
    {
        std::unique_lock<std::mutex> lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, 2s, [&] {
            return worker_blocked.load(std::memory_order_acquire);
        }));
    }

    // 2. Fill the single pending queue slot deterministically.
    auto queued_job = resolver->submit(
        dummy_ioc, "queued.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(queued_job, nullptr);

    // 3. Subsequent REST and OMS requests must fail fast (try_again -> NetworkError)
    //    without waiting for the 5000ms dns_timeout.
    {
        quantxcore::data::detail::RestClientConnectionOverride opts;
        opts.connect_host = "overflow.invalid";
        opts.connect_port = "443";
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.timeouts = HttpTimeoutConfig{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};
        opts.custom_dns_resolver = resolver;

        auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));

        const auto start = std::chrono::steady_clock::now();
        const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::NetworkError);
        EXPECT_LT(elapsed, 500ms);
    }

    {
        quantxcore::execution::detail::OmsClientConnectionOverride opts;
        opts.connect_host = "overflow.invalid";
        opts.connect_port = "443";
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.timeouts = HttpTimeoutConfig{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};
        opts.custom_dns_resolver = resolver;

        auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key", "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));

        const auto start = std::chrono::steady_clock::now();
        const auto res = oms_client->get_account_balance("USDT");
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::NetworkError);
        EXPECT_LT(elapsed, 500ms);
    }

    in_flight_job->abandon();
    queued_job->abandon();
}

TEST_F(HttpTimeoutCancellationFixture,
       DnsResolverShutdownAbortsQueuedJobsImmediatelyWithoutWaitingForTimeout) {
    std::mutex mu;
    std::condition_variable cv;
    bool release_worker = false;
    std::atomic<bool> worker_blocked{false};

    auto resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_blocked.store(true, std::memory_order_release);
            cv.notify_all();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_worker; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        ~ReleaseGuard() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_worker};

    // Occupy the single worker thread so subsequent jobs remain queued.
    asio::io_context dummy_ioc;
    auto in_flight_job = resolver->submit(
        dummy_ioc, "in-flight.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(in_flight_job, nullptr);
    {
        std::unique_lock<std::mutex> lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, 2s, [&] {
            return worker_blocked.load(std::memory_order_acquire);
        }));
    }

    quantxcore::data::detail::RestClientConnectionOverride rest_opts;
    rest_opts.connect_host = "queued-rest.invalid";
    rest_opts.connect_port = "443";
    rest_opts.ca_bundle_path = ca_path_;
    rest_opts.use_system_ca = false;
    rest_opts.timeouts = HttpTimeoutConfig{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};
    rest_opts.custom_dns_resolver = resolver;
    auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
        TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(rest_opts));

    quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
    oms_opts.connect_host = "queued-oms.invalid";
    oms_opts.connect_port = "443";
    oms_opts.ca_bundle_path = ca_path_;
    oms_opts.use_system_ca = false;
    oms_opts.timeouts = HttpTimeoutConfig{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};
    oms_opts.custom_dns_resolver = resolver;
    auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test_api_key", "test_api_secret",
        TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(oms_opts));

    std::optional<RestErrorCode> rest_code;
    std::optional<OmsErrorCode> oms_code;
    std::chrono::steady_clock::duration rest_elapsed{};
    std::chrono::steady_clock::duration oms_elapsed{};

    std::thread rest_thread([&] {
        const auto start = std::chrono::steady_clock::now();
        const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        rest_elapsed = std::chrono::steady_clock::now() - start;
        if (res.has_error()) {
            rest_code = res.error().code;
        }
    });

    std::thread oms_thread([&] {
        const auto start = std::chrono::steady_clock::now();
        const auto res = oms_client->get_account_balance("USDT");
        oms_elapsed = std::chrono::steady_clock::now() - start;
        if (res.has_error()) {
            oms_code = res.error().code;
        }
    });

    // Give both request threads time to enqueue their DNS jobs.
    std::this_thread::sleep_for(40ms);

    // Invoke shutdown() on a separate thread because shutdown() joins the blocked worker
    // AFTER completing all queued jobs with operation_aborted.
    std::thread shutdown_thread([&] { resolver->shutdown(); });

    rest_thread.join();
    oms_thread.join();

    // Both queued requests must have completed promptly with CancelledError (operation_aborted)
    // WITHOUT waiting for their 5000ms dns_timeout and while the worker is still blocked.
    ASSERT_TRUE(rest_code.has_value());
    EXPECT_EQ(*rest_code, RestErrorCode::CancelledError);
    EXPECT_LT(rest_elapsed, 1000ms);

    ASSERT_TRUE(oms_code.has_value());
    EXPECT_EQ(*oms_code, OmsErrorCode::CancelledError);
    EXPECT_LT(oms_elapsed, 1000ms);

    in_flight_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu);
        release_worker = true;
    }
    cv.notify_all();
    shutdown_thread.join();
}

TEST(DnsResolverServiceLifecycleTest, NoexceptContractsArePreserved) {
    static_assert(
        noexcept(std::declval<QuantXCore::utils::DnsResolveJob&>().abandon()),
        "DnsResolveJob::abandon() must remain noexcept");
    static_assert(
        noexcept(std::declval<QuantXCore::utils::DnsResolveJob&>().complete(
            boost::system::error_code{}, std::vector<tcp::endpoint>{})),
        "DnsResolveJob::complete() must remain noexcept");
    static_assert(
        noexcept(std::declval<DnsResolverService&>().shutdown()),
        "DnsResolverService::shutdown() must remain noexcept");
}

TEST(DnsResolverServiceLifecycleTest,
     ConcurrentExternalShutdownCallersWaitUntilWorkersAreJoined) {
    std::mutex mu;
    std::condition_variable cv;
    bool release_worker = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();
    std::atomic<bool> worker_exiting{false};
    std::promise<void> ext2_started;
    auto ext2_started_future = ext2_started.get_future();
    std::promise<bool> ext2_observed_worker_exited;
    auto ext2_done_future = ext2_observed_worker_exited.get_future();

    asio::io_context in_flight_ioc;
    asio::io_context queued_ioc;
    std::atomic<bool> queued_aborted{false};

    auto resolver = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_worker; });
            worker_exiting.store(true, std::memory_order_release);
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    std::optional<std::jthread> ext1;
    std::optional<std::jthread> ext2;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> in_flight_job;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> queued_job;

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job1;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job2;
        ~ReleaseGuard() {
            if (job1) {
                job1->abandon();
            }
            if (job2) {
                job2->abandon();
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_worker, in_flight_job, queued_job};

    in_flight_job = resolver->submit(
        in_flight_ioc, "in-flight.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(in_flight_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

    // Enqueue a second job so we can deterministically observe that ext1 has acquired
    // `join_mu_`, extracted `workers_`, and aborted queued jobs before starting ext2.
    queued_job = resolver->submit(
        queued_ioc, "queued.invalid", "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
            queued_aborted.store(ec == boost::asio::error::operation_aborted,
                                 std::memory_order_release);
        });
    ASSERT_NE(queued_job, nullptr);

    ext1.emplace([&] { resolver->shutdown(); });

    // Running `queued_ioc` blocks until ext1 posts `operation_aborted` for `queued_job`.
    queued_ioc.run();
    EXPECT_TRUE(queued_aborted.load(std::memory_order_acquire));

    ext2.emplace([&] {
        ext2_started.set_value();
        resolver->shutdown();
        ext2_observed_worker_exited.set_value(worker_exiting.load(std::memory_order_acquire));
    });

    ASSERT_EQ(ext2_started_future.wait_for(2s), std::future_status::ready);
    // While the worker is still blocked, ext2 must remain blocked on `join_mu_`.
    EXPECT_EQ(ext2_done_future.wait_for(60ms), std::future_status::timeout);
    EXPECT_FALSE(worker_exiting.load(std::memory_order_acquire));

    in_flight_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu);
        release_worker = true;
    }
    cv.notify_all();

    ASSERT_EQ(ext2_done_future.wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(ext2_done_future.get());
    ext1->join();
    ext2->join();
}

TEST(DnsResolverServiceLifecycleTest, RepeatedSequentialShutdownWithZeroAndActiveWorkers) {
    // 1. Zero workers ever started.
    {
        DnsResolverService resolver(/*worker_count=*/2, /*max_queue_size=*/4);
        resolver.shutdown();
        resolver.shutdown();
        resolver.shutdown();

        asio::io_context ioc;
        boost::system::error_code observed_ec;
        auto job = resolver.submit(
            ioc, "after-shutdown.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) { observed_ec = ec; });
        EXPECT_EQ(job, nullptr);
        ioc.run();
        EXPECT_EQ(observed_ec, boost::asio::error::operation_aborted);
    }

    // 2. Active workers started and exercised before repeated shutdowns.
    {
        std::atomic<int> resolve_calls{0};
        DnsResolverService resolver(
            /*worker_count=*/2,
            /*max_queue_size=*/4,
            [&](const std::string&, const std::string&, std::vector<tcp::endpoint>& out) {
                resolve_calls.fetch_add(1, std::memory_order_relaxed);
                out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), 443);
                return boost::system::error_code{};
            });

        asio::io_context ioc;
        bool completed = false;
        auto job = resolver.submit(
            ioc, "active.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint> eps) {
                EXPECT_FALSE(ec);
                EXPECT_EQ(eps.size(), 1U);
                completed = true;
            });
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(completed);
        EXPECT_EQ(resolve_calls.load(std::memory_order_relaxed), 1);

        resolver.shutdown();
        resolver.shutdown();
        resolver.shutdown();

        asio::io_context post_ioc;
        boost::system::error_code observed_ec;
        auto rejected = resolver.submit(
            post_ioc, "after-shutdown.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) { observed_ec = ec; });
        EXPECT_EQ(rejected, nullptr);
        post_ioc.run();
        EXPECT_EQ(observed_ec, boost::asio::error::operation_aborted);
    }
}

TEST(DnsResolverServiceLifecycleTest, WorkerInitiatedShutdownFollowedByExternalShutdown) {
    std::mutex mu;
    std::condition_variable cv;
    bool allow_worker_shutdown = false;
    bool release_worker = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();
    std::promise<void> worker_shutdown_returned;
    auto worker_shutdown_returned_future = worker_shutdown_returned.get_future();
    std::atomic<bool> worker_exiting{false};
    std::promise<bool> ext_observed_worker_exited;
    auto ext_done_future = ext_observed_worker_exited.get_future();

    asio::io_context in_flight_ioc;
    asio::io_context queued_ioc;
    boost::system::error_code queued_ec;

    std::unique_ptr<DnsResolverService> resolver;
    resolver = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return allow_worker_shutdown; });
            }
            // Worker-initiated shutdown must not self-join or acquire `join_mu_`.
            resolver->shutdown();
            worker_shutdown_returned.set_value();
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return release_worker; });
            }
            worker_exiting.store(true, std::memory_order_release);
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    std::optional<std::jthread> ext_shutdown;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> in_flight_job;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> queued_job;

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& allow_shutdown;
        bool& release;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job1;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job2;
        ~ReleaseGuard() {
            if (job1) {
                job1->abandon();
            }
            if (job2) {
                job2->abandon();
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                allow_shutdown = true;
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, allow_worker_shutdown, release_worker, in_flight_job, queued_job};

    in_flight_job = resolver->submit(
        in_flight_ioc, "in-flight.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(in_flight_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

    // Queue a second job that worker-initiated shutdown must abort.
    queued_job = resolver->submit(
        queued_ioc, "queued.invalid", "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint>) { queued_ec = ec; });
    ASSERT_NE(queued_job, nullptr);

    {
        std::lock_guard<std::mutex> lock(mu);
        allow_worker_shutdown = true;
    }
    cv.notify_all();

    ASSERT_EQ(worker_shutdown_returned_future.wait_for(2s), std::future_status::ready);
    queued_ioc.run();
    EXPECT_EQ(queued_ec, boost::asio::error::operation_aborted);

    // Subsequent external shutdown must still join the worker thread.
    ext_shutdown.emplace([&] {
        resolver->shutdown();
        ext_observed_worker_exited.set_value(worker_exiting.load(std::memory_order_acquire));
    });

    EXPECT_EQ(ext_done_future.wait_for(60ms), std::future_status::timeout);

    in_flight_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu);
        release_worker = true;
    }
    cv.notify_all();

    ASSERT_EQ(ext_done_future.wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(ext_done_future.get());
    ext_shutdown->join();
}

TEST(DnsResolverServiceLifecycleTest,
     ExternalShutdownFirstThenWorkerInitiatedShutdownDoesNotDeadlock) {
    std::mutex mu;
    std::condition_variable cv;
    bool trigger_worker_shutdown = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();
    std::promise<void> worker_shutdown_returned;
    auto worker_shutdown_returned_future = worker_shutdown_returned.get_future();

    asio::io_context in_flight_ioc;
    asio::io_context queued_ioc;
    boost::system::error_code queued_ec;

    std::unique_ptr<DnsResolverService> resolver;
    resolver = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return trigger_worker_shutdown; });
            }
            // External caller is already holding `join_mu_` and waiting in `w.join()`.
            // Worker-initiated shutdown must bypass `join_mu_` and return without deadlock.
            resolver->shutdown();
            worker_shutdown_returned.set_value();
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    std::optional<std::jthread> ext_shutdown;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> in_flight_job;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> queued_job;

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& trigger;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job1;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job2;
        ~ReleaseGuard() {
            if (job1) {
                job1->abandon();
            }
            if (job2) {
                job2->abandon();
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                trigger = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, trigger_worker_shutdown, in_flight_job, queued_job};

    in_flight_job = resolver->submit(
        in_flight_ioc, "in-flight.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(in_flight_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

    // Queued job lets us prove external shutdown has acquired `join_mu_` and entered join phase.
    queued_job = resolver->submit(
        queued_ioc, "queued.invalid", "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint>) { queued_ec = ec; });
    ASSERT_NE(queued_job, nullptr);

    ext_shutdown.emplace([&] { resolver->shutdown(); });

    queued_ioc.run();
    EXPECT_EQ(queued_ec, boost::asio::error::operation_aborted);

    in_flight_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu);
        trigger_worker_shutdown = true;
    }
    cv.notify_all();

    ASSERT_EQ(worker_shutdown_returned_future.wait_for(2s), std::future_status::ready);
    ext_shutdown->join();
}

TEST(DnsResolverServiceLifecycleTest, FirstWorkerCreationFailurePropagatesAndRecovers) {
    std::atomic<int> spawn_attempts{0};
    std::atomic<int> resolve_calls{0};

    QuantXCore::utils::detail::DnsResolverTestOptions opts;
    opts.worker_count = 2;
    opts.max_queue_size = 4;
    opts.custom_resolve_fn =
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>& out) {
            resolve_calls.fetch_add(1, std::memory_order_relaxed);
            out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), 443);
            return boost::system::error_code{};
        };
    opts.worker_spawn_fn = [&](std::function<void()> entry) -> std::thread {
        const int attempt = spawn_attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (attempt == 1) {
            throw std::system_error(
                std::make_error_code(std::errc::resource_unavailable_try_again),
                "simulated first-worker spawn failure");
        }
        return std::thread(std::move(entry));
    };

    auto resolver = QuantXCore::utils::detail::make_dns_resolver_service_for_test(std::move(opts));

    // First submit fails with std::system_error and must NOT enqueue the job.
    asio::io_context failed_ioc;
    bool failed_cb_called = false;
    EXPECT_THROW(
        (void)resolver->submit(
            failed_ioc, "first-fail.invalid", "443",
            [&](boost::system::error_code, std::vector<tcp::endpoint>) {
                failed_cb_called = true;
            }),
        std::system_error);
    failed_ioc.run();
    EXPECT_FALSE(failed_cb_called);
    EXPECT_EQ(resolve_calls.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 1);

    // Subsequent submit immediately recovers and spawns all workers.
    asio::io_context ok_ioc;
    bool ok_cb_called = false;
    auto job = resolver->submit(
        ok_ioc, "recovered.invalid", "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint> eps) {
            EXPECT_FALSE(ec);
            EXPECT_EQ(eps.size(), 1U);
            ok_cb_called = true;
        });
    ASSERT_NE(job, nullptr);
    ok_ioc.run();
    EXPECT_TRUE(ok_cb_called);
    EXPECT_EQ(resolve_calls.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 3);

    resolver->shutdown();
}

TEST(DnsResolverServiceLifecycleTest, NonSystemErrorSpawnFailurePropagatesAndPreservesWorkers) {
    std::atomic<int> spawn_attempts{0};
    std::atomic<int> resolve_calls{0};

    QuantXCore::utils::detail::DnsResolverTestOptions opts;
    opts.worker_count = 2;
    opts.max_queue_size = 4;
    opts.custom_resolve_fn =
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>& out) {
            resolve_calls.fetch_add(1, std::memory_order_relaxed);
            out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), 443);
            return boost::system::error_code{};
        };
    opts.worker_spawn_fn = [&](std::function<void()> entry) -> std::thread {
        const int attempt = spawn_attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (attempt == 2) {
            throw std::runtime_error("unexpected non-system_error during spawn");
        }
        return std::thread(std::move(entry));
    };

    auto resolver = QuantXCore::utils::detail::make_dns_resolver_service_for_test(std::move(opts));

    asio::io_context ioc;
    bool cb_called = false;
    EXPECT_THROW(
        (void)resolver->submit(
            ioc, "partial-runtime-error.invalid", "443",
            [&](boost::system::error_code, std::vector<tcp::endpoint>) { cb_called = true; }),
        std::runtime_error);
    ioc.run();
    EXPECT_FALSE(cb_called);
    EXPECT_EQ(resolve_calls.load(std::memory_order_relaxed), 0);

    // Worker 1 was preserved and must be joined cleanly without hanging or terminating.
    resolver->shutdown();
}

TEST(DnsResolverServiceLifecycleTest, PartialStartupCooldownThrottlingAndPoolRecovery) {
    std::atomic<int> spawn_attempts{0};
    std::atomic<int> live_workers{0};

    std::mutex barrier_mu;
    std::condition_variable barrier_cv;
    int concurrent_in_resolve = 0;
    int peak_concurrent_in_resolve = 0;
    bool hold_for_concurrency_check = false;
    bool release_concurrency_check = false;

    QuantXCore::utils::detail::DnsResolverTestOptions opts;
    opts.worker_count = 3;
    opts.max_queue_size = 8;
    // Generous cooldown window avoids spurious expiry under TSan/CI scheduling jitter
    // while still exercising cooldown throttling and post-cooldown recovery.
    constexpr auto kCooldown = 250ms;
    opts.worker_spawn_retry_cooldown = kCooldown;
    opts.custom_resolve_fn =
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>& out) {
            {
                std::unique_lock<std::mutex> lock(barrier_mu);
                if (hold_for_concurrency_check) {
                    ++concurrent_in_resolve;
                    peak_concurrent_in_resolve =
                        std::max(peak_concurrent_in_resolve, concurrent_in_resolve);
                    barrier_cv.notify_all();
                    barrier_cv.wait_for(lock, 5s, [&] { return release_concurrency_check; });
                    --concurrent_in_resolve;
                }
            }
            out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), 443);
            return boost::system::error_code{};
        };
    opts.worker_spawn_fn = [&](std::function<void()> entry) -> std::thread {
        const int attempt = spawn_attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (attempt == 2) {
            throw std::system_error(
                std::make_error_code(std::errc::resource_unavailable_try_again),
                "simulated second-worker spawn failure");
        }
        live_workers.fetch_add(1, std::memory_order_relaxed);
        return std::thread(std::move(entry));
    };

    asio::io_context conc_ioc;
    int completed_count = 0;

    auto resolver = QuantXCore::utils::detail::make_dns_resolver_service_for_test(std::move(opts));

    std::vector<std::shared_ptr<QuantXCore::utils::DnsResolveJob>> conc_jobs;
    struct BarrierReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        std::vector<std::shared_ptr<QuantXCore::utils::DnsResolveJob>>& jobs;
        ~BarrierReleaseGuard() {
            for (const auto& job : jobs) {
                if (job) {
                    job->abandon();
                }
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } barrier_guard{barrier_mu, barrier_cv, release_concurrency_check, conc_jobs};

    // 1. Partial startup: worker 1 succeeds, worker 2 fails -> degraded mode with 1 worker.
    std::chrono::steady_clock::time_point failure_anchor{};
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "degraded-1.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint> eps) {
                EXPECT_FALSE(ec);
                EXPECT_EQ(eps.size(), 1U);
                done = true;
            });
        failure_anchor = std::chrono::steady_clock::now();
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 2);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 1);
    }

    // 2. Immediate retry within cooldown is throttled (no new spawn attempts).
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "degraded-2.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint> eps) {
                EXPECT_FALSE(ec);
                EXPECT_EQ(eps.size(), 1U);
                done = true;
            });
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 2);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 1);
    }

    // 3. Wait past cooldown and submit: pool tops up to full 3 workers.
    std::this_thread::sleep_until(failure_anchor + kCooldown + 25ms);
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "topup.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint> eps) {
                EXPECT_FALSE(ec);
                EXPECT_EQ(eps.size(), 1U);
                done = true;
            });
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 4);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 3);
    }

    // 4. Verify all 3 recovered workers execute concurrently and no further spawns occur.
    {
        std::lock_guard<std::mutex> lock(barrier_mu);
        hold_for_concurrency_check = true;
    }
    for (int i = 0; i < 3; ++i) {
        conc_jobs.push_back(resolver->submit(
            conc_ioc, "concurrent.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                ++completed_count;
            }));
        ASSERT_NE(conc_jobs.back(), nullptr);
    }
    {
        std::unique_lock<std::mutex> lock(barrier_mu);
        ASSERT_TRUE(barrier_cv.wait_for(lock, 2s, [&] { return concurrent_in_resolve == 3; }));
        release_concurrency_check = true;
    }
    barrier_cv.notify_all();
    conc_ioc.run();

    EXPECT_EQ(completed_count, 3);
    EXPECT_EQ(peak_concurrent_in_resolve, 3);
    EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 4);

    resolver->shutdown();
}

TEST_F(HttpTimeoutCancellationFixture,
       HttpsTransportFirstWorkerFailureReturnsPromptNetworkErrorThenRecovers) {
    ControllableTlsServer server(
        spot_leaf_, {{ConnectionScript::RespondOk, kValidDepthSnapshotJson}});

    std::atomic<int> spawn_attempts{0};
    QuantXCore::utils::detail::DnsResolverTestOptions opts;
    opts.worker_count = 1;
    opts.max_queue_size = 4;
    opts.custom_resolve_fn =
        [port = server.port()](const std::string&,
                               const std::string&,
                               std::vector<tcp::endpoint>& out) {
            out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), port);
            return boost::system::error_code{};
        };
    opts.worker_spawn_fn = [&](std::function<void()> entry) -> std::thread {
        const int attempt = spawn_attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (attempt == 1) {
            throw std::system_error(
                std::make_error_code(std::errc::resource_unavailable_try_again),
                "simulated first-worker spawn failure");
        }
        return std::thread(std::move(entry));
    };

    std::shared_ptr<DnsResolverService> resolver =
        QuantXCore::utils::detail::make_dns_resolver_service_for_test(std::move(opts));

    ssl::context ssl_ctx(ssl::context::tlsv12_client);
    ssl_ctx.load_verify_file(ca_path_.string());
    ssl_ctx.set_verify_mode(ssl::verify_peer);

    HttpsRequest req;
    req.method = http::verb::get;
    req.connect_host = "testnet.binance.vision";
    req.connect_port = std::to_string(server.port());
    req.tls_host = "testnet.binance.vision";
    req.host_header = "testnet.binance.vision";
    req.target = "/api/v3/depth?symbol=BTCUSDT&limit=10";
    req.timeouts = HttpTimeoutConfig{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};
    req.test_hooks.custom_dns_resolver = resolver;

    // 1. First request fails promptly as NetworkError (not waiting for 5000ms dns_timeout).
    {
        const auto start = std::chrono::steady_clock::now();
        const auto result = QuantXCore::utils::execute_https_request(ssl_ctx, req);
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(std::holds_alternative<HttpsError>(result));
        const auto& err = std::get<HttpsError>(result);
        EXPECT_EQ(err.code, HttpsErrorCode::NetworkError);
        EXPECT_LT(elapsed, 500ms);
        EXPECT_EQ(server.accepted_connections(), 0);
    }

    // 2. Subsequent request succeeds after worker spawn recovers.
    {
        const auto result = QuantXCore::utils::execute_https_request(ssl_ctx, req);
        ASSERT_TRUE(std::holds_alternative<HttpsResponse>(result));
        const auto& resp = std::get<HttpsResponse>(result);
        EXPECT_EQ(resp.status, 200U);
        EXPECT_EQ(resp.body, kValidDepthSnapshotJson);
        EXPECT_EQ(server.accepted_connections(), 1);
    }
}

TEST(DnsResolverServiceLifecycleTest,
     PartialStartupBadAllocPropagatesPreservesWorkersAndRecovers) {
    std::atomic<int> spawn_attempts{0};
    std::atomic<int> live_workers{0};

    std::mutex barrier_mu;
    std::condition_variable barrier_cv;
    int concurrent_in_resolve = 0;
    int peak_concurrent_in_resolve = 0;
    bool hold_for_concurrency_check = false;
    bool release_concurrency_check = false;

    QuantXCore::utils::detail::DnsResolverTestOptions opts;
    opts.worker_count = 2;
    opts.max_queue_size = 4;
    opts.worker_spawn_retry_cooldown = 500ms;
    opts.custom_resolve_fn =
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>& out) {
            {
                std::unique_lock<std::mutex> lock(barrier_mu);
                if (hold_for_concurrency_check) {
                    ++concurrent_in_resolve;
                    peak_concurrent_in_resolve =
                        std::max(peak_concurrent_in_resolve, concurrent_in_resolve);
                    barrier_cv.notify_all();
                    barrier_cv.wait_for(lock, 5s, [&] { return release_concurrency_check; });
                    --concurrent_in_resolve;
                }
            }
            out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), 443);
            return boost::system::error_code{};
        };
    opts.worker_spawn_fn = [&](std::function<void()> entry) -> std::thread {
        const int attempt = spawn_attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (attempt == 2) {
            throw std::bad_alloc();
        }
        live_workers.fetch_add(1, std::memory_order_relaxed);
        return std::thread(std::move(entry));
    };

    asio::io_context conc_ioc;
    int completed_count = 0;

    auto resolver = QuantXCore::utils::detail::make_dns_resolver_service_for_test(std::move(opts));

    std::vector<std::shared_ptr<QuantXCore::utils::DnsResolveJob>> conc_jobs;
    struct BarrierReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        std::vector<std::shared_ptr<QuantXCore::utils::DnsResolveJob>>& jobs;
        ~BarrierReleaseGuard() {
            for (const auto& job : jobs) {
                if (job) {
                    job->abandon();
                }
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } barrier_guard{barrier_mu, barrier_cv, release_concurrency_check, conc_jobs};

    // 1. Worker 1 spawns, worker 2 throws std::bad_alloc -> propagates, job not enqueued.
    {
        asio::io_context failed_ioc;
        bool cb_called = false;
        EXPECT_THROW(
            (void)resolver->submit(
                failed_ioc, "bad-alloc.invalid", "443",
                [&](boost::system::error_code, std::vector<tcp::endpoint>) { cb_called = true; }),
            std::bad_alloc);
        failed_ioc.run();
        EXPECT_FALSE(cb_called);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 2);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 1);
    }

    // 2. Subsequent submit immediately recovers without waiting for system_error cooldown
    //    and tops up from 1 preserved worker to 2 workers.
    {
        asio::io_context ok_ioc;
        bool ok_done = false;
        auto job = resolver->submit(
            ok_ioc, "recovered-after-bad-alloc.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint> eps) {
                EXPECT_FALSE(ec);
                EXPECT_EQ(eps.size(), 1U);
                ok_done = true;
            });
        ASSERT_NE(job, nullptr);
        ok_ioc.run();
        EXPECT_TRUE(ok_done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 3);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 2);
    }

    // 3. Verify both workers (preserved worker 1 + recovered worker 2) execute concurrently.
    {
        std::lock_guard<std::mutex> lock(barrier_mu);
        hold_for_concurrency_check = true;
    }
    for (int i = 0; i < 2; ++i) {
        conc_jobs.push_back(resolver->submit(
            conc_ioc, "concurrent-after-bad-alloc.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                ++completed_count;
            }));
        ASSERT_NE(conc_jobs.back(), nullptr);
    }
    {
        std::unique_lock<std::mutex> lock(barrier_mu);
        ASSERT_TRUE(barrier_cv.wait_for(lock, 2s, [&] { return concurrent_in_resolve == 2; }));
        release_concurrency_check = true;
    }
    barrier_cv.notify_all();
    conc_ioc.run();

    EXPECT_EQ(completed_count, 2);
    EXPECT_EQ(peak_concurrent_in_resolve, 2);
    EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 3);

    resolver->shutdown();
}

TEST_F(HttpTimeoutCancellationFixture,
       HttpsTransportBadAllocDuringWorkerSpawnPropagatesAndRecovers) {
    ControllableTlsServer server(
        spot_leaf_, {{ConnectionScript::RespondOk, kValidDepthSnapshotJson}});

    std::atomic<int> spawn_attempts{0};
    QuantXCore::utils::detail::DnsResolverTestOptions opts;
    opts.worker_count = 2;
    opts.max_queue_size = 4;
    opts.custom_resolve_fn =
        [port = server.port()](const std::string&,
                               const std::string&,
                               std::vector<tcp::endpoint>& out) {
            out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), port);
            return boost::system::error_code{};
        };
    opts.worker_spawn_fn = [&](std::function<void()> entry) -> std::thread {
        const int attempt = spawn_attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (attempt == 2) {
            throw std::bad_alloc();
        }
        return std::thread(std::move(entry));
    };

    std::shared_ptr<DnsResolverService> resolver =
        QuantXCore::utils::detail::make_dns_resolver_service_for_test(std::move(opts));

    ssl::context ssl_ctx(ssl::context::tlsv12_client);
    ssl_ctx.load_verify_file(ca_path_.string());
    ssl_ctx.set_verify_mode(ssl::verify_peer);

    HttpsRequest req;
    req.method = http::verb::get;
    req.connect_host = "testnet.binance.vision";
    req.connect_port = std::to_string(server.port());
    req.tls_host = "testnet.binance.vision";
    req.host_header = "testnet.binance.vision";
    req.target = "/api/v3/depth?symbol=BTCUSDT&limit=10";
    req.timeouts = HttpTimeoutConfig{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};
    req.test_hooks.custom_dns_resolver = resolver;

    // 1. std::bad_alloc must propagate out of execute_https_request() promptly (not converted
    //    to HttpsError and not waiting for the 5000ms dns_timeout).
    {
        const auto start = std::chrono::steady_clock::now();
        EXPECT_THROW((void)QuantXCore::utils::execute_https_request(ssl_ctx, req), std::bad_alloc);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        EXPECT_LT(elapsed, 500ms);
        EXPECT_EQ(server.accepted_connections(), 0);
    }

    // 2. Subsequent request succeeds after worker 2 spawns cleanly.
    {
        const auto result = QuantXCore::utils::execute_https_request(ssl_ctx, req);
        ASSERT_TRUE(std::holds_alternative<HttpsResponse>(result));
        const auto& resp = std::get<HttpsResponse>(result);
        EXPECT_EQ(resp.status, 200U);
        EXPECT_EQ(resp.body, kValidDepthSnapshotJson);
        EXPECT_EQ(server.accepted_connections(), 1);
    }
}

TEST(DnsResolverServiceLifecycleTest,
     ConsecutivePartialTopUpFailuresResetCooldownAndEventuallyRecover) {
    std::atomic<int> spawn_attempts{0};
    std::atomic<int> live_workers{0};

    std::mutex barrier_mu;
    std::condition_variable barrier_cv;
    int concurrent_in_resolve = 0;
    int peak_concurrent_in_resolve = 0;
    bool hold_for_concurrency_check = false;
    bool release_concurrency_check = false;

    constexpr auto kCooldown = 200ms;

    QuantXCore::utils::detail::DnsResolverTestOptions opts;
    opts.worker_count = 3;
    opts.max_queue_size = 8;
    opts.worker_spawn_retry_cooldown = kCooldown;
    opts.custom_resolve_fn =
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>& out) {
            {
                std::unique_lock<std::mutex> lock(barrier_mu);
                if (hold_for_concurrency_check) {
                    ++concurrent_in_resolve;
                    peak_concurrent_in_resolve =
                        std::max(peak_concurrent_in_resolve, concurrent_in_resolve);
                    barrier_cv.notify_all();
                    barrier_cv.wait_for(lock, 5s, [&] { return release_concurrency_check; });
                    --concurrent_in_resolve;
                }
            }
            out.emplace_back(asio::ip::make_address_v4("127.0.0.1"), 443);
            return boost::system::error_code{};
        };
    opts.worker_spawn_fn = [&](std::function<void()> entry) -> std::thread {
        const int attempt = spawn_attempts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (attempt == 2 || attempt == 4) {
            throw std::system_error(
                std::make_error_code(std::errc::resource_unavailable_try_again),
                "simulated consecutive partial worker spawn failure");
        }
        live_workers.fetch_add(1, std::memory_order_relaxed);
        return std::thread(std::move(entry));
    };

    asio::io_context conc_ioc;
    int completed_count = 0;

    auto resolver = QuantXCore::utils::detail::make_dns_resolver_service_for_test(std::move(opts));

    std::vector<std::shared_ptr<QuantXCore::utils::DnsResolveJob>> conc_jobs;
    struct BarrierReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        std::vector<std::shared_ptr<QuantXCore::utils::DnsResolveJob>>& jobs;
        ~BarrierReleaseGuard() {
            for (const auto& job : jobs) {
                if (job) {
                    job->abandon();
                }
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } barrier_guard{barrier_mu, barrier_cv, release_concurrency_check, conc_jobs};

    // 1. Initial partial startup: worker 1 succeeds, attempt 2 fails -> 1 worker, cooldown #1.
    std::chrono::steady_clock::time_point failure_1_anchor{};
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "partial-1.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                done = true;
            });
        failure_1_anchor = std::chrono::steady_clock::now();
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 2);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 1);
    }

    // 2. Within cooldown #1: throttled.
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "throttled-1.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                done = true;
            });
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 2);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 1);
    }

    // 3. Past cooldown #1: worker 2 succeeds (attempt 3), worker 3 fails (attempt 4) ->
    //    2 live workers, cooldown #2 armed.
    std::this_thread::sleep_until(failure_1_anchor + kCooldown + 25ms);
    std::chrono::steady_clock::time_point failure_2_anchor{};
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "partial-2.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                done = true;
            });
        failure_2_anchor = std::chrono::steady_clock::now();
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 4);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 2);
    }

    // 4. Immediately within cooldown #2: throttled again (proves cooldown reset).
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "throttled-2.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                done = true;
            });
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 4);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 2);
    }

    // 5. Past cooldown #2: worker 3 succeeds (attempt 5) -> full 3-worker recovery.
    std::this_thread::sleep_until(failure_2_anchor + kCooldown + 25ms);
    {
        asio::io_context ioc;
        bool done = false;
        auto job = resolver->submit(
            ioc, "recovered-3.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                done = true;
            });
        ASSERT_NE(job, nullptr);
        ioc.run();
        EXPECT_TRUE(done);
        EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 5);
        EXPECT_EQ(live_workers.load(std::memory_order_relaxed), 3);
    }

    // 6. Verify all 3 workers run concurrently and no further spawns occur.
    {
        std::lock_guard<std::mutex> lock(barrier_mu);
        hold_for_concurrency_check = true;
    }
    for (int i = 0; i < 3; ++i) {
        conc_jobs.push_back(resolver->submit(
            conc_ioc, "concurrent-3.invalid", "443",
            [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                EXPECT_FALSE(ec);
                ++completed_count;
            }));
        ASSERT_NE(conc_jobs.back(), nullptr);
    }
    {
        std::unique_lock<std::mutex> lock(barrier_mu);
        ASSERT_TRUE(barrier_cv.wait_for(lock, 2s, [&] { return concurrent_in_resolve == 3; }));
        release_concurrency_check = true;
    }
    barrier_cv.notify_all();
    conc_ioc.run();

    EXPECT_EQ(completed_count, 3);
    EXPECT_EQ(peak_concurrent_in_resolve, 3);
    EXPECT_EQ(spawn_attempts.load(std::memory_order_relaxed), 5);

    resolver->shutdown();
}

TEST(DnsResolverServiceLifecycleTest,
     WorkerOfServiceACallingShutdownOnServiceBJoinsServiceBExternally) {
    std::mutex mu_b;
    std::condition_variable cv_b;
    bool release_b = false;
    std::promise<void> b_entered;
    auto b_entered_future = b_entered.get_future();
    std::atomic<bool> b_exiting{false};
    std::promise<bool> a_observed_b_exited;
    auto a_done_future = a_observed_b_exited.get_future();

    asio::io_context b_in_flight_ioc;
    asio::io_context b_queued_ioc;
    boost::system::error_code b_queued_ec;
    asio::io_context a_ioc;

    auto service_b = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            b_entered.set_value();
            std::unique_lock<std::mutex> lock(mu_b);
            cv_b.wait_for(lock, 10s, [&] { return release_b; });
            b_exiting.store(true, std::memory_order_release);
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    auto service_a = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            // Worker of service A calling shutdown() on distinct service B must take the
            // external shutdown path and block until service B's worker has been joined.
            service_b->shutdown();
            a_observed_b_exited.set_value(b_exiting.load(std::memory_order_acquire));
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    std::shared_ptr<QuantXCore::utils::DnsResolveJob> b_in_flight_job;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> b_queued_job;
    std::shared_ptr<QuantXCore::utils::DnsResolveJob> a_job;

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job_b;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job_b_queued;
        std::shared_ptr<QuantXCore::utils::DnsResolveJob>& job_a;
        ~ReleaseGuard() {
            if (job_b) {
                job_b->abandon();
            }
            if (job_b_queued) {
                job_b_queued->abandon();
            }
            if (job_a) {
                job_a->abandon();
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu_b, cv_b, release_b, b_in_flight_job, b_queued_job, a_job};

    b_in_flight_job = service_b->submit(
        b_in_flight_ioc, "b-in-flight.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(b_in_flight_job, nullptr);
    ASSERT_EQ(b_entered_future.wait_for(2s), std::future_status::ready);

    // Queue a second job on service B so we deterministically observe that service A's worker
    // has entered service_b->shutdown(), acquired B's join_mu_, and aborted B's queued job.
    b_queued_job = service_b->submit(
        b_queued_ioc, "b-queued.invalid", "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint>) { b_queued_ec = ec; });
    ASSERT_NE(b_queued_job, nullptr);

    a_job = service_a->submit(
        a_ioc, "trigger-b-shutdown.invalid", "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(a_job, nullptr);

    // Blocks until service A's worker posts operation_aborted for b_queued_job.
    b_queued_ioc.run();
    EXPECT_EQ(b_queued_ec, boost::asio::error::operation_aborted);

    // While service B's worker is still blocked, service A's worker must remain blocked in
    // service_b->shutdown() waiting to join B's worker.
    EXPECT_EQ(a_done_future.wait_for(60ms), std::future_status::timeout);
    EXPECT_FALSE(b_exiting.load(std::memory_order_acquire));

    b_in_flight_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu_b);
        release_b = true;
    }
    cv_b.notify_all();

    ASSERT_EQ(a_done_future.wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(a_done_future.get());

    a_ioc.run();
    service_a->shutdown();
    service_b->shutdown();
}

// ============================================================================
// MD-07.6 Task 4.2: HTTP Client In-flight Lifetime & HttpCancellationRegistry
// ============================================================================

TEST(HttpCancellationRegistryLifecycleTest, NoexceptAndNonCopyableContractsArePreserved) {
    using QuantXCore::utils::HttpCancellationRegistry;
    static_assert(noexcept(std::declval<HttpCancellationRegistry&>().cancel_all()),
                  "HttpCancellationRegistry::cancel_all() must remain noexcept");
    static_assert(noexcept(std::declval<HttpCancellationRegistry&>().shutdown_and_drain()),
                  "HttpCancellationRegistry::shutdown_and_drain() must remain noexcept");
    static_assert(std::is_nothrow_destructible_v<HttpCancellationRegistry>,
                  "~HttpCancellationRegistry() must remain noexcept");
    static_assert(!std::is_copy_constructible_v<HttpCancellationRegistry>,
                  "HttpCancellationRegistry must be non-copy-constructible");
    static_assert(!std::is_copy_assignable_v<HttpCancellationRegistry>,
                  "HttpCancellationRegistry must be non-copy-assignable");
    static_assert(!std::is_move_constructible_v<HttpCancellationRegistry>,
                  "HttpCancellationRegistry must be non-move-constructible");
    static_assert(!std::is_move_assignable_v<HttpCancellationRegistry>,
                  "HttpCancellationRegistry must be non-move-assignable");
    static_assert(noexcept(std::declval<BinanceRestClient&>().cancel_all()),
                  "BinanceRestClient::cancel_all() must remain noexcept");
    static_assert(noexcept(std::declval<BinanceOmsClient&>().cancel_all()),
                  "BinanceOmsClient::cancel_all() must remain noexcept");
}

TEST(HttpCancellationRegistryLifecycleTest,
     ShutdownAndDrainWaitsForActiveRegistrationsAndRejectsPostCloseRegistrations) {
    using QuantXCore::utils::HttpCancellationRegistry;
    using QuantXCore::utils::detail::OperationCancelState;

    HttpCancellationRegistry registry;

    auto state1 = std::make_shared<OperationCancelState>();
    auto state2 = std::make_shared<OperationCancelState>();
    auto reg1 = std::make_optional<HttpCancellationRegistry::Registration>(&registry, state1);
    auto reg2 = std::make_optional<HttpCancellationRegistry::Registration>(&registry, state2);

    std::promise<void> drain_done;
    auto drain_done_future = drain_done.get_future();

    std::thread drain_thread([&] {
        registry.shutdown_and_drain();
        drain_done.set_value();
    });

    // Both active states must be signalled promptly by shutdown_and_drain().
    EXPECT_FALSE(state1->wait_for(2000ms));
    EXPECT_TRUE(state1->is_cancelled());
    EXPECT_FALSE(state2->wait_for(2000ms));
    EXPECT_TRUE(state2->is_cancelled());

    // shutdown_and_drain() must remain blocked while registrations are still alive.
    EXPECT_EQ(drain_done_future.wait_for(50ms), std::future_status::timeout);

    // Releasing only one registration must still keep shutdown_and_drain() blocked.
    reg1.reset();
    EXPECT_EQ(drain_done_future.wait_for(50ms), std::future_status::timeout);

    // Post-close registration while draining must immediately mark state cancelled
    // and skip remove() on destruction without blocking.
    {
        auto late_state = std::make_shared<OperationCancelState>();
        HttpCancellationRegistry::Registration late_reg(&registry, late_state);
        EXPECT_TRUE(late_state->is_cancelled());
    }

    // Releasing the final active registration unblocks shutdown_and_drain().
    reg2.reset();
    ASSERT_EQ(drain_done_future.wait_for(2000ms), std::future_status::ready);
    drain_thread.join();

    // Post-close registration after shutdown_and_drain() completes must immediately cancel.
    {
        auto post_state = std::make_shared<OperationCancelState>();
        HttpCancellationRegistry::Registration post_reg(&registry, post_state);
        EXPECT_TRUE(post_state->is_cancelled());
    }

    // Idempotent second shutdown_and_drain() returns immediately.
    const auto start = std::chrono::steady_clock::now();
    registry.shutdown_and_drain();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
}

TEST(HttpCancellationRegistryLifecycleTest, CancelAllRemainsReusableForSubsequentRegistrations) {
    using QuantXCore::utils::HttpCancellationRegistry;
    using QuantXCore::utils::detail::OperationCancelState;

    HttpCancellationRegistry registry;
    {
        auto state1 = std::make_shared<OperationCancelState>();
        HttpCancellationRegistry::Registration reg1(&registry, state1);
        EXPECT_FALSE(state1->is_cancelled());
        registry.cancel_all();
        EXPECT_TRUE(state1->is_cancelled());
    }

    {
        auto state2 = std::make_shared<OperationCancelState>();
        HttpCancellationRegistry::Registration reg2(&registry, state2);
        EXPECT_FALSE(state2->is_cancelled());
    }
}

TEST(HttpCancellationRegistryLifecycleTest,
     ConcurrentShutdownCancelAllAndRegistrationStressIsRaceAndDeadlockFree) {
    using QuantXCore::utils::HttpCancellationRegistry;
    using QuantXCore::utils::detail::OperationCancelState;

    constexpr int kRounds = 12;
    constexpr int kWorkerCount = 6;

    for (int round = 0; round < kRounds; ++round) {
        HttpCancellationRegistry registry;
        std::atomic<bool> stop_workers{false};
        std::atomic<int> entered_count{0};

        std::vector<std::thread> workers;
        workers.reserve(kWorkerCount);
        for (int i = 0; i < kWorkerCount; ++i) {
            workers.emplace_back([&] {
                entered_count.fetch_add(1, std::memory_order_release);
                while (!stop_workers.load(std::memory_order_acquire)) {
                    auto state = std::make_shared<OperationCancelState>();
                    HttpCancellationRegistry::Registration reg(&registry, state);
                    if (state->is_cancelled()) {
                        break;
                    }
                    (void)state->wait_for(2ms);
                }
            });
        }

        while (entered_count.load(std::memory_order_acquire) < kWorkerCount) {
            std::this_thread::yield();
        }

        std::thread cancel_thread([&] {
            for (int c = 0; c < 4; ++c) {
                registry.cancel_all();
                std::this_thread::sleep_for(1ms);
            }
        });

        std::thread drain_thread_1([&] { registry.shutdown_and_drain(); });
        std::thread drain_thread_2([&] { registry.shutdown_and_drain(); });

        stop_workers.store(true, std::memory_order_release);
        cancel_thread.join();
        drain_thread_1.join();
        drain_thread_2.join();
        for (auto& w : workers) {
            w.join();
        }
    }
}

TEST_F(HttpTimeoutCancellationFixture,
       RestClientDestructionCancelsAndDrainsConcurrentInFlightHttpReads) {
    constexpr int kConcurrentRequests = 3;
    ControllableTlsServer server(
        spot_leaf_,
        std::vector<ScriptedConnection>(
            kConcurrentRequests, {ConnectionScript::StallAfterReadNeverRespond, ""}));

    const HttpTimeoutConfig long_timeouts{5000ms, 5000ms, 5000ms, 5000ms, 10000ms, 1000ms};
    auto client = make_rest_client(server.port(), long_timeouts);

    std::vector<std::optional<RestErrorCode>> codes(kConcurrentRequests);
    std::vector<std::thread> threads;
    threads.reserve(kConcurrentRequests);

    for (int i = 0; i < kConcurrentRequests; ++i) {
        threads.emplace_back([&, i] {
            const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10);
            if (res.has_error()) {
                codes[i] = res.error().code;
            }
        });
    }

    ASSERT_TRUE(server.wait_for_requests_read(kConcurrentRequests, 3000ms));

    // Destroying the client while all 3 requests are stalled in HTTP read must cancel
    // and drain all in-flight operations before tearing down ctx_ / dns_resolver_.
    const auto destroy_start = std::chrono::steady_clock::now();
    client.reset();
    const auto destroy_elapsed = std::chrono::steady_clock::now() - destroy_start;

    for (auto& t : threads) {
        t.join();
    }

    EXPECT_LT(destroy_elapsed, 2000ms);
    for (int i = 0; i < kConcurrentRequests; ++i) {
        ASSERT_TRUE(codes[i].has_value()) << "Request " << i << " unexpectedly succeeded";
        EXPECT_EQ(*codes[i], RestErrorCode::CancelledError);
    }
}

TEST_F(HttpTimeoutCancellationFixture,
       OmsClientDestructionCancelsAndDrainsConcurrentInFlightHttpReads) {
    constexpr int kConcurrentRequests = 3;
    ControllableTlsServer server(
        spot_leaf_,
        std::vector<ScriptedConnection>(
            kConcurrentRequests, {ConnectionScript::StallAfterReadNeverRespond, ""}));

    const HttpTimeoutConfig long_timeouts{5000ms, 5000ms, 5000ms, 5000ms, 10000ms, 1000ms};
    auto client = make_oms_client(server.port(), long_timeouts);

    std::optional<OmsErrorCode> balance_code;
    std::optional<OmsErrorCode> query_code;
    std::optional<OmsErrorCode> place_code;

    std::thread t1([&] {
        const auto res = client->get_account_balance("USDT");
        if (res.has_error()) {
            balance_code = res.error().code;
        }
    });
    std::thread t2([&] {
        const auto res = client->query_order("BTCUSDT", 42);
        if (res.error.has_value()) {
            query_code = res.error->code;
        }
    });
    std::thread t3([&] {
        OrderRequest req;
        req.symbol = "BTCUSDT";
        req.side = OrderSide::BUY;
        req.type = OrderType::MARKET;
        req.quantity = 0.01;
        const auto res = client->place_order(req);
        if (res.error.has_value()) {
            place_code = res.error->code;
        }
    });

    ASSERT_TRUE(server.wait_for_requests_read(kConcurrentRequests, 3000ms));

    const auto destroy_start = std::chrono::steady_clock::now();
    client.reset();
    const auto destroy_elapsed = std::chrono::steady_clock::now() - destroy_start;

    t1.join();
    t2.join();
    t3.join();

    EXPECT_LT(destroy_elapsed, 2000ms);
    ASSERT_TRUE(balance_code.has_value());
    EXPECT_EQ(*balance_code, OmsErrorCode::CancelledError);
    ASSERT_TRUE(query_code.has_value());
    EXPECT_EQ(*query_code, OmsErrorCode::CancelledError);
    ASSERT_TRUE(place_code.has_value());
    EXPECT_EQ(*place_code, OmsErrorCode::CancelledError);
}

TEST_F(HttpTimeoutCancellationFixture,
       ClientDestructionCancelsAndDrainsStalledTlsHandshakeAndConnectDelay) {
    ControllableTlsServer server(
        spot_leaf_,
        {
            {ConnectionScript::StallBeforeTlsHandshake, ""},
            {ConnectionScript::StallBeforeTlsHandshake, ""},
        });

    const HttpTimeoutConfig long_timeouts{5000ms, 5000ms, 10000ms, 5000ms, 5000ms, 1000ms};
    auto rest_client = make_rest_client(server.port(), long_timeouts);
    auto oms_client = make_oms_client(server.port(), long_timeouts);

    std::optional<RestErrorCode> rest_code;
    std::optional<OmsErrorCode> oms_code;

    std::thread t_rest([&] {
        const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        if (res.has_error()) {
            rest_code = res.error().code;
        }
    });
    std::thread t_oms([&] {
        const auto res = oms_client->get_account_balance("USDT");
        if (res.has_error()) {
            oms_code = res.error().code;
        }
    });

    ASSERT_TRUE(server.wait_for_accepted(2, 3000ms));

    const auto start = std::chrono::steady_clock::now();
    rest_client.reset();
    oms_client.reset();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    t_rest.join();
    t_oms.join();

    EXPECT_LT(elapsed, 2000ms);
    ASSERT_TRUE(rest_code.has_value());
    EXPECT_EQ(*rest_code, RestErrorCode::CancelledError);
    ASSERT_TRUE(oms_code.has_value());
    EXPECT_EQ(*oms_code, OmsErrorCode::CancelledError);
}

TEST_F(HttpTimeoutCancellationFixture,
       ClientDestructionCancelsAndDrainsInFlightRetryBackoffDelay) {
    // Force attempt 1 to fail with a retryable connection drop so both clients enter
    // a long 5000ms retry backoff wait.
    ControllableTlsServer server(
        spot_leaf_,
        {
            {ConnectionScript::StallMidHttpResponse, ""},
            {ConnectionScript::StallMidHttpResponse, ""},
        });

    const HttpTimeoutConfig short_read_timeouts{5000ms, 5000ms, 5000ms, 5000ms, 150ms, 500ms};
    QuantXCore::utils::HttpRetryPolicy retry_policy;
    retry_policy.max_retries = 3;
    retry_policy.base_backoff = 5000ms;
    retry_policy.max_backoff = 10000ms;
    retry_policy.max_retry_after = 10000ms;
    retry_policy.jitter_ratio = 0.0;

    quantxcore::data::detail::RestClientConnectionOverride rest_opts;
    rest_opts.connect_host = "127.0.0.1";
    rest_opts.connect_port = std::to_string(server.port());
    rest_opts.ca_bundle_path = ca_path_;
    rest_opts.use_system_ca = false;
    rest_opts.timeouts = short_read_timeouts;
    rest_opts.retry_policy = retry_policy;
    auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
        TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(rest_opts));

    quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
    oms_opts.connect_host = "127.0.0.1";
    oms_opts.connect_port = std::to_string(server.port());
    oms_opts.ca_bundle_path = ca_path_;
    oms_opts.use_system_ca = false;
    oms_opts.timeouts = short_read_timeouts;
    oms_opts.retry_policy = retry_policy;
    auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test_api_key",
        "test_api_secret",
        TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        std::move(oms_opts));

    std::optional<RestErrorCode> rest_code;
    std::uint32_t rest_attempts = 0;
    std::optional<OmsErrorCode> oms_code;
    std::uint32_t oms_attempts = 0;

    std::thread t_rest([&] {
        const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        if (res.has_error()) {
            rest_code = res.error().code;
            rest_attempts = res.error().attempts;
        }
    });
    std::thread t_oms([&] {
        const auto res = oms_client->get_account_balance("USDT");
        if (res.has_error()) {
            oms_code = res.error().code;
            oms_attempts = res.error().attempts;
        }
    });

    // Wait for both attempt 1 requests to reach the server, then let the 150ms read timeout
    // expire so both clients enter the 5000ms retry backoff wait.
    ASSERT_TRUE(server.wait_for_requests_read(2, 3000ms));
    std::this_thread::sleep_for(250ms);

    const auto start = std::chrono::steady_clock::now();
    rest_client.reset();
    oms_client.reset();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    t_rest.join();
    t_oms.join();

    EXPECT_LT(elapsed, 2000ms);
    ASSERT_TRUE(rest_code.has_value());
    EXPECT_EQ(*rest_code, RestErrorCode::CancelledError);
    EXPECT_EQ(rest_attempts, 1U);
    ASSERT_TRUE(oms_code.has_value());
    EXPECT_EQ(*oms_code, OmsErrorCode::CancelledError);
    EXPECT_EQ(oms_attempts, 1U);
}

TEST_F(HttpTimeoutCancellationFixture,
       ClientDestructionDrainsInFlightRequestsWhileDnsWorkerIsBlockedInCustomResolve) {
    std::mutex mu;
    std::condition_variable cv;
    bool release_workers = false;
    std::atomic<int> workers_entered{0};
    std::promise<void> both_entered;
    auto both_entered_future = both_entered.get_future();

    auto resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/2,
        /*max_queue_size=*/8,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            if (workers_entered.fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
                both_entered.set_value();
            }
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_workers; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    struct WorkerReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        ~WorkerReleaseGuard() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_workers};

    const HttpTimeoutConfig long_dns_timeouts{10000ms, 5000ms, 5000ms, 5000ms, 5000ms, 1000ms};

    quantxcore::data::detail::RestClientConnectionOverride rest_opts;
    rest_opts.connect_host = "blocked-rest-dns.invalid";
    rest_opts.connect_port = "443";
    rest_opts.ca_bundle_path = ca_path_;
    rest_opts.use_system_ca = false;
    rest_opts.timeouts = long_dns_timeouts;
    rest_opts.custom_dns_resolver = resolver;
    auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
        TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(rest_opts));

    quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
    oms_opts.connect_host = "blocked-oms-dns.invalid";
    oms_opts.connect_port = "443";
    oms_opts.ca_bundle_path = ca_path_;
    oms_opts.use_system_ca = false;
    oms_opts.timeouts = long_dns_timeouts;
    oms_opts.custom_dns_resolver = resolver;
    auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test_api_key",
        "test_api_secret",
        TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        std::move(oms_opts));

    std::optional<RestErrorCode> rest_code;
    std::optional<OmsErrorCode> oms_code;

    std::thread t_rest([&] {
        const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        if (res.has_error()) {
            rest_code = res.error().code;
        }
    });
    std::thread t_oms([&] {
        const auto res = oms_client->get_account_balance("USDT");
        if (res.has_error()) {
            oms_code = res.error().code;
        }
    });

    ASSERT_EQ(both_entered_future.wait_for(3000ms), std::future_status::ready);

    // Destroy both clients while both DNS worker threads are still blocked inside custom_resolve_fn.
    // DnsResolveJob::abandon() must unblock and drain both request threads promptly without
    // waiting for the blocked DNS workers or the 10000ms dns_timeout.
    const auto destroy_start = std::chrono::steady_clock::now();
    rest_client.reset();
    oms_client.reset();
    const auto destroy_elapsed = std::chrono::steady_clock::now() - destroy_start;

    t_rest.join();
    t_oms.join();

    EXPECT_LT(destroy_elapsed, 2000ms);
    ASSERT_TRUE(rest_code.has_value());
    EXPECT_EQ(*rest_code, RestErrorCode::CancelledError);
    ASSERT_TRUE(oms_code.has_value());
    EXPECT_EQ(*oms_code, OmsErrorCode::CancelledError);
}

TEST_F(HttpTimeoutCancellationFixture,
       ExceptionUnwindInMakeRequestUnregistersCleanlyAndNeverDeadlocksShutdown) {
    // 1. Direct execute_https_with_retry() unwind when make_request() throws.
    {
        QuantXCore::utils::HttpCancellationRegistry registry;
        ssl::context ssl_ctx(ssl::context::tls_client);
        QuantXCore::utils::HttpRetryPolicy policy;
        policy.max_retries = 2;

        EXPECT_THROW(
            (void)QuantXCore::utils::execute_https_with_retry(
                ssl_ctx,
                []() -> HttpsRequest { throw std::runtime_error("simulated factory failure"); },
                policy,
                /*retry_eligible=*/true,
                std::stop_token{},
                &registry),
            std::runtime_error);

        const auto start = std::chrono::steady_clock::now();
        registry.shutdown_and_drain();
        EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
    }

    // 2. BinanceOmsClient SigningFailure inside make_request() (via force_hmac_failure).
    {
        quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
        oms_opts.connect_host = "127.0.0.1";
        oms_opts.connect_port = "443";
        oms_opts.ca_bundle_path = ca_path_;
        oms_opts.use_system_ca = false;
        oms_opts.force_hmac_failure = true;
        auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key",
            "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet},
            std::move(oms_opts));

        const auto res = oms_client->get_account_balance("USDT");
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::ValidationError);
        EXPECT_EQ(res.error().field, std::optional<std::string>{"signature"});

        const auto start = std::chrono::steady_clock::now();
        oms_client.reset();
        EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
    }
}

template <typename Predicate>
bool wait_for_condition(Predicate&& pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

TEST(DnsResolverServiceQueueSemanticsTest, AbandonImmediatelyReclaimsPendingQueueCapacity) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    std::mutex mu;
    std::condition_variable cv;
    bool release_worker = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();

    auto resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/2,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_worker; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        ~ReleaseGuard() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_worker};

    asio::io_context ioc;
    auto blocker_job = resolver->submit(
        ioc, "blocker.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);

    // Fill the 2 pending queue slots.
    auto job1 = resolver->submit(
        ioc, "queued1.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    auto job2 = resolver->submit(
        ioc, "queued2.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(job1, nullptr);
    ASSERT_NE(job2, nullptr);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 2U);

    // 3rd submit must be rejected immediately with try_again.
    boost::system::error_code rejected_ec;
    bool rejected_called = false;
    asio::io_context rejected_ioc;
    auto rejected_job = resolver->submit(
        rejected_ioc,
        "overflow.invalid",
        "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
            rejected_called = true;
            rejected_ec = ec;
        });
    EXPECT_EQ(rejected_job, nullptr);
    rejected_ioc.run();
    EXPECT_TRUE(rejected_called);
    EXPECT_EQ(rejected_ec, boost::asio::error::try_again);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 2U);

    // Abandoning 1 queued job immediately drops pending queue size to 1 and frees a slot.
    job1->abandon();
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 1U);

    auto job3 = resolver->submit(
        ioc, "queued3.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(job3, nullptr);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 2U);

    // Abandoning both remaining queued jobs immediately drops pending queue size to 0.
    job2->abandon();
    job3->abandon();
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);

    // Two new submits now succeed immediately.
    auto job4 = resolver->submit(
        ioc, "queued4.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    auto job5 = resolver->submit(
        ioc, "queued5.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(job4, nullptr);
    ASSERT_NE(job5, nullptr);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 2U);

    job4->abandon();
    job5->abandon();
    blocker_job->abandon();
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
}

TEST_F(HttpTimeoutCancellationFixture,
       EndToEndRestAndOmsDnsTimeoutAndCancellationReclaimQueueCapacity) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    ControllableTlsServer rest_server(
        spot_leaf_, {{ConnectionScript::RespondOk, kValidDepthSnapshotJson}});
    ControllableTlsServer oms_server(
        spot_leaf_, {{ConnectionScript::RespondOk, kValidBalanceJson}});

    std::mutex mu;
    std::condition_variable cv;
    bool release_blocker = false;
    std::promise<void> blocker_entered;
    auto blocker_entered_future = blocker_entered.get_future();

    auto resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/2,
        [&](const std::string& host,
            const std::string& port,
            std::vector<tcp::endpoint>& out_endpoints) {
            if (host == "blocker.invalid") {
                blocker_entered.set_value();
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return release_blocker; });
                return boost::system::error_code(boost::asio::error::host_not_found);
            }
            const auto port_num = static_cast<std::uint16_t>(std::stoul(port));
            out_endpoints.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port_num));
            return boost::system::error_code{};
        });

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        ~ReleaseGuard() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_blocker};

    asio::io_context blocker_ioc;
    auto blocker_job = resolver->submit(
        blocker_ioc,
        "blocker.invalid",
        "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(blocker_entered_future.wait_for(2s), std::future_status::ready);

    // 1. Saturate queue with 1 REST + 1 OMS request that time out on dns_timeout.
    {
        const HttpTimeoutConfig short_dns{50ms, 500ms, 500ms, 500ms, 500ms, 500ms};

        quantxcore::data::detail::RestClientConnectionOverride rest_opts;
        rest_opts.connect_host = "rest-timeout.invalid";
        rest_opts.connect_port = std::to_string(rest_server.port());
        rest_opts.ca_bundle_path = ca_path_;
        rest_opts.use_system_ca = false;
        rest_opts.timeouts = short_dns;
        rest_opts.custom_dns_resolver = resolver;
        auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(rest_opts));

        quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
        oms_opts.connect_host = "oms-timeout.invalid";
        oms_opts.connect_port = std::to_string(oms_server.port());
        oms_opts.ca_bundle_path = ca_path_;
        oms_opts.use_system_ca = false;
        oms_opts.timeouts = short_dns;
        oms_opts.custom_dns_resolver = resolver;
        auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key",
            "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet},
            std::move(oms_opts));

        std::optional<RestErrorCode> rest_code;
        std::optional<OmsErrorCode> oms_code;
        std::thread t_rest([&] {
            const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
            if (res.has_error()) rest_code = res.error().code;
        });
        std::thread t_oms([&] {
            const auto res = oms_client->get_account_balance("USDT");
            if (res.has_error()) oms_code = res.error().code;
        });

        t_rest.join();
        t_oms.join();

        ASSERT_TRUE(rest_code.has_value());
        EXPECT_EQ(*rest_code, RestErrorCode::TimeoutError);
        ASSERT_TRUE(oms_code.has_value());
        EXPECT_EQ(*oms_code, OmsErrorCode::TimeoutError);
        EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
    }

    // 2. Saturate queue again with 1 REST (stop_token) + 1 OMS (cancel_all()) cancellation.
    {
        const HttpTimeoutConfig long_dns{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};

        quantxcore::data::detail::RestClientConnectionOverride rest_opts;
        rest_opts.connect_host = "rest-cancel.invalid";
        rest_opts.connect_port = std::to_string(rest_server.port());
        rest_opts.ca_bundle_path = ca_path_;
        rest_opts.use_system_ca = false;
        rest_opts.timeouts = long_dns;
        rest_opts.custom_dns_resolver = resolver;
        auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(rest_opts));

        quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
        oms_opts.connect_host = "oms-cancel.invalid";
        oms_opts.connect_port = std::to_string(oms_server.port());
        oms_opts.ca_bundle_path = ca_path_;
        oms_opts.use_system_ca = false;
        oms_opts.timeouts = long_dns;
        oms_opts.custom_dns_resolver = resolver;
        auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key",
            "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet},
            std::move(oms_opts));

        std::stop_source stop_src;
        std::optional<RestErrorCode> rest_code;
        std::optional<OmsErrorCode> oms_code;

        std::thread t_rest([&] {
            const auto res =
                rest_client->fetch_order_book_snapshot("BTCUSDT", 10, stop_src.get_token());
            if (res.has_error()) rest_code = res.error().code;
        });
        std::thread t_oms([&] {
            const auto res = oms_client->get_account_balance("USDT");
            if (res.has_error()) oms_code = res.error().code;
        });

        ASSERT_TRUE(wait_for_condition(
            [&] { return dns_resolver_pending_queue_size_for_test(*resolver) == 2U; }));
        stop_src.request_stop();
        oms_client->cancel_all();

        t_rest.join();
        t_oms.join();

        ASSERT_TRUE(rest_code.has_value());
        EXPECT_EQ(*rest_code, RestErrorCode::CancelledError);
        ASSERT_TRUE(oms_code.has_value());
        EXPECT_EQ(*oms_code, OmsErrorCode::CancelledError);
        EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
    }

    // 3. While worker is STILL blocked, enqueue both a subsequent REST and OMS request.
    //    Neither must fail with try_again/NetworkError; once worker unblocks, both succeed.
    {
        const HttpTimeoutConfig long_dns{5000ms, 2000ms, 2000ms, 2000ms, 2000ms, 1000ms};

        quantxcore::data::detail::RestClientConnectionOverride rest_opts;
        rest_opts.connect_host = "rest-recovery.local";
        rest_opts.connect_port = std::to_string(rest_server.port());
        rest_opts.ca_bundle_path = ca_path_;
        rest_opts.use_system_ca = false;
        rest_opts.timeouts = long_dns;
        rest_opts.custom_dns_resolver = resolver;
        auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(rest_opts));

        quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
        oms_opts.connect_host = "oms-recovery.local";
        oms_opts.connect_port = std::to_string(oms_server.port());
        oms_opts.ca_bundle_path = ca_path_;
        oms_opts.use_system_ca = false;
        oms_opts.timeouts = long_dns;
        oms_opts.custom_dns_resolver = resolver;
        auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key",
            "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet},
            std::move(oms_opts));

        bool rest_ok = false;
        bool oms_ok = false;
        std::thread t_rest([&] {
            const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
            rest_ok = res.ok() && res.value().last_update_id == 1027024U;
        });
        std::thread t_oms([&] {
            const auto res = oms_client->get_account_balance("USDT");
            oms_ok = res.ok() && std::abs(res.value() - 1234.56) < 1e-9;
        });

        ASSERT_TRUE(wait_for_condition(
            [&] { return dns_resolver_pending_queue_size_for_test(*resolver) == 2U; }));

        blocker_job->abandon();
        {
            std::lock_guard<std::mutex> lock(mu);
            release_blocker = true;
        }
        cv.notify_all();

        t_rest.join();
        t_oms.join();

        EXPECT_TRUE(rest_ok);
        EXPECT_TRUE(oms_ok);
        EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
    }
}

TEST(DnsResolverServiceQueueSemanticsTest, PostDestructionAbandonIsSafeAndIdempotent) {
    std::mutex mu;
    std::condition_variable cv;
    bool release_worker = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();

    auto resolver = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_worker; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    asio::io_context ioc;
    auto running_job = resolver->submit(
        ioc, "running.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(running_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

    auto queued_job = resolver->submit(
        ioc, "queued.invalid", "443", [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(queued_job, nullptr);

    // Release worker so ~DnsResolverService() shuts down and joins cleanly.
    {
        std::lock_guard<std::mutex> lock(mu);
        release_worker = true;
    }
    cv.notify_all();
    resolver.reset();

    // Calling abandon() (and duplicate abandon()) after DnsResolverService destruction
    // must be completely safe because DnsQueueState is held via weak_ptr.
    running_job->abandon();
    running_job->abandon();
    queued_job->abandon();
    queued_job->abandon();
    EXPECT_TRUE(running_job->is_abandoned());
    EXPECT_TRUE(queued_job->is_abandoned());

    ioc.run();
}

TEST(DnsResolverServiceQueueSemanticsTest,
     ConcurrentSubmitAbandonWorkerAndShutdownStressLinearizesCleanly) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    constexpr int kRounds = 12;
    constexpr int kSubmitterThreads = 4;
    constexpr int kJobsPerSubmitter = 16;

    for (int round = 0; round < kRounds; ++round) {
        auto resolver = std::make_unique<DnsResolverService>(
            /*worker_count=*/2,
            /*max_queue_size=*/6,
            [](const std::string&, const std::string&, std::vector<tcp::endpoint>& out) {
                std::this_thread::sleep_for(1ms);
                out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
                return boost::system::error_code{};
            });

        std::vector<std::unique_ptr<asio::io_context>> iocs;
        iocs.reserve(kSubmitterThreads * kJobsPerSubmitter);
        for (int idx = 0; idx < kSubmitterThreads * kJobsPerSubmitter; ++idx) {
            iocs.push_back(std::make_unique<asio::io_context>());
        }

        std::mutex jobs_mu;
        std::vector<std::shared_ptr<QuantXCore::utils::DnsResolveJob>> submitted_jobs;
        std::atomic<bool> submitters_done{false};

        std::vector<std::thread> submitters;
        submitters.reserve(kSubmitterThreads);

        for (int t = 0; t < kSubmitterThreads; ++t) {
            submitters.emplace_back([&, t] {
                for (int j = 0; j < kJobsPerSubmitter; ++j) {
                    auto& ioc = *iocs[static_cast<std::size_t>(t * kJobsPerSubmitter + j)];
                    int cb_count = 0;
                    boost::system::error_code cb_ec;
                    auto job = resolver->submit(
                        ioc,
                        "stress-" + std::to_string(t) + "-" + std::to_string(j) + ".invalid",
                        "443",
                        [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
                            ++cb_count;
                            cb_ec = ec;
                        });

                    if (job == nullptr) {
                        ioc.run();
                        EXPECT_EQ(cb_count, 1);
                        EXPECT_TRUE(cb_ec == boost::asio::error::operation_aborted ||
                                    cb_ec == boost::asio::error::try_again)
                            << "Unexpected rejection ec: " << cb_ec.message();
                        continue;
                    }

                    {
                        std::lock_guard<std::mutex> lock(jobs_mu);
                        submitted_jobs.push_back(job);
                    }

                    if ((t + j) % 3 == 0) {
                        job->abandon();
                    }

                    ioc.run();
                    EXPECT_LE(cb_count, 1);
                    if (cb_count == 0) {
                        EXPECT_TRUE(job->is_abandoned());
                    } else {
                        EXPECT_TRUE(!cb_ec || cb_ec == boost::asio::error::operation_aborted)
                            << "Unexpected completion ec: " << cb_ec.message();
                    }
                }
            });
        }

        std::thread abandoner([&] {
            std::size_t next_idx = 0;
            while (!submitters_done.load(std::memory_order_acquire)) {
                std::shared_ptr<QuantXCore::utils::DnsResolveJob> job;
                {
                    std::lock_guard<std::mutex> lock(jobs_mu);
                    if (next_idx < submitted_jobs.size()) {
                        job = submitted_jobs[next_idx++];
                    }
                }
                if (job) {
                    job->abandon();
                } else {
                    std::this_thread::yield();
                }
            }
        });

        std::thread shutdown_thread([&] {
            std::this_thread::sleep_for(3ms);
            resolver->shutdown();
        });

        for (auto& s : submitters) {
            s.join();
        }
        submitters_done.store(true, std::memory_order_release);
        abandoner.join();
        shutdown_thread.join();

        EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
        // Second explicit shutdown is idempotent.
        resolver->shutdown();
    }
}

TEST(DnsResolverServiceQueueSemanticsTest, WorkerInitiatedShutdownAndAbandonInteraction) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    std::mutex mu;
    std::condition_variable cv;
    bool allow_worker_shutdown = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();
    std::promise<void> worker_shutdown_done;
    auto worker_shutdown_done_future = worker_shutdown_done.get_future();

    DnsResolverService* raw_resolver = nullptr;
    auto resolver = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return allow_worker_shutdown; });
            }
            // Worker-initiated shutdown: must not self-join deadlock.
            raw_resolver->shutdown();
            worker_shutdown_done.set_value();
            return boost::system::error_code(boost::asio::error::host_not_found);
        });
    raw_resolver = resolver.get();

    asio::io_context blocker_ioc;
    auto blocker_job = resolver->submit(
        blocker_ioc,
        "blocker.invalid",
        "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

    asio::io_context abandoned_ioc;
    bool abandoned_called = false;
    auto abandoned_job = resolver->submit(
        abandoned_ioc,
        "abandoned.invalid",
        "443",
        [&](boost::system::error_code, std::vector<tcp::endpoint>) { abandoned_called = true; });
    ASSERT_NE(abandoned_job, nullptr);

    asio::io_context live_ioc;
    bool live_called = false;
    boost::system::error_code live_ec;
    auto live_job = resolver->submit(
        live_ioc,
        "live.invalid",
        "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint>) {
            live_called = true;
            live_ec = ec;
        });
    ASSERT_NE(live_job, nullptr);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 2U);

    // Abandon one queued job before worker-initiated shutdown runs.
    abandoned_job->abandon();
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 1U);

    {
        std::lock_guard<std::mutex> lock(mu);
        allow_worker_shutdown = true;
    }
    cv.notify_all();
    ASSERT_EQ(worker_shutdown_done_future.wait_for(2s), std::future_status::ready);

    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);

    abandoned_ioc.run();
    EXPECT_FALSE(abandoned_called);

    live_ioc.run();
    EXPECT_TRUE(live_called);
    EXPECT_EQ(live_ec, boost::asio::error::operation_aborted);

    // Calling abandon() on the already-aborted job afterward is safe.
    live_job->abandon();
    blocker_job->abandon();

    // Subsequent external shutdown must still join the worker thread cleanly.
    resolver->shutdown();
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
}

TEST_F(HttpTimeoutCancellationFixture,
       ClientDestructionShutdownAndDrainReclaimsQueuedDnsJobsImmediately) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    std::mutex mu;
    std::condition_variable cv;
    bool release_worker = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();

    auto resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_worker; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    struct ReleaseGuard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& release;
        ~ReleaseGuard() {
            {
                std::lock_guard<std::mutex> lock(mu);
                release = true;
            }
            cv.notify_all();
        }
    } release_guard{mu, cv, release_worker};

    asio::io_context blocker_ioc;
    auto blocker_job = resolver->submit(
        blocker_ioc,
        "blocker.invalid",
        "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

    const HttpTimeoutConfig long_dns{10000ms, 5000ms, 5000ms, 5000ms, 5000ms, 1000ms};

    quantxcore::data::detail::RestClientConnectionOverride rest_opts;
    rest_opts.connect_host = "queued-rest-drain.invalid";
    rest_opts.connect_port = "443";
    rest_opts.ca_bundle_path = ca_path_;
    rest_opts.use_system_ca = false;
    rest_opts.timeouts = long_dns;
    rest_opts.custom_dns_resolver = resolver;
    auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
        TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(rest_opts));

    quantxcore::execution::detail::OmsClientConnectionOverride oms_opts;
    oms_opts.connect_host = "queued-oms-drain.invalid";
    oms_opts.connect_port = "443";
    oms_opts.ca_bundle_path = ca_path_;
    oms_opts.use_system_ca = false;
    oms_opts.timeouts = long_dns;
    oms_opts.custom_dns_resolver = resolver;
    auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test_api_key",
        "test_api_secret",
        TradingConfig{MarketType::Spot, Environment::SpotTestnet},
        std::move(oms_opts));

    std::optional<RestErrorCode> rest_code;
    std::optional<OmsErrorCode> oms_code;

    std::thread t_rest([&] {
        const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        if (res.has_error()) rest_code = res.error().code;
    });
    std::thread t_oms([&] {
        const auto res = oms_client->get_account_balance("USDT");
        if (res.has_error()) oms_code = res.error().code;
    });

    ASSERT_TRUE(wait_for_condition(
        [&] { return dns_resolver_pending_queue_size_for_test(*resolver) == 2U; }));

    // Client destruction invokes HttpCancellationRegistry::shutdown_and_drain(),
    // which cancels queued DNS jobs, immediately drops pending queue size to 0 while
    // the worker remains blocked, and drains promptly.
    const auto start = std::chrono::steady_clock::now();
    rest_client.reset();
    oms_client.reset();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    t_rest.join();
    t_oms.join();

    EXPECT_LT(elapsed, 2000ms);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
    ASSERT_TRUE(rest_code.has_value());
    EXPECT_EQ(*rest_code, RestErrorCode::CancelledError);
    ASSERT_TRUE(oms_code.has_value());
    EXPECT_EQ(*oms_code, OmsErrorCode::CancelledError);

    blocker_job->abandon();
}

TEST_F(HttpTimeoutCancellationFixture, TimeoutErrorTakesPrecedenceOverDnsOperationAborted) {
    auto stopped_resolver = std::make_shared<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            return boost::system::error_code(boost::asio::error::host_not_found);
        });
    stopped_resolver->shutdown();

    // 1. Direct execute_https_request()
    {
        auto ssl_ctx = QuantXCore::utils::make_client_tls_context(
            QuantXCore::utils::TlsClientOptions{ca_path_, false});

        HttpsRequest req;
        req.connect_host = "stopped-timeout-precedence.invalid";
        req.connect_port = "443";
        req.tls_host = "testnet.binance.vision";
        req.host_header = "testnet.binance.vision";
        req.target = "/api/v3/depth?symbol=BTCUSDT&limit=5";
        req.test_hooks.custom_dns_resolver = stopped_resolver;
        req.test_hooks.force_timeout_before_dns_completion = true;

        const auto res = QuantXCore::utils::execute_https_request(ssl_ctx, req);
        const auto* err = std::get_if<HttpsError>(&res);
        ASSERT_NE(err, nullptr);
        EXPECT_EQ(err->code, HttpsErrorCode::TimeoutError);
        EXPECT_EQ(err->phase, HttpRequestPhase::DnsResolve);
    }

    // 2. BinanceRestClient
    {
        quantxcore::data::detail::RestClientConnectionOverride opts;
        opts.connect_host = "stopped-rest-timeout-precedence.invalid";
        opts.connect_port = "443";
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.custom_dns_resolver = stopped_resolver;
        opts.force_timeout_before_dns_completion = true;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet}, std::move(opts));
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 10);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::TimeoutError);
    }

    // 3. BinanceOmsClient
    {
        quantxcore::execution::detail::OmsClientConnectionOverride opts;
        opts.connect_host = "stopped-oms-timeout-precedence.invalid";
        opts.connect_port = "443";
        opts.ca_bundle_path = ca_path_;
        opts.use_system_ca = false;
        opts.custom_dns_resolver = stopped_resolver;
        opts.force_timeout_before_dns_completion = true;

        auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test_api_key",
            "test_api_secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet},
            std::move(opts));
        const auto res = client->get_account_balance("USDT");
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::TimeoutError);
    }
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     AbandonCallbackSelfDestructionDoesNotUseAfterFree) {
    using QuantXCore::utils::DnsResolveJob;

    // 1. Dequeued/running job where `cb` owns the sole remaining `shared_ptr<DnsResolveJob>`
    //    while `state_weak` is still alive. The callback destructor releases the worker and waits
    //    deterministically until the worker drops its `shared_ptr` before resetting `holder->job`,
    //    ensuring `~DnsResolveJob()` runs inside `cb = nullptr` strictly after `abandon()` has
    //    finished all accesses to `this`.
    {
        std::mutex mu;
        std::condition_variable cv;
        bool release_worker = false;
        std::promise<void> worker_entered;
        auto worker_entered_future = worker_entered.get_future();

        auto resolver = std::make_unique<DnsResolverService>(
            /*worker_count=*/1,
            /*max_queue_size=*/4,
            [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
                worker_entered.set_value();
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return release_worker; });
                return boost::system::error_code(boost::asio::error::host_not_found);
            });

        struct SelfHolder {
            std::shared_ptr<DnsResolveJob> job;
            std::mutex* mu{nullptr};
            std::condition_variable* cv{nullptr};
            bool* release_worker{nullptr};
            std::atomic<bool>* destroyed{nullptr};

            ~SelfHolder() {
                if (mu != nullptr) {
                    {
                        std::lock_guard<std::mutex> lock(*mu);
                        *release_worker = true;
                    }
                    cv->notify_all();
                    const auto deadline = std::chrono::steady_clock::now() + 2s;
                    while (job.use_count() > 1 && std::chrono::steady_clock::now() < deadline) {
                        std::this_thread::yield();
                    }
                }
                job.reset();
                if (destroyed != nullptr) {
                    destroyed->store(true, std::memory_order_release);
                }
            }
        };

        std::atomic<bool> holder_destroyed{false};
        auto holder = std::make_shared<SelfHolder>();
        holder->mu = &mu;
        holder->cv = &cv;
        holder->release_worker = &release_worker;
        holder->destroyed = &holder_destroyed;

        asio::io_context ioc;
        int cb_calls = 0;
        auto job = resolver->submit(
            ioc,
            "self-destroy-running.invalid",
            "443",
            [holder, &cb_calls](boost::system::error_code, std::vector<tcp::endpoint>) {
                ++cb_calls;
            });
        ASSERT_NE(job, nullptr);
        ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

        std::weak_ptr<DnsResolveJob> weak_job = job;
        holder->job = job;
        DnsResolveJob* const raw_job = job.get();
        job.reset();
        holder.reset();

        raw_job->abandon();

        EXPECT_TRUE(holder_destroyed.load(std::memory_order_acquire));
        EXPECT_TRUE(weak_job.expired());
        ioc.run();
        EXPECT_EQ(cb_calls, 0);
    }

    // 2. Queued job where `cb` also owns a `shared_ptr<DnsResolveJob>`: `abandon()` unlinks the
    //    queue entry first and then destroys `cb` outside all locks.
    {
        std::mutex mu;
        std::condition_variable cv;
        bool release_blocker = false;
        std::promise<void> blocker_entered;
        auto blocker_entered_future = blocker_entered.get_future();

        auto resolver = std::make_unique<DnsResolverService>(
            /*worker_count=*/1,
            /*max_queue_size=*/4,
            [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
                blocker_entered.set_value();
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return release_blocker; });
                return boost::system::error_code(boost::asio::error::host_not_found);
            });

        asio::io_context blocker_ioc;
        auto blocker_job = resolver->submit(
            blocker_ioc,
            "blocker.invalid",
            "443",
            [](boost::system::error_code, std::vector<tcp::endpoint>) {});
        ASSERT_NE(blocker_job, nullptr);
        ASSERT_EQ(blocker_entered_future.wait_for(2s), std::future_status::ready);

        struct QueuedHolder {
            std::shared_ptr<DnsResolveJob> job;
            std::atomic<bool>* destroyed{nullptr};
            ~QueuedHolder() {
                job.reset();
                if (destroyed != nullptr) {
                    destroyed->store(true, std::memory_order_release);
                }
            }
        };

        std::atomic<bool> queued_holder_destroyed{false};
        auto holder = std::make_shared<QueuedHolder>();
        holder->destroyed = &queued_holder_destroyed;

        asio::io_context queued_ioc;
        auto queued_job = resolver->submit(
            queued_ioc,
            "self-destroy-queued.invalid",
            "443",
            [holder](boost::system::error_code, std::vector<tcp::endpoint>) {});
        ASSERT_NE(queued_job, nullptr);

        std::weak_ptr<DnsResolveJob> weak_queued = queued_job;
        holder->job = queued_job;
        DnsResolveJob* const raw_queued = queued_job.get();
        queued_job.reset();
        holder.reset();

        raw_queued->abandon();

        EXPECT_TRUE(queued_holder_destroyed.load(std::memory_order_acquire));
        EXPECT_TRUE(weak_queued.expired());
        queued_ioc.run();

        blocker_job->abandon();
        {
            std::lock_guard<std::mutex> lock(mu);
            release_blocker = true;
        }
        cv.notify_all();
        blocker_ioc.run();
    }
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     AbandonCrossThreadWorkGuardReleaseDoesNotUseAfterFree) {
    using QuantXCore::utils::DnsResolveJob;
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    std::mutex mu;
    std::condition_variable cv;
    bool release_blocker = false;
    std::promise<void> blocker_entered;
    auto blocker_entered_future = blocker_entered.get_future();

    auto resolver = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            blocker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_blocker; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    asio::io_context blocker_ioc;
    auto blocker_job = resolver->submit(
        blocker_ioc,
        "blocker.invalid",
        "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(blocker_entered_future.wait_for(2s), std::future_status::ready);

    constexpr int kIterations = 64;
    for (int i = 0; i < kIterations; ++i) {
        asio::io_context caller_ioc;
        auto target_job = resolver->submit(
            caller_ioc,
            "cross-thread-wg-" + std::to_string(i) + ".invalid",
            "443",
            [](boost::system::error_code, std::vector<tcp::endpoint>) {});
        ASSERT_NE(target_job, nullptr);
        ASSERT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 1U);

        DnsResolveJob* const raw_job = target_job.get();
        std::weak_ptr<DnsResolveJob> weak_job = target_job;

        std::promise<void> thread_a_running;
        auto thread_a_running_future = thread_a_running.get_future();

        // Thread A owns the only external shared_ptr<DnsResolveJob> and destroys it immediately
        // upon caller_ioc.run() exiting when abandon() releases the work guard.
        std::thread thread_a([&, job = std::move(target_job)]() mutable {
            asio::post(caller_ioc, [&] { thread_a_running.set_value(); });
            caller_ioc.run();
            job.reset();
        });

        ASSERT_EQ(thread_a_running_future.wait_for(2s), std::future_status::ready);
        raw_job->abandon();
        thread_a.join();

        EXPECT_TRUE(weak_job.expired());
        EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
    }

    blocker_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu);
        release_blocker = true;
    }
    cv.notify_all();
    blocker_ioc.run();
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     CompletePostFailureReleasesWorkGuardAndDestroysCallbackOutsideLock) {
    using QuantXCore::utils::DnsResolveJob;
    using QuantXCore::utils::detail::DnsResolverTestOptions;
    using QuantXCore::utils::detail::make_dns_resolver_service_for_test;

    std::promise<void> allow_resolve;
    auto allow_resolve_future = allow_resolve.get_future();
    std::atomic<int> post_attempts{0};

    DnsResolverTestOptions opts;
    opts.worker_count = 1;
    opts.max_queue_size = 4;
    opts.custom_resolve_fn = [&](const std::string&,
                                 const std::string&,
                                 std::vector<tcp::endpoint>& out) {
        allow_resolve_future.wait_for(2s);
        out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
        return boost::system::error_code{};
    };
    // By-value std::function<void()> destroys its copy during stack unwind while mu_ is locked.
    opts.post_fn = [&](asio::io_context&, std::function<void()> fn) {
        post_attempts.fetch_add(1, std::memory_order_acq_rel);
        (void)fn;
        throw std::bad_alloc();
    };

    auto resolver = make_dns_resolver_service_for_test(std::move(opts));

    struct CallbackDtorProbe {
        std::weak_ptr<DnsResolveJob> weak_job;
        std::atomic<bool>* dtor_ran{nullptr};
        std::atomic<bool>* observed_abandoned{nullptr};

        ~CallbackDtorProbe() {
            if (auto j = weak_job.lock()) {
                // Re-acquiring mu_ via abandon() and is_abandoned() proves callback destruction
                // occurs strictly outside mu_ (otherwise this would self-deadlock).
                j->abandon();
                if (observed_abandoned != nullptr) {
                    observed_abandoned->store(j->is_abandoned(), std::memory_order_release);
                }
            }
            if (dtor_ran != nullptr) {
                dtor_ran->store(true, std::memory_order_release);
            }
        }
    };

    std::atomic<bool> dtor_ran{false};
    std::atomic<bool> observed_abandoned{false};
    auto probe = std::make_shared<CallbackDtorProbe>();
    probe->dtor_ran = &dtor_ran;
    probe->observed_abandoned = &observed_abandoned;

    asio::io_context caller_ioc;
    std::atomic<int> cb_invocations{0};
    auto job = resolver->submit(
        caller_ioc,
        "post-failure.invalid",
        "443",
        [probe, &cb_invocations](boost::system::error_code, std::vector<tcp::endpoint>) {
            cb_invocations.fetch_add(1, std::memory_order_acq_rel);
        });
    ASSERT_NE(job, nullptr);

    probe->weak_job = job;
    probe.reset();
    allow_resolve.set_value();

    // Work guard must be released only after `~cb()` finishes outside `mu_`, so when
    // caller_ioc.run() exits, callback destruction has already happened-before return.
    caller_ioc.run();
    EXPECT_TRUE(dtor_ran.load(std::memory_order_acquire));

    EXPECT_EQ(post_attempts.load(std::memory_order_acquire), 1);
    EXPECT_EQ(cb_invocations.load(std::memory_order_acquire), 0);
    EXPECT_TRUE(observed_abandoned.load(std::memory_order_acquire));
}

TEST_F(HttpTimeoutCancellationFixture, HttpsTransportCompletePostFailureRemainsBoundedByDnsTimeout) {
    using QuantXCore::utils::detail::DnsResolverTestOptions;
    using QuantXCore::utils::detail::make_dns_resolver_service_for_test;

    std::atomic<int> post_attempts{0};
    DnsResolverTestOptions opts;
    opts.worker_count = 1;
    opts.max_queue_size = 4;
    opts.custom_resolve_fn = [](const std::string&,
                                const std::string&,
                                std::vector<tcp::endpoint>& out) {
        out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
        return boost::system::error_code{};
    };
    opts.post_fn = [&](asio::io_context&, std::function<void()> fn) {
        post_attempts.fetch_add(1, std::memory_order_acq_rel);
        (void)fn;
        throw std::bad_alloc();
    };

    std::shared_ptr<DnsResolverService> resolver =
        make_dns_resolver_service_for_test(std::move(opts));

    auto ssl_ctx = QuantXCore::utils::make_client_tls_context(
        QuantXCore::utils::TlsClientOptions{ca_path_, false});

    HttpsRequest req;
    req.connect_host = "post-failure-timeout.invalid";
    req.connect_port = "443";
    req.tls_host = "testnet.binance.vision";
    req.host_header = "testnet.binance.vision";
    req.target = "/api/v3/depth?symbol=BTCUSDT&limit=5";
    req.timeouts.dns_timeout = 80ms;
    req.test_hooks.custom_dns_resolver = resolver;

    const auto start = std::chrono::steady_clock::now();
    const auto result = QuantXCore::utils::execute_https_request(ssl_ctx, req);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    const auto* err = std::get_if<HttpsError>(&result);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->code, HttpsErrorCode::TimeoutError);
    EXPECT_EQ(err->phase, HttpRequestPhase::DnsResolve);
    EXPECT_LT(elapsed, 1500ms);
    EXPECT_GE(post_attempts.load(std::memory_order_acquire), 1);
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     SubmitQueueInsertBadAllocLeavesNoLeakedJobWorkGuardOrLockedCallbackDestruction) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;
    using QuantXCore::utils::detail::DnsResolverTestOptions;
    using QuantXCore::utils::detail::make_dns_resolver_service_for_test;

    std::atomic<bool> fail_once{true};
    DnsResolverTestOptions opts;
    opts.worker_count = 1;
    opts.max_queue_size = 4;
    opts.custom_resolve_fn = [](const std::string&,
                                const std::string&,
                                std::vector<tcp::endpoint>& out) {
        out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
        return boost::system::error_code{};
    };
    opts.before_queue_insert_fn = [&] {
        if (fail_once.exchange(false, std::memory_order_acq_rel)) {
            throw std::bad_alloc();
        }
    };

    auto resolver = make_dns_resolver_service_for_test(std::move(opts));

    struct QueueInsertDtorProbe {
        const DnsResolverService* resolver{nullptr};
        std::atomic<bool>* dtor_ran{nullptr};
        std::atomic<std::size_t>* observed_queue_size{nullptr};

        ~QueueInsertDtorProbe() {
            if (resolver != nullptr && observed_queue_size != nullptr) {
                // Acquiring state_->mu inside callback destruction proves `job` is destroyed
                // strictly outside `state_->mu` on exception unwind.
                observed_queue_size->store(
                    dns_resolver_pending_queue_size_for_test(*resolver),
                    std::memory_order_release);
            }
            if (dtor_ran != nullptr) {
                dtor_ran->store(true, std::memory_order_release);
            }
        }
    };

    std::atomic<bool> dtor_ran{false};
    std::atomic<std::size_t> observed_queue_size{999U};
    auto probe = std::make_shared<QueueInsertDtorProbe>();
    probe->resolver = resolver.get();
    probe->dtor_ran = &dtor_ran;
    probe->observed_queue_size = &observed_queue_size;

    asio::io_context failed_ioc;
    EXPECT_THROW(
        (void)resolver->submit(
            failed_ioc,
            "insert-bad-alloc.invalid",
            "443",
            [probe = std::move(probe)](boost::system::error_code, std::vector<tcp::endpoint>) {}),
        std::bad_alloc);

    EXPECT_TRUE(dtor_ran.load(std::memory_order_acquire));
    EXPECT_EQ(observed_queue_size.load(std::memory_order_acquire), 0U);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);

    // No work guard leaked on failed_ioc; run() must exit immediately.
    EXPECT_EQ(failed_ioc.run(), 0U);

    // Subsequent submit() must succeed cleanly.
    asio::io_context ok_ioc;
    bool ok_called = false;
    boost::system::error_code ok_ec;
    std::vector<tcp::endpoint> ok_eps;
    auto ok_job = resolver->submit(
        ok_ioc,
        "after-bad-alloc.invalid",
        "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint> eps) {
            ok_called = true;
            ok_ec = ec;
            ok_eps = std::move(eps);
        });
    ASSERT_NE(ok_job, nullptr);
    ok_ioc.run();
    EXPECT_TRUE(ok_called);
    EXPECT_FALSE(ok_ec);
    EXPECT_EQ(ok_eps.size(), 1U);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     SubmitRejectionPostFailurePropagatesCleanlyWithoutLeakingState) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;
    using QuantXCore::utils::detail::DnsResolverTestOptions;
    using QuantXCore::utils::detail::make_dns_resolver_service_for_test;

    std::mutex mu;
    std::condition_variable cv;
    bool release_blocker = false;
    std::promise<void> blocker_entered;
    auto blocker_entered_future = blocker_entered.get_future();
    std::atomic<bool> fail_post{false};

    DnsResolverTestOptions opts;
    opts.worker_count = 1;
    opts.max_queue_size = 1;
    opts.custom_resolve_fn = [&](const std::string& host,
                                 const std::string&,
                                 std::vector<tcp::endpoint>& out) {
        if (host == "blocker.invalid") {
            blocker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_blocker; });
        }
        out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
        return boost::system::error_code{};
    };
    opts.post_fn = [&](asio::io_context& ioc, std::function<void()> fn) {
        if (fail_post.load(std::memory_order_acquire)) {
            throw std::bad_alloc();
        }
        asio::post(ioc, std::move(fn));
    };

    auto resolver = make_dns_resolver_service_for_test(std::move(opts));

    asio::io_context blocker_ioc;
    auto blocker_job = resolver->submit(
        blocker_ioc,
        "blocker.invalid",
        "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(blocker_entered_future.wait_for(2s), std::future_status::ready);

    asio::io_context queued_ioc;
    bool queued_called = false;
    auto queued_job = resolver->submit(
        queued_ioc,
        "queued.invalid",
        "443",
        [&](boost::system::error_code, std::vector<tcp::endpoint>) { queued_called = true; });
    ASSERT_NE(queued_job, nullptr);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 1U);

    // 1. Queue-full rejection with throwing post_fn must propagate std::bad_alloc cleanly.
    fail_post.store(true, std::memory_order_release);
    asio::io_context full_rejected_ioc;
    EXPECT_THROW(
        (void)resolver->submit(
            full_rejected_ioc,
            "overflow.invalid",
            "443",
            [](boost::system::error_code, std::vector<tcp::endpoint>) {}),
        std::bad_alloc);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 1U);
    EXPECT_EQ(full_rejected_ioc.run(), 0U);

    // Service remains consistent and drains normally once post_fn stops failing.
    fail_post.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mu);
        release_blocker = true;
    }
    cv.notify_all();
    blocker_ioc.run();
    queued_ioc.run();
    EXPECT_TRUE(queued_called);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);

    // 2. Stopping rejection with throwing post_fn must propagate std::bad_alloc cleanly.
    resolver->shutdown();
    fail_post.store(true, std::memory_order_release);
    asio::io_context stopped_rejected_ioc;
    EXPECT_THROW(
        (void)resolver->submit(
            stopped_rejected_ioc,
            "stopped.invalid",
            "443",
            [](boost::system::error_code, std::vector<tcp::endpoint>) {}),
        std::bad_alloc);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
    EXPECT_EQ(stopped_rejected_ioc.run(), 0U);
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     NullCompletionCallbackDoesNotLeakWorkGuardOrThrowBadFunctionCall) {
    using QuantXCore::utils::DnsResolveJob;
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;
    using QuantXCore::utils::detail::DnsResolverTestOptions;
    using QuantXCore::utils::detail::make_dns_resolver_service_for_test;

    // 1. Direct DnsResolveJob::complete() with empty callback.
    {
        asio::io_context direct_ioc;
        auto direct_job =
            std::make_shared<DnsResolveJob>(direct_ioc, "direct.invalid", "443", nullptr);
        direct_job->complete({}, {});
        EXPECT_EQ(direct_ioc.run(), 0U);
    }

    std::atomic<int> post_fn_calls{0};
    std::mutex mu;
    std::condition_variable cv;
    bool release_blocker = false;
    std::promise<void> blocker_entered;
    auto blocker_entered_future = blocker_entered.get_future();

    DnsResolverTestOptions opts;
    opts.worker_count = 1;
    opts.max_queue_size = 1;
    opts.custom_resolve_fn = [&](const std::string& host,
                                 const std::string&,
                                 std::vector<tcp::endpoint>& out) {
        if (host == "blocker.invalid") {
            blocker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_blocker; });
        }
        out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
        return boost::system::error_code{};
    };
    opts.post_fn = [&](asio::io_context& ioc, std::function<void()> fn) {
        post_fn_calls.fetch_add(1, std::memory_order_acq_rel);
        asio::post(ioc, std::move(fn));
    };

    auto resolver = make_dns_resolver_service_for_test(std::move(opts));

    // 2. Accepted job normal completion with null callback.
    {
        asio::io_context normal_ioc;
        auto normal_job = resolver->submit(normal_ioc, "normal.invalid", "443", nullptr);
        ASSERT_NE(normal_job, nullptr);
        EXPECT_EQ(normal_ioc.run(), 0U);
    }

    // 3. Queue-full rejection and shutdown() abort with null callbacks.
    asio::io_context blocker_ioc;
    auto blocker_job = resolver->submit(blocker_ioc, "blocker.invalid", "443", nullptr);
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(blocker_entered_future.wait_for(2s), std::future_status::ready);

    asio::io_context queued_ioc;
    auto queued_job = resolver->submit(queued_ioc, "queued-abort.invalid", "443", nullptr);
    ASSERT_NE(queued_job, nullptr);
    EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 1U);

    asio::io_context full_ioc;
    auto full_job = resolver->submit(full_ioc, "overflow.invalid", "443", nullptr);
    EXPECT_EQ(full_job, nullptr);
    EXPECT_EQ(full_ioc.run(), 0U);

    std::thread shutdown_thread([&] { resolver->shutdown(); });
    ASSERT_TRUE(wait_for_condition(
        [&] { return dns_resolver_pending_queue_size_for_test(*resolver) == 0U; }));
    EXPECT_EQ(queued_ioc.run(), 0U);

    {
        std::lock_guard<std::mutex> lock(mu);
        release_blocker = true;
    }
    cv.notify_all();
    shutdown_thread.join();
    EXPECT_EQ(blocker_ioc.run(), 0U);

    // 4. Stopping rejection with null callback.
    asio::io_context stopped_ioc;
    auto stopped_job = resolver->submit(stopped_ioc, "stopped.invalid", "443", nullptr);
    EXPECT_EQ(stopped_job, nullptr);
    EXPECT_EQ(stopped_ioc.run(), 0U);

    EXPECT_EQ(post_fn_calls.load(std::memory_order_acquire), 0);
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     ThrowingResolveFnClearsPartialEndpointsBeforeComplete) {
    auto resolver = std::make_unique<DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [](const std::string&, const std::string&, std::vector<tcp::endpoint>& out)
            -> boost::system::error_code {
            out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
            throw std::runtime_error("simulated resolver failure");
        });

    asio::io_context ioc;
    int cb_count = 0;
    boost::system::error_code observed_ec;
    std::vector<tcp::endpoint> observed_endpoints;
    auto job = resolver->submit(
        ioc,
        "throwing-resolver.invalid",
        "443",
        [&](boost::system::error_code ec, std::vector<tcp::endpoint> endpoints) {
            ++cb_count;
            observed_ec = ec;
            observed_endpoints = std::move(endpoints);
        });
    ASSERT_NE(job, nullptr);

    ioc.run();
    EXPECT_EQ(cb_count, 1);
    EXPECT_EQ(observed_ec, boost::asio::error::fault);
    EXPECT_TRUE(observed_endpoints.empty());
}

TEST(DnsResolverServiceOwnershipAndExceptionSafetyTest,
     DuplicateCompleteAndConcurrentAbandonShutdownExactlyOnce) {
    using QuantXCore::utils::DnsResolveJob;
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    // 1. Direct duplicate complete() calls (sequential and concurrent) invoke callback once.
    {
        asio::io_context ioc;
        std::atomic<int> cb_count{0};
        auto job = std::make_shared<DnsResolveJob>(
            ioc,
            "dup-complete.invalid",
            "443",
            [&](boost::system::error_code, std::vector<tcp::endpoint>) {
                cb_count.fetch_add(1, std::memory_order_acq_rel);
            });

        std::thread t1([&] {
            job->complete({}, {tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443)});
        });
        std::thread t2([&] {
            job->complete(boost::asio::error::operation_aborted, {});
        });
        t1.join();
        t2.join();
        job->complete(boost::asio::error::fault, {});

        ioc.run();
        EXPECT_EQ(cb_count.load(std::memory_order_acquire), 1);
    }

    // 2. Concurrent abandon(), direct complete(), worker-initiated shutdown(), and external
    //    shutdown() guarantee at-most-once callback invocation and clean teardown.
    constexpr int kRounds = 16;
    constexpr int kJobsPerRound = 12;
    for (int round = 0; round < kRounds; ++round) {
        DnsResolverService* raw_resolver = nullptr;
        std::atomic<bool> worker_shutdown_triggered{false};

        auto resolver = std::make_unique<DnsResolverService>(
            /*worker_count=*/2,
            /*max_queue_size=*/kJobsPerRound,
            [&](const std::string& host,
                const std::string&,
                std::vector<tcp::endpoint>& out) {
                if (host == "trigger-shutdown.invalid" &&
                    !worker_shutdown_triggered.exchange(true, std::memory_order_acq_rel)) {
                    raw_resolver->shutdown();
                }
                out.push_back(tcp::endpoint(asio::ip::make_address("127.0.0.1"), 443));
                return boost::system::error_code{};
            });
        raw_resolver = resolver.get();

        std::vector<std::unique_ptr<asio::io_context>> iocs;
        std::vector<std::atomic<int>> cb_counts(kJobsPerRound);
        std::vector<std::shared_ptr<DnsResolveJob>> jobs;
        iocs.reserve(kJobsPerRound);
        jobs.reserve(kJobsPerRound);

        for (int j = 0; j < kJobsPerRound; ++j) {
            cb_counts[static_cast<std::size_t>(j)].store(0, std::memory_order_relaxed);
            iocs.push_back(std::make_unique<asio::io_context>());
            const std::string host =
                (j == 0) ? "trigger-shutdown.invalid"
                         : ("concurrent-" + std::to_string(j) + ".invalid");
            auto job = resolver->submit(
                *iocs.back(),
                host,
                "443",
                [&count = cb_counts[static_cast<std::size_t>(j)]](
                    boost::system::error_code, std::vector<tcp::endpoint>) {
                    count.fetch_add(1, std::memory_order_acq_rel);
                });
            jobs.push_back(std::move(job));
        }

        std::thread abandon_thread([&] {
            for (int j = 0; j < kJobsPerRound; ++j) {
                if (j % 2 == 0 && jobs[static_cast<std::size_t>(j)]) {
                    jobs[static_cast<std::size_t>(j)]->abandon();
                }
            }
        });
        std::thread complete_thread([&] {
            for (int j = 0; j < kJobsPerRound; ++j) {
                if (j % 3 == 0 && jobs[static_cast<std::size_t>(j)]) {
                    jobs[static_cast<std::size_t>(j)]->complete(
                        boost::asio::error::operation_aborted, {});
                }
            }
        });
        std::thread shutdown_thread([&] { resolver->shutdown(); });

        abandon_thread.join();
        complete_thread.join();
        shutdown_thread.join();

        for (int j = 0; j < kJobsPerRound; ++j) {
            iocs[static_cast<std::size_t>(j)]->run();
            EXPECT_LE(cb_counts[static_cast<std::size_t>(j)].load(std::memory_order_acquire), 1);
        }
        EXPECT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 0U);
    }
}

} // namespace
