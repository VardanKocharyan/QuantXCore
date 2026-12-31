#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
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

#include "QuantXCore/execution/BinanceOmsClient.hpp"

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
using tcp = asio::ip::tcp;
using namespace std::chrono_literals;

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
    if (!bio || ::PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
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

class LocalTlsOmsServer {
public:
    LocalTlsOmsServer(const TestCertKeyPair& leaf, std::string response_body)
        : ssl_ctx_(ssl::context::tls_server),
          acceptor_(ioc_, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)),
          response_body_(std::move(response_body)) {
        const std::string cert_pem = cert_to_pem(leaf.cert.get());
        const std::string key_pem = key_to_pem(leaf.key.get());
        ssl_ctx_.use_certificate_chain(asio::buffer(cert_pem));
        ssl_ctx_.use_private_key(asio::buffer(key_pem), ssl::context::pem);

        ::SSL_CTX_set_tlsext_servername_arg(ssl_ctx_.native_handle(), this);
        ::SSL_CTX_set_tlsext_servername_callback(ssl_ctx_.native_handle(), &LocalTlsOmsServer::on_sni);

        port_ = acceptor_.local_endpoint().port();
        thread_ = std::thread([this] { run(); });
    }

    ~LocalTlsOmsServer() { stop(); }

    LocalTlsOmsServer(const LocalTlsOmsServer&) = delete;
    LocalTlsOmsServer& operator=(const LocalTlsOmsServer&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    void stop() {
        if (stopped_.exchange(true)) {
            return;
        }
        asio::post(ioc_, [this] {
            boost::system::error_code ec;
            acceptor_.close(ec);
        });
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool wait_for_handshake_failure(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [this] { return handshake_failed_; });
    }

    [[nodiscard]] bool accepted_connection() const {
        std::lock_guard<std::mutex> lock(mu_);
        return accepted_connection_;
    }

    [[nodiscard]] bool http_request_received() const {
        std::lock_guard<std::mutex> lock(mu_);
        return http_request_received_;
    }

    [[nodiscard]] std::string observed_sni() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_sni_;
    }

    [[nodiscard]] std::string observed_host_header() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_host_header_;
    }

    [[nodiscard]] std::string observed_api_key() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_api_key_;
    }

    [[nodiscard]] std::string observed_target() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_target_;
    }

    [[nodiscard]] http::verb observed_method() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_method_;
    }

private:
    static int on_sni(SSL* ssl, int* /*ad*/, void* arg) {
        auto* self = static_cast<LocalTlsOmsServer*>(arg);
        const char* name = ::SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
        if (name != nullptr) {
            std::lock_guard<std::mutex> lock(self->mu_);
            self->observed_sni_ = name;
        }
        return SSL_TLSEXT_ERR_OK;
    }

    void run() {
        acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
            if (ec) {
                return;
            }
            handle_client(std::move(socket));
        });
        ioc_.run();
    }

    void handle_client(tcp::socket socket) {
        boost::system::error_code ec;

        {
            std::lock_guard<std::mutex> lock(mu_);
            accepted_connection_ = true;
        }

        beast::ssl_stream<beast::tcp_stream> stream(std::move(socket), ssl_ctx_);
        beast::get_lowest_layer(stream).expires_after(3s);

        stream.handshake(ssl::stream_base::server, ec);
        if (ec) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                handshake_failed_ = true;
            }
            cv_.notify_all();
            return;
        }

        beast::flat_buffer req_buf;
        http::request<http::string_body> req;
        http::read(stream, req_buf, req, ec);
        if (ec) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                handshake_failed_ = true;
            }
            cv_.notify_all();
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            http_request_received_ = true;
            observed_method_ = req.method();
            observed_target_ = std::string(req.target());
            observed_host_header_ = std::string(req[http::field::host]);
            if (const auto it = req.find("X-MBX-APIKEY"); it != req.end()) {
                observed_api_key_ = std::string(it->value());
            }
        }
        cv_.notify_all();

        http::response<http::string_body> res{http::status::ok, req.version()};
        res.set(http::field::content_type, "application/json");
        res.body() = response_body_;
        res.prepare_payload();

        http::write(stream, res, ec);
        stream.shutdown(ec);
    }

    asio::io_context ioc_;
    ssl::context ssl_ctx_;
    tcp::acceptor acceptor_;
    std::uint16_t port_{0};
    std::string response_body_;
    std::atomic<bool> stopped_{false};
    std::thread thread_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool accepted_connection_{false};
    bool handshake_failed_{false};
    bool http_request_received_{false};
    http::verb observed_method_{http::verb::unknown};
    std::string observed_sni_;
    std::string observed_host_header_;
    std::string observed_api_key_;
    std::string observed_target_;
};

class BinanceOmsClientTlsTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto unique_suffix =
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(std::random_device{}());
        temp_dir_ = std::filesystem::temp_directory_path() /
                    ("quantxcore_binance_oms_tls_test_" + unique_suffix);
        std::filesystem::create_directories(temp_dir_);

        trusted_ca_ = make_test_ca("QuantXCore OMS Test CA", 1);
        untrusted_ca_ = make_test_ca("QuantXCore OMS Other CA", 2);

        trusted_ca_pem_path_ = temp_dir_ / "trusted_ca.pem";
        untrusted_ca_pem_path_ = temp_dir_ / "untrusted_ca.pem";
        write_text_file(trusted_ca_pem_path_, cert_to_pem(trusted_ca_.cert.get()));
        write_text_file(untrusted_ca_pem_path_, cert_to_pem(untrusted_ca_.cert.get()));
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    static std::string sample_order_response() {
        return R"({"orderId":42,"clientOrderId":"cid-tls-42","status":"FILLED","executedQty":"0.25","cummulativeQuoteQty":"10750.50"})";
    }

    std::filesystem::path temp_dir_;
    TestCertKeyPair trusted_ca_;
    TestCertKeyPair untrusted_ca_;
    std::filesystem::path trusted_ca_pem_path_;
    std::filesystem::path untrusted_ca_pem_path_;
};

} // namespace

TEST_F(BinanceOmsClientTlsTest, HandshakeSucceedsWithTrustedCaAndMatchingHostname) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 301);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key", "test-api-secret", "api.binance.com", "443", std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);
    server.stop();

    EXPECT_TRUE(res.success);
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 42);
    EXPECT_EQ(res.client_order_id, "cid-tls-42");
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 10750.50);
    EXPECT_EQ(res.raw_response, sample_order_response());

    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_method(), http::verb::get);
    EXPECT_EQ(server.observed_sni(), "api.binance.com");
    EXPECT_EQ(server.observed_host_header(), "api.binance.com");
    EXPECT_EQ(server.observed_api_key(), "test-api-key");
    EXPECT_EQ(server.observed_target().rfind("/api/v3/order?symbol=BTCUSDT&orderId=42&timestamp=", 0), 0u);
}

TEST_F(BinanceOmsClientTlsTest, CustomEndpointHostnameUsesActualEndpointForSniAndVerification) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 302);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "testnet-key", "testnet-secret", "testnet.binance.vision", "443", std::move(override_opts));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::BUY;
    req.type = quantxcore::execution::OrderType::LIMIT;
    req.quantity = 0.25;
    req.price = 43000.0;
    req.time_in_force = quantxcore::execution::TimeInForce::GTC;

    const auto res = client->place_order(req);
    server.stop();

    EXPECT_TRUE(res.success);
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 42);
    EXPECT_EQ(res.client_order_id, "cid-tls-42");
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 10750.50);
    EXPECT_EQ(res.raw_response, sample_order_response());
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_method(), http::verb::post);
    EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_host_header(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_api_key(), "testnet-key");
}

TEST_F(BinanceOmsClientTlsTest, FuturesEndpointHostnameUsesActualEndpointForSniAndVerification) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 303);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "futures-key", "futures-secret", "fapi.binance.com", "443", std::move(override_opts));

    const auto res = client->cancel_order("BTCUSDT", 42);
    server.stop();

    EXPECT_TRUE(res.success);
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 42);
    EXPECT_EQ(res.client_order_id, "cid-tls-42");
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 10750.50);
    EXPECT_EQ(res.raw_response, sample_order_response());
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_method(), http::verb::delete_);
    EXPECT_EQ(server.observed_sni(), "fapi.binance.com");
    EXPECT_EQ(server.observed_host_header(), "fapi.binance.com");
}

TEST_F(BinanceOmsClientTlsTest, RejectsUntrustedCertificateWithSystemCaOnly) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 304);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = std::nullopt;
    override_opts.use_system_ca = true;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key", "test-api-secret", "api.binance.com", "443", std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, RejectsCertificateSignedByWrongCa) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 305);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = untrusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key", "test-api-secret", "api.binance.com", "443", std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, RejectsCertificateWithMismatchedHostname) {
    // Certificate is signed by the trusted CA, but for fapi.binance.com instead of api.binance.com.
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 306);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key", "test-api-secret", "api.binance.com", "443", std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_FALSE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "api.binance.com");
}

TEST_F(BinanceOmsClientTlsTest, RejectsInvalidConfiguredHostnameBeforeNetworkAccess) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 307);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    // Invalid configured hostname with whitespace must be rejected at construction time
    // before TLS context creation or any network activity.
    EXPECT_THROW(
        (void)quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test-api-key", "test-api-secret", "invalid host", "443", std::move(override_opts)),
        std::invalid_argument);
    server.stop();

    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, RejectsInvalidTlsServerHostOverrideBeforeNetworkAccess) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 3071);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.tls_server_host = "invalid host";
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    // Transport-level TLS rejection coverage via invalid tls_server_host override:
    // must fail closed in configure_client_tls_session() before network access.
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key", "test-api-secret", "api.binance.com", "443", std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);
    server.stop();

    EXPECT_FALSE(res.success);
    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::TlsError);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, RejectsEmptyTlsHostnameBeforeNetworkAccess) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 308);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.tls_server_host = "";
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key", "test-api-secret", "api.binance.com", "443", std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, IpLiteralEndpointOmitsSniAndVerifiesIpSan) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "127.0.0.1", "IP:127.0.0.1", 309);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key", "test-api-secret", "127.0.0.1", std::to_string(server.port()),
        std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);
    server.stop();

    EXPECT_TRUE(res.success);
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 42);
    EXPECT_EQ(res.client_order_id, "cid-tls-42");
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 10750.50);
    EXPECT_EQ(res.raw_response, sample_order_response());
    EXPECT_TRUE(server.http_request_received());
    EXPECT_TRUE(server.observed_sni().empty());
    const std::string expected_host_header =
        (server.port() == 443U) ? "127.0.0.1" : ("127.0.0.1:" + std::to_string(server.port()));
    EXPECT_EQ(server.observed_host_header(), expected_host_header);
}

TEST_F(BinanceOmsClientTlsTest, CustomNonDefaultPortAndBracketedIpv6FormatWireHostHeader) {
    // 1. Custom DNS host with non-443 port includes :port on the wire.
    {
        const auto leaf = make_test_leaf(
            trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 3091);
        LocalTlsOmsServer server(leaf, sample_order_response());

        quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test-api-key", "test-api-secret", "testnet.binance.vision", "8443",
            std::move(override_opts));

        const auto res = client->query_order("BTCUSDT", 42);
        server.stop();

        EXPECT_TRUE(res.success);
        EXPECT_TRUE(server.http_request_received());
        EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
        EXPECT_EQ(server.observed_host_header(), "testnet.binance.vision:8443");
    }

    // 2. Bracketed IPv6 on default port 443 omits :443, keeps brackets on wire, normalizes host.
    {
        const auto leaf = make_test_leaf(trusted_ca_, "::1", "IP:::1", 3092);
        LocalTlsOmsServer server(leaf, sample_order_response());

        quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test-api-key", "test-api-secret", "[::1]", "443", std::move(override_opts));
        EXPECT_EQ(client->resolved_endpoint(), (QuantXCore::config::Endpoint{"::1", "443"}));

        const auto res = client->query_order("BTCUSDT", 42);
        server.stop();

        EXPECT_TRUE(res.success);
        EXPECT_TRUE(server.http_request_received());
        EXPECT_TRUE(server.observed_sni().empty());
        EXPECT_EQ(server.observed_host_header(), "[::1]");
    }

    // 3. Bracketed IPv6 on non-443 port formats as [::1]:8443 on wire.
    {
        const auto leaf = make_test_leaf(trusted_ca_, "::1", "IP:::1", 3093);
        LocalTlsOmsServer server(leaf, sample_order_response());

        quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test-api-key", "test-api-secret", "[::1]", "8443", std::move(override_opts));
        EXPECT_EQ(client->resolved_endpoint(), (QuantXCore::config::Endpoint{"::1", "8443"}));

        const auto res = client->query_order("BTCUSDT", 42);
        server.stop();

        EXPECT_TRUE(res.success);
        EXPECT_TRUE(server.http_request_received());
        EXPECT_TRUE(server.observed_sni().empty());
        EXPECT_EQ(server.observed_host_header(), "[::1]:8443");
    }
}

TEST_F(BinanceOmsClientTlsTest, SpotTestnetConfigUsesTestnetHostForSniAndHostHeader) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 310);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", "spot-testnet-secret", config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"testnet.binance.vision", "443"}));

    const auto res = client->query_order("BTCUSDT", 42);
    server.stop();

    EXPECT_TRUE(res.success);
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 42);
    EXPECT_EQ(res.client_order_id, "cid-tls-42");
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 10750.50);
    EXPECT_EQ(res.raw_response, sample_order_response());
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_method(), http::verb::get);
    EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_host_header(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_api_key(), "spot-testnet-key");
    EXPECT_EQ(server.observed_target().rfind("/api/v3/order?symbol=BTCUSDT&orderId=42&timestamp=", 0), 0u);
}

TEST_F(BinanceOmsClientTlsTest, SpotProductionConfigUsesProductionHostForSniAndHostHeader) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 311);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::Production,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-prod-key", "spot-prod-secret", config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"api.binance.com", "443"}));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::BUY;
    req.type = quantxcore::execution::OrderType::LIMIT;
    req.quantity = 0.25;
    req.price = 43000.0;
    req.time_in_force = quantxcore::execution::TimeInForce::GTC;

    const auto res = client->place_order(req);
    server.stop();

    EXPECT_TRUE(res.success);
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 42);
    EXPECT_EQ(res.client_order_id, "cid-tls-42");
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.25);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 10750.50);
    EXPECT_EQ(res.raw_response, sample_order_response());
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_method(), http::verb::post);
    EXPECT_EQ(server.observed_sni(), "api.binance.com");
    EXPECT_EQ(server.observed_host_header(), "api.binance.com");
    EXPECT_EQ(server.observed_api_key(), "spot-prod-key");
}

// MD-07.5: Futures Testnet TradingConfig resolves endpoint metadata cleanly at construction,
// but all four OMS operations fail closed with OmsErrorCode::UnsupportedMarket before any
// signing, retry, TCP connect, TLS handshake, or HTTP request.
TEST_F(BinanceOmsClientTlsTest, FuturesTestnetConfigFailsClosedBeforeNetworkAccessForAllOmsOperations) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "demo-fapi.binance.com", "DNS:demo-fapi.binance.com", 312);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::UsdMFutures,
        QuantXCore::config::Environment::FuturesTestnet,
    };
    const std::string canary_key = "futures-testnet-canary-key";
    const std::string canary_secret = "futures-testnet-canary-secret";
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        canary_key, canary_secret, config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"demo-fapi.binance.com", "443"}));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::BUY;
    req.type = quantxcore::execution::OrderType::LIMIT;
    req.quantity = 0.25;
    req.price = 43000.0;
    req.time_in_force = quantxcore::execution::TimeInForce::GTC;

    const auto place_res = client->place_order(req);
    const auto cancel_res = client->cancel_order("BTCUSDT", 42);
    const auto query_res = client->query_order("BTCUSDT", 42);
    const auto balance_res = client->get_account_balance("USDT");
    server.stop();

    const auto verify_error = [&](const quantxcore::execution::OmsError& err) {
        EXPECT_EQ(err.code, quantxcore::execution::OmsErrorCode::UnsupportedMarket);
        EXPECT_EQ(err.field, "market_type");
        EXPECT_EQ(err.attempts, 0u);
        EXPECT_FALSE(err.http_status.has_value());
        EXPECT_FALSE(err.exchange_code.has_value());
        EXPECT_FALSE(err.http_category.has_value());
        EXPECT_FALSE(err.retry_after.has_value());
        EXPECT_FALSE(err.rate_limit.has_value());
        EXPECT_NE(err.message.find("UsdMFutures"), std::string::npos);
        EXPECT_EQ(err.message.find(canary_key), std::string::npos);
        EXPECT_EQ(err.message.find(canary_secret), std::string::npos);
    };

    const auto verify_order_response = [&](const quantxcore::execution::OrderResponse& res) {
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.order_id, 0);
        EXPECT_TRUE(res.status.empty());
        EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
        ASSERT_TRUE(res.error.has_value());
        verify_error(*res.error);
        EXPECT_EQ(res.raw_response, res.error->message);
    };

    verify_order_response(place_res);
    verify_order_response(cancel_res);
    verify_order_response(query_res);

    ASSERT_TRUE(balance_res.has_error());
    verify_error(balance_res.error());
    EXPECT_EQ(*place_res.error, balance_res.error());
    EXPECT_EQ(*cancel_res.error, balance_res.error());
    EXPECT_EQ(*query_res.error, balance_res.error());

    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

// MD-07.5: Futures Production TradingConfig resolves endpoint metadata cleanly at construction,
// but all four OMS operations fail closed with OmsErrorCode::UnsupportedMarket before any
// signing, retry, TCP connect, TLS handshake, or HTTP request.
TEST_F(BinanceOmsClientTlsTest, FuturesProductionConfigFailsClosedBeforeNetworkAccessForAllOmsOperations) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 313);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::UsdMFutures,
        QuantXCore::config::Environment::Production,
    };
    const std::string canary_key = "futures-prod-canary-key";
    const std::string canary_secret = "futures-prod-canary-secret";
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        canary_key, canary_secret, config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"fapi.binance.com", "443"}));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::SELL;
    req.type = quantxcore::execution::OrderType::MARKET;
    req.quantity = 0.1;

    const auto place_res = client->place_order(req);
    const auto cancel_res = client->cancel_order("BTCUSDT", 42);
    const auto query_res = client->query_order("BTCUSDT", 42);
    const auto balance_res = client->get_account_balance("USDT");
    server.stop();

    const auto verify_error = [&](const quantxcore::execution::OmsError& err) {
        EXPECT_EQ(err.code, quantxcore::execution::OmsErrorCode::UnsupportedMarket);
        EXPECT_EQ(err.field, "market_type");
        EXPECT_EQ(err.attempts, 0u);
        EXPECT_FALSE(err.http_status.has_value());
        EXPECT_FALSE(err.exchange_code.has_value());
        EXPECT_FALSE(err.http_category.has_value());
        EXPECT_FALSE(err.retry_after.has_value());
        EXPECT_FALSE(err.rate_limit.has_value());
        EXPECT_NE(err.message.find("UsdMFutures"), std::string::npos);
        EXPECT_EQ(err.message.find(canary_key), std::string::npos);
        EXPECT_EQ(err.message.find(canary_secret), std::string::npos);
    };

    for (const auto& res : {place_res, cancel_res, query_res}) {
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.order_id, 0);
        ASSERT_TRUE(res.error.has_value());
        verify_error(*res.error);
        EXPECT_EQ(res.raw_response, res.error->message);
    }

    ASSERT_TRUE(balance_res.has_error());
    verify_error(balance_res.error());
    EXPECT_EQ(*place_res.error, balance_res.error());
    EXPECT_EQ(*cancel_res.error, balance_res.error());
    EXPECT_EQ(*query_res.error, balance_res.error());

    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, InvalidTradingConfigThrowsBeforeTlsInitOrConnection) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 314);
    LocalTlsOmsServer server(leaf, sample_order_response());

    // Nonexistent CA bundle would fail TLS context initialization with boost::system::system_error
    // if TLS setup ran before configuration validation.
    const std::filesystem::path nonexistent_ca_path = temp_dir_ / "nonexistent_ca.pem";

    struct InvalidCase {
        QuantXCore::config::TradingConfig config;
        std::string_view expected_diagnostic_substring;
    };

    const std::array<InvalidCase, 7> invalid_cases = {{
        {{QuantXCore::config::MarketType::Spot, QuantXCore::config::Environment::FuturesTestnet},
         "Incompatible"},
        {{QuantXCore::config::MarketType::UsdMFutures, QuantXCore::config::Environment::SpotTestnet},
         "Incompatible"},
        {{static_cast<QuantXCore::config::MarketType>(-1),
          QuantXCore::config::Environment::Production},
         "MarketType"},
        {{static_cast<QuantXCore::config::MarketType>(99),
          QuantXCore::config::Environment::SpotTestnet},
         "MarketType"},
        {{QuantXCore::config::MarketType::Spot,
          static_cast<QuantXCore::config::Environment>(-1)},
         "Environment"},
        {{QuantXCore::config::MarketType::UsdMFutures,
          static_cast<QuantXCore::config::Environment>(99)},
         "Environment"},
        {{static_cast<QuantXCore::config::MarketType>(-1),
          static_cast<QuantXCore::config::Environment>(-1)},
         "MarketType"},
    }};

    for (const auto& entry : invalid_cases) {
        quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = nonexistent_ca_path;
        override_opts.use_system_ca = false;

        try {
            (void)quantxcore::execution::detail::make_binance_oms_client_for_test(
                "test-api-key", "test-api-secret", entry.config, std::move(override_opts));
            FAIL() << "Expected std::invalid_argument before TLS initialization.";
        } catch (const std::invalid_argument& ex) {
            EXPECT_NE(std::string_view(ex.what()).find(entry.expected_diagnostic_substring),
                      std::string_view::npos)
                << "Unexpected diagnostic: " << ex.what();
        }
    }

    server.stop();
    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, RejectsProductionCertificateWhenConfiguredForSpotTestnet) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 315);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", "spot-testnet-secret", config, std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_FALSE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
}

TEST_F(BinanceOmsClientTlsTest, FuturesTestnetConfigFailsClosedBeforeTlsHandshakeEvenWithMismatchedCertificate) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 316);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::UsdMFutures,
        QuantXCore::config::Environment::FuturesTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "futures-testnet-key", "futures-testnet-secret", config, std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::UnsupportedMarket);
    EXPECT_EQ(res.error->field, "market_type");
    EXPECT_EQ(res.error->attempts, 0u);
    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, CustomHostFuturesTestnetRejectsProductionCertificate) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 317);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "futures-testnet-key", "futures-testnet-secret", "demo-fapi.binance.com", "443",
        std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 42);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::TlsError);
    EXPECT_FALSE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "demo-fapi.binance.com");
}

namespace {

struct ScriptedTlsOrderReply {
    http::status status{http::status::ok};
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

class ScriptedMultiReplyTlsOmsServer {
public:
    ScriptedMultiReplyTlsOmsServer(const TestCertKeyPair& leaf,
                                   std::vector<ScriptedTlsOrderReply> replies)
        : ssl_ctx_(ssl::context::tls_server),
          acceptor_(ioc_, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)),
          replies_(replies.begin(), replies.end()) {
        const std::string cert_pem = cert_to_pem(leaf.cert.get());
        const std::string key_pem = key_to_pem(leaf.key.get());
        ssl_ctx_.use_certificate_chain(asio::buffer(cert_pem));
        ssl_ctx_.use_private_key(asio::buffer(key_pem), ssl::context::pem);

        port_ = acceptor_.local_endpoint().port();
        thread_ = std::thread([this] { run(); });
    }

    ~ScriptedMultiReplyTlsOmsServer() { stop(); }

    ScriptedMultiReplyTlsOmsServer(const ScriptedMultiReplyTlsOmsServer&) = delete;
    ScriptedMultiReplyTlsOmsServer& operator=(const ScriptedMultiReplyTlsOmsServer&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    void stop() {
        if (stopped_.exchange(true)) {
            return;
        }
        asio::post(ioc_, [this] {
            boost::system::error_code ec;
            acceptor_.close(ec);
        });
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    [[nodiscard]] std::size_t request_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return request_count_;
    }

private:
    void run() {
        start_accept();
        ioc_.run();
    }

    void start_accept() {
        acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
            if (ec) {
                return;
            }
            handle_client(std::move(socket));
            if (!stopped_.load()) {
                start_accept();
            }
        });
    }

    void handle_client(tcp::socket socket) {
        boost::system::error_code ec;
        beast::ssl_stream<beast::tcp_stream> stream(std::move(socket), ssl_ctx_);
        beast::get_lowest_layer(stream).expires_after(3s);

        stream.handshake(ssl::stream_base::server, ec);
        if (ec) {
            return;
        }

        beast::flat_buffer req_buf;
        http::request<http::string_body> req;
        http::read(stream, req_buf, req, ec);
        if (ec) {
            return;
        }

        ScriptedTlsOrderReply reply;
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++request_count_;
            if (!replies_.empty()) {
                reply = replies_.front();
                if (replies_.size() > 1) {
                    replies_.pop_front();
                }
            } else {
                reply.status = http::status::internal_server_error;
                reply.body = R"({"code":-1000,"msg":"No scripted reply"})";
            }
        }

        http::response<http::string_body> res{reply.status, req.version()};
        res.set(http::field::content_type, "application/json");
        for (const auto& [name, value] : reply.headers) {
            res.set(name, value);
        }
        res.body() = reply.body;
        res.prepare_payload();

        http::write(stream, res, ec);
        stream.shutdown(ec);
    }

    asio::io_context ioc_;
    ssl::context ssl_ctx_;
    tcp::acceptor acceptor_;
    std::uint16_t port_{0};
    std::atomic<bool> stopped_{false};
    std::thread thread_;

    mutable std::mutex mu_;
    std::deque<ScriptedTlsOrderReply> replies_;
    std::size_t request_count_{0};
};

} // namespace

TEST_F(BinanceOmsClientTlsTest, PlaceOrderHttp200ParseFailureIsAtomicAndPreservesRawAndMetadata) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 318);
    const std::string bad_body =
        R"({"orderId":501,"status":"FILLED","executedQty":"0.5","clientOrderId":"cid-501"})";
    ScriptedMultiReplyTlsOmsServer server(
        leaf,
        {ScriptedTlsOrderReply{
            http::status::ok,
            bad_body,
            {{"X-MBX-USED-WEIGHT-1M", "42"}, {"X-MBX-ORDER-COUNT-10S", "3"}},
        }});

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", "spot-testnet-secret", config, std::move(override_opts));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::BUY;
    req.type = quantxcore::execution::OrderType::LIMIT;
    req.quantity = 0.5;
    req.price = 43000.0;
    req.time_in_force = quantxcore::execution::TimeInForce::GTC;

    const auto res = client->place_order(req);
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_TRUE(res.client_order_id.empty());
    EXPECT_TRUE(res.status.empty());
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 0.0);
    EXPECT_EQ(res.raw_response, bad_body);

    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::SchemaError);
    EXPECT_EQ(res.error->field, "cummulativeQuoteQty");
    EXPECT_EQ(res.error->attempts, 1u);
    EXPECT_FALSE(res.error->http_status.has_value());
    EXPECT_FALSE(res.error->exchange_code.has_value());
    EXPECT_FALSE(res.error->http_category.has_value());
    EXPECT_FALSE(res.error->retry_after.has_value());
    ASSERT_TRUE(res.error->rate_limit.has_value());
    EXPECT_EQ(res.error->rate_limit->used_weight_1m, 42u);
    EXPECT_EQ(res.error->rate_limit->order_count_10s, 3u);
    EXPECT_EQ(server.request_count(), 1u);
}

TEST_F(BinanceOmsClientTlsTest, CancelOrderHttp200MalformedJsonPreservesRawAndMetadata) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 319);
    const std::string bad_body = R"({"orderId":502,"status":"CANCELED")";
    ScriptedMultiReplyTlsOmsServer server(
        leaf,
        {ScriptedTlsOrderReply{
            http::status::ok,
            bad_body,
            {{"X-MBX-USED-WEIGHT-1M", "17"}},
        }});

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", "spot-testnet-secret", config, std::move(override_opts));

    const auto res = client->cancel_order("BTCUSDT", 502);
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_TRUE(res.client_order_id.empty());
    EXPECT_TRUE(res.status.empty());
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 0.0);
    EXPECT_EQ(res.raw_response, bad_body);

    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::JsonParseError);
    EXPECT_FALSE(res.error->field.has_value());
    EXPECT_EQ(res.error->attempts, 1u);
    EXPECT_FALSE(res.error->http_status.has_value());
    EXPECT_FALSE(res.error->exchange_code.has_value());
    EXPECT_FALSE(res.error->http_category.has_value());
    EXPECT_FALSE(res.error->retry_after.has_value());
    ASSERT_TRUE(res.error->rate_limit.has_value());
    EXPECT_EQ(res.error->rate_limit->used_weight_1m, 17u);
    EXPECT_EQ(server.request_count(), 1u);
}

TEST_F(BinanceOmsClientTlsTest, QueryOrderRetryAttachesAttemptsAndRateLimitToParseFailure) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 320);
    const std::string bad_body =
        R"({"orderId":503,"clientOrderId":"cid-503","status":"FILLED","executedQty":"0.25","cummulativeQuoteQty":"-1.0"})";
    ScriptedMultiReplyTlsOmsServer server(
        leaf,
        {
            ScriptedTlsOrderReply{
                http::status::service_unavailable,
                R"({"code":-1001,"msg":"Temporary overload"})",
                {{"X-MBX-USED-WEIGHT-1M", "10"}},
            },
            ScriptedTlsOrderReply{
                http::status::ok,
                bad_body,
                {{"X-MBX-USED-WEIGHT-1M", "99"}, {"X-MBX-ORDER-COUNT-10S", "5"}},
            },
        });

    QuantXCore::utils::HttpRetryPolicy retry_policy;
    retry_policy.max_retries = 2;
    retry_policy.base_backoff = 1ms;
    retry_policy.max_backoff = 5ms;
    retry_policy.jitter_ratio = 0.0;

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;
    override_opts.retry_policy = retry_policy;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", "spot-testnet-secret", config, std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 503);
    server.stop();

    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.order_id, 0);
    EXPECT_TRUE(res.client_order_id.empty());
    EXPECT_TRUE(res.status.empty());
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.0);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 0.0);
    EXPECT_EQ(res.raw_response, bad_body);

    ASSERT_TRUE(res.error.has_value());
    EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::ValidationError);
    EXPECT_EQ(res.error->field, "cummulativeQuoteQty");
    EXPECT_EQ(res.error->attempts, 2u);
    EXPECT_FALSE(res.error->http_status.has_value());
    EXPECT_FALSE(res.error->exchange_code.has_value());
    EXPECT_FALSE(res.error->http_category.has_value());
    EXPECT_FALSE(res.error->retry_after.has_value());
    ASSERT_TRUE(res.error->rate_limit.has_value());
    EXPECT_EQ(res.error->rate_limit->used_weight_1m, 99u);
    EXPECT_EQ(res.error->rate_limit->order_count_10s, 5u);
    EXPECT_EQ(server.request_count(), 2u);
}

TEST_F(BinanceOmsClientTlsTest, QueryOrderRetrySucceedsWithFullParsedFieldsAndVerbatimRaw) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 321);
    const std::string good_body =
        R"({"orderId":504,"clientOrderId":"cid-504","status":"FILLED","executedQty":"0.75","cummulativeQuoteQty":"32250.00"})";
    ScriptedMultiReplyTlsOmsServer server(
        leaf,
        {
            ScriptedTlsOrderReply{
                http::status::service_unavailable,
                R"({"code":-1001,"msg":"Temporary overload"})",
                {},
            },
            ScriptedTlsOrderReply{
                http::status::ok,
                good_body,
                {{"X-MBX-USED-WEIGHT-1M", "12"}},
            },
        });

    QuantXCore::utils::HttpRetryPolicy retry_policy;
    retry_policy.max_retries = 2;
    retry_policy.base_backoff = 1ms;
    retry_policy.max_backoff = 5ms;
    retry_policy.jitter_ratio = 0.0;

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;
    override_opts.retry_policy = retry_policy;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", "spot-testnet-secret", config, std::move(override_opts));

    const auto res = client->query_order("BTCUSDT", 504);
    server.stop();

    EXPECT_TRUE(res.success);
    EXPECT_FALSE(res.error.has_value());
    EXPECT_EQ(res.order_id, 504);
    EXPECT_EQ(res.client_order_id, "cid-504");
    EXPECT_EQ(res.status, "FILLED");
    EXPECT_DOUBLE_EQ(res.executed_qty, 0.75);
    EXPECT_DOUBLE_EQ(res.cumulative_quote_qty, 32250.00);
    EXPECT_EQ(res.raw_response, good_body);
    EXPECT_EQ(server.request_count(), 2u);
}

TEST_F(BinanceOmsClientTlsTest, InvalidOmsRequestsFailClosedBeforeNetworkAccess) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 322);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", "spot-testnet-secret", config, std::move(override_opts));

    quantxcore::execution::OrderRequest bad_req;
    bad_req.symbol = "BTCUSDT";
    bad_req.side = quantxcore::execution::OrderSide::BUY;
    bad_req.type = quantxcore::execution::OrderType::LIMIT;
    bad_req.quantity = 0.1 + 0.2;  // 17 fractional digits -> must fail closed, no rounding
    bad_req.price = 43000.0;
    bad_req.time_in_force = quantxcore::execution::TimeInForce::GTC;

    const auto place_res = client->place_order(bad_req);
    const auto cancel_res = client->cancel_order("BTCUSDT", 0);
    const auto query_res = client->query_order("BTCUSDT&orderId=99", 42);
    server.stop();

    ASSERT_TRUE(place_res.error.has_value());
    EXPECT_EQ(place_res.error->code, quantxcore::execution::OmsErrorCode::ValidationError);
    EXPECT_EQ(place_res.error->field, "quantity");
    EXPECT_EQ(place_res.error->attempts, 0u);

    ASSERT_TRUE(cancel_res.error.has_value());
    EXPECT_EQ(cancel_res.error->code, quantxcore::execution::OmsErrorCode::ValidationError);
    EXPECT_EQ(cancel_res.error->field, "order_id");
    EXPECT_EQ(cancel_res.error->attempts, 0u);

    ASSERT_TRUE(query_res.error.has_value());
    EXPECT_EQ(query_res.error->code, quantxcore::execution::OmsErrorCode::ValidationError);
    EXPECT_EQ(query_res.error->field, "symbol");
    EXPECT_EQ(query_res.error->attempts, 0u);

    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, PlaceOrderSerializesExactDecimalsAndValidHmacSignature) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 323);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const std::string api_secret = "spot-testnet-secret-verify";
    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", api_secret, config, std::move(override_opts));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::SELL;
    req.type = quantxcore::execution::OrderType::LIMIT;
    req.quantity = 0.00000001;        // 1e-8 minimum boundary (previously truncated to 0!)
    req.price = 43000.12345678;       // 8 fractional digits (previously rounded to 2!)
    req.time_in_force = quantxcore::execution::TimeInForce::IOC;
    req.client_order_id = "qxc-exact_01.a";

    const auto res = client->place_order(req);
    server.stop();

    ASSERT_TRUE(res.success);
    ASSERT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_method(), http::verb::post);

    const std::string target = server.observed_target();
    const std::string expected_prefix =
        "/api/v3/order?symbol=BTCUSDT&side=SELL&type=LIMIT&quantity=0.00000001"
        "&price=43000.12345678&timeInForce=IOC&newClientOrderId=qxc-exact_01.a&timestamp=";
    ASSERT_EQ(target.rfind(expected_prefix, 0), 0u) << "Actual target: " << target;

    const std::size_t q_pos = target.find('?');
    const std::size_t sig_pos = target.find("&signature=");
    ASSERT_NE(q_pos, std::string::npos);
    ASSERT_NE(sig_pos, std::string::npos);

    const std::string signed_query = target.substr(q_pos + 1, sig_pos - (q_pos + 1));
    const std::string wire_signature = target.substr(sig_pos + std::string_view("&signature=").size());
    EXPECT_EQ(wire_signature,
              quantxcore::execution::BinanceOmsClient::hmac_sha256(api_secret, signed_query));
}

TEST_F(BinanceOmsClientTlsTest, PlaceMarketOrderSupports1e31QuantityAndOmitsPriceAndTimeInForce) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 324);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const std::string api_secret = "spot-testnet-market-secret";
    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "spot-testnet-key", api_secret, config, std::move(override_opts));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::BUY;
    req.type = quantxcore::execution::OrderType::MARKET;
    req.quantity = 1e31;  // 32-char upper boundary (above 2^53)
    req.price = 0.0;

    const auto res = client->place_order(req);
    server.stop();

    ASSERT_TRUE(res.success);
    ASSERT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_method(), http::verb::post);

    const auto expected_qty = quantxcore::execution::format_exact_decimal_ascii(1e31);
    ASSERT_TRUE(expected_qty.has_value());
    EXPECT_LE(expected_qty->size(), 32u);

    const std::string target = server.observed_target();
    const std::string expected_prefix =
        "/api/v3/order?symbol=BTCUSDT&side=BUY&type=MARKET&quantity=" + *expected_qty + "&timestamp=";
    ASSERT_EQ(target.rfind(expected_prefix, 0), 0u) << "Actual target: " << target;
    EXPECT_EQ(target.find("&price="), std::string::npos);
    EXPECT_EQ(target.find("&timeInForce="), std::string::npos);

    const std::size_t q_pos = target.find('?');
    const std::size_t sig_pos = target.find("&signature=");
    ASSERT_NE(q_pos, std::string::npos);
    ASSERT_NE(sig_pos, std::string::npos);

    const std::string signed_query = target.substr(q_pos + 1, sig_pos - (q_pos + 1));
    const std::string wire_signature = target.substr(sig_pos + std::string_view("&signature=").size());
    EXPECT_EQ(wire_signature,
              quantxcore::execution::BinanceOmsClient::hmac_sha256(api_secret, signed_query));
}

TEST_F(BinanceOmsClientTlsTest, InvalidApiKeyHeaderInjectionFailsClosedBeforeNetworkAccess) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 325);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const std::string injected_key = "canary-key\r\nX-Injected: evil";
    const std::string secret_canary = "canary-secret-no-leak";
    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        injected_key, secret_canary, config, std::move(override_opts));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::BUY;
    req.type = quantxcore::execution::OrderType::LIMIT;
    req.quantity = 0.25;
    req.price = 43000.0;
    req.time_in_force = quantxcore::execution::TimeInForce::GTC;

    const auto place_res = client->place_order(req);
    const auto cancel_res = client->cancel_order("BTCUSDT", 42);
    const auto query_res = client->query_order("BTCUSDT", 42);
    const auto balance_res = client->get_account_balance("USDT");
    server.stop();

    for (const auto& res : {place_res, cancel_res, query_res}) {
        EXPECT_FALSE(res.success);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::ValidationError);
        EXPECT_EQ(res.error->field, "api_key");
        EXPECT_EQ(res.error->attempts, 0u);
        EXPECT_EQ(res.error->message.find("canary-key"), std::string::npos);
        EXPECT_EQ(res.error->message.find(secret_canary), std::string::npos);
    }

    ASSERT_TRUE(balance_res.has_error());
    EXPECT_EQ(balance_res.error().code, quantxcore::execution::OmsErrorCode::ValidationError);
    EXPECT_EQ(balance_res.error().field, "api_key");
    EXPECT_EQ(balance_res.error().attempts, 0u);
    EXPECT_EQ(balance_res.error().message.find("canary-key"), std::string::npos);
    EXPECT_EQ(balance_res.error().message.find(secret_canary), std::string::npos);

    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceOmsClientTlsTest, HmacFailureFailsClosedAndNeverSendsEmptySignature) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 326);
    LocalTlsOmsServer server(leaf, sample_order_response());

    quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;
    override_opts.force_hmac_failure = true;

    const std::string key_canary = "hmac-fail-key-canary";
    const std::string secret_canary = "hmac-fail-secret-canary";
    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        key_canary, secret_canary, config, std::move(override_opts));

    quantxcore::execution::OrderRequest req;
    req.symbol = "BTCUSDT";
    req.side = quantxcore::execution::OrderSide::BUY;
    req.type = quantxcore::execution::OrderType::LIMIT;
    req.quantity = 0.25;
    req.price = 43000.0;
    req.time_in_force = quantxcore::execution::TimeInForce::GTC;

    const auto place_res = client->place_order(req);
    const auto cancel_res = client->cancel_order("BTCUSDT", 42);
    const auto query_res = client->query_order("BTCUSDT", 42);
    const auto balance_res = client->get_account_balance("USDT");
    server.stop();

    for (const auto& res : {place_res, cancel_res, query_res}) {
        EXPECT_FALSE(res.success);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, quantxcore::execution::OmsErrorCode::ValidationError);
        EXPECT_EQ(res.error->field, "signature");
        EXPECT_EQ(res.error->attempts, 0u);
        EXPECT_EQ(res.error->message.find(key_canary), std::string::npos);
        EXPECT_EQ(res.error->message.find(secret_canary), std::string::npos);
    }

    ASSERT_TRUE(balance_res.has_error());
    EXPECT_EQ(balance_res.error().code, quantxcore::execution::OmsErrorCode::ValidationError);
    EXPECT_EQ(balance_res.error().field, "signature");
    EXPECT_EQ(balance_res.error().attempts, 0u);
    EXPECT_EQ(balance_res.error().message.find(key_canary), std::string::npos);
    EXPECT_EQ(balance_res.error().message.find(secret_canary), std::string::npos);

    EXPECT_FALSE(server.http_request_received());
}
