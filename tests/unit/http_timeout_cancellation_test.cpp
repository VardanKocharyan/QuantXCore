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
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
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

    // Both queued requests must have completed promptly with NetworkError (operation_aborted)
    // WITHOUT waiting for their 5000ms dns_timeout and while the worker is still blocked.
    ASSERT_TRUE(rest_code.has_value());
    EXPECT_EQ(*rest_code, RestErrorCode::NetworkError);
    EXPECT_LT(rest_elapsed, 1000ms);

    ASSERT_TRUE(oms_code.has_value());
    EXPECT_EQ(*oms_code, OmsErrorCode::NetworkError);
    EXPECT_LT(oms_elapsed, 1000ms);

    in_flight_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu);
        release_worker = true;
    }
    cv.notify_all();
    shutdown_thread.join();
}

} // namespace
