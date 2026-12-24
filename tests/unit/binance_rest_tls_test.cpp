#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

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

#include "QuantXCore/data/BinanceRestClient.hpp"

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

class LocalTlsHttpServer {
public:
    LocalTlsHttpServer(const TestCertKeyPair& leaf,
                       std::string response_body,
                       http::status response_status = http::status::ok)
        : ssl_ctx_(ssl::context::tls_server),
          acceptor_(ioc_, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)),
          response_body_(std::move(response_body)),
          response_status_(response_status) {
        const std::string cert_pem = cert_to_pem(leaf.cert.get());
        const std::string key_pem = key_to_pem(leaf.key.get());
        ssl_ctx_.use_certificate_chain(asio::buffer(cert_pem));
        ssl_ctx_.use_private_key(asio::buffer(key_pem), ssl::context::pem);

        ::SSL_CTX_set_tlsext_servername_arg(ssl_ctx_.native_handle(), this);
        ::SSL_CTX_set_tlsext_servername_callback(ssl_ctx_.native_handle(), &LocalTlsHttpServer::on_sni);

        port_ = acceptor_.local_endpoint().port();
        thread_ = std::thread([this] { run(); });
    }

    ~LocalTlsHttpServer() { stop(); }

    LocalTlsHttpServer(const LocalTlsHttpServer&) = delete;
    LocalTlsHttpServer& operator=(const LocalTlsHttpServer&) = delete;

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

    [[nodiscard]] std::string observed_target() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_target_;
    }

private:
    static int on_sni(SSL* ssl, int* /*ad*/, void* arg) {
        auto* self = static_cast<LocalTlsHttpServer*>(arg);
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
            observed_target_ = std::string(req.target());
            observed_host_header_ = std::string(req[http::field::host]);
        }
        cv_.notify_all();

        http::response<http::string_body> res{response_status_, req.version()};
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
    http::status response_status_{http::status::ok};
    std::atomic<bool> stopped_{false};
    std::thread thread_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool accepted_connection_{false};
    bool handshake_failed_{false};
    bool http_request_received_{false};
    std::string observed_sni_;
    std::string observed_host_header_;
    std::string observed_target_;
};

class BinanceRestClientTlsTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto unique_suffix =
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(std::random_device{}());
        temp_dir_ = std::filesystem::temp_directory_path() /
                    ("quantxcore_binance_rest_tls_test_" + unique_suffix);
        std::filesystem::create_directories(temp_dir_);

        trusted_ca_ = make_test_ca("QuantXCore REST Test CA", 1);
        untrusted_ca_ = make_test_ca("QuantXCore REST Other CA", 2);

        trusted_ca_pem_path_ = temp_dir_ / "trusted_ca.pem";
        untrusted_ca_pem_path_ = temp_dir_ / "untrusted_ca.pem";
        write_text_file(trusted_ca_pem_path_, cert_to_pem(trusted_ca_.cert.get()));
        write_text_file(untrusted_ca_pem_path_, cert_to_pem(untrusted_ca_.cert.get()));
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    static std::string sample_depth_response() {
        return R"({"lastUpdateId":123456,"bids":[["43000.50","1.25"],["42999.00","2.00"]],"asks":[["43001.00","0.75"],["43002.25","3.50"]]})";
    }

    std::filesystem::path temp_dir_;
    TestCertKeyPair trusted_ca_;
    TestCertKeyPair untrusted_ca_;
    std::filesystem::path trusted_ca_pem_path_;
    std::filesystem::path untrusted_ca_pem_path_;
};

} // namespace

TEST_F(BinanceRestClientTlsTest, HandshakeSucceedsWithTrustedCaAndMatchingHostname) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 201);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    const auto& snapshot = result.value();
    EXPECT_EQ(snapshot.last_update_id, 123456u);
    EXPECT_EQ(snapshot.symbol, "BTCUSDT");
    EXPECT_TRUE(snapshot.received_time_ms.has_value());
    EXPECT_FALSE(snapshot.event_time_ms.has_value());
    EXPECT_FALSE(snapshot.transaction_time_ms.has_value());
    ASSERT_EQ(snapshot.bids.size(), 2u);
    EXPECT_DOUBLE_EQ(snapshot.bids[0].price, 43000.50);
    EXPECT_DOUBLE_EQ(snapshot.bids[0].quantity, 1.25);
    ASSERT_EQ(snapshot.asks.size(), 2u);
    EXPECT_DOUBLE_EQ(snapshot.asks[0].price, 43001.00);
    EXPECT_DOUBLE_EQ(snapshot.asks[0].quantity, 0.75);

    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "api.binance.com");
    EXPECT_EQ(server.observed_host_header(), "api.binance.com");
    EXPECT_EQ(server.observed_target(), "/api/v3/depth?symbol=BTCUSDT&limit=5");
}

TEST_F(BinanceRestClientTlsTest, CustomEndpointHostnameUsesActualEndpointForSniAndVerification) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 202);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "testnet.binance.vision", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 10);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    EXPECT_EQ(result.value().last_update_id, 123456u);
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_host_header(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_target(), "/api/v3/depth?symbol=BTCUSDT&limit=10");
}

TEST_F(BinanceRestClientTlsTest, RejectsUntrustedCertificateWithSystemCaOnly) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 203);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = std::nullopt;
    override_opts.use_system_ca = true;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::TlsError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceRestClientTlsTest, RejectsCertificateSignedByWrongCa) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 204);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = untrusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::TlsError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceRestClientTlsTest, RejectsCertificateWithMismatchedHostname) {
    // Certificate is signed by the trusted CA, but for fapi.binance.com instead of api.binance.com.
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 205);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::TlsError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_FALSE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "api.binance.com");
}

TEST_F(BinanceRestClientTlsTest, FailsClosedWhenTlsHostnameIsInvalid) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 206);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.tls_server_host = "";
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::TlsError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_FALSE(server.accepted_connection());
    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceRestClientTlsTest, IpLiteralEndpointOmitsSniAndVerifiesIpSan) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "127.0.0.1", "IP:127.0.0.1", 207);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "127.0.0.1", std::to_string(server.port()), std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    EXPECT_EQ(result.value().last_update_id, 123456u);
    EXPECT_TRUE(server.http_request_received());
    EXPECT_TRUE(server.observed_sni().empty());
    const std::string expected_host_header =
        (server.port() == 443U) ? "127.0.0.1" : ("127.0.0.1:" + std::to_string(server.port()));
    EXPECT_EQ(server.observed_host_header(), expected_host_header);
}

TEST_F(BinanceRestClientTlsTest, CustomNonDefaultPortAndBracketedIpv6FormatWireHostHeader) {
    // 1. Custom DNS host with non-443 port includes :port on the wire.
    {
        const auto leaf = make_test_leaf(
            trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 2071);
        LocalTlsHttpServer server(leaf, sample_depth_response());

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "testnet.binance.vision", "8443", std::move(override_opts));

        const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
        server.stop();

        ASSERT_TRUE(result.ok()) << result.error().message;
        EXPECT_TRUE(server.http_request_received());
        EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
        EXPECT_EQ(server.observed_host_header(), "testnet.binance.vision:8443");
    }

    // 2. Bracketed IPv6 on default port 443 omits :443, keeps brackets on wire, normalizes host.
    {
        const auto leaf = make_test_leaf(trusted_ca_, "::1", "IP:::1", 2072);
        LocalTlsHttpServer server(leaf, sample_depth_response());

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "[::1]", "443", std::move(override_opts));
        EXPECT_EQ(client->resolved_endpoint(), (QuantXCore::config::Endpoint{"::1", "443"}));

        const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
        server.stop();

        ASSERT_TRUE(result.ok()) << result.error().message;
        EXPECT_TRUE(server.http_request_received());
        EXPECT_TRUE(server.observed_sni().empty());
        EXPECT_EQ(server.observed_host_header(), "[::1]");
    }

    // 3. Bracketed IPv6 on non-443 port formats as [::1]:8443 on wire.
    {
        const auto leaf = make_test_leaf(trusted_ca_, "::1", "IP:::1", 2073);
        LocalTlsHttpServer server(leaf, sample_depth_response());

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "[::1]", "8443", std::move(override_opts));
        EXPECT_EQ(client->resolved_endpoint(), (QuantXCore::config::Endpoint{"::1", "8443"}));

        const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
        server.stop();

        ASSERT_TRUE(result.ok()) << result.error().message;
        EXPECT_TRUE(server.http_request_received());
        EXPECT_TRUE(server.observed_sni().empty());
        EXPECT_EQ(server.observed_host_header(), "[::1]:8443");
    }
}

TEST(BinanceRestClientEndpointConfigTest, DefaultConfigResolvesToSpotTestnet) {
    const quantxcore::data::BinanceRestClient client;

    ASSERT_TRUE(client.trading_config().has_value());
    EXPECT_EQ(client.trading_config()->market_type, QuantXCore::config::MarketType::Spot);
    EXPECT_EQ(client.trading_config()->environment, QuantXCore::config::Environment::SpotTestnet);
    EXPECT_EQ(client.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"testnet.binance.vision", "443"}));
    EXPECT_EQ(client.depth_snapshot_path(), "/api/v3/depth");
}

TEST(BinanceRestClientEndpointConfigTest, AllFourValidConfigurationsResolveExpectedEndpointsAndPaths) {
    struct Case {
        QuantXCore::config::MarketType market;
        QuantXCore::config::Environment environment;
        QuantXCore::config::Endpoint expected_endpoint;
        std::string_view expected_depth_path;
    };

    const std::array<Case, 4> cases = {{
        {QuantXCore::config::MarketType::Spot,
         QuantXCore::config::Environment::SpotTestnet,
         {"testnet.binance.vision", "443"},
         "/api/v3/depth"},
        {QuantXCore::config::MarketType::Spot,
         QuantXCore::config::Environment::Production,
         {"api.binance.com", "443"},
         "/api/v3/depth"},
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::FuturesTestnet,
         {"demo-fapi.binance.com", "443"},
         "/fapi/v1/depth"},
        {QuantXCore::config::MarketType::UsdMFutures,
         QuantXCore::config::Environment::Production,
         {"fapi.binance.com", "443"},
         "/fapi/v1/depth"},
    }};

    std::array<std::string, 4> resolved_hosts{};
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const QuantXCore::config::TradingConfig config{cases[i].market, cases[i].environment};
        const quantxcore::data::BinanceRestClient client(config);

        ASSERT_TRUE(client.trading_config().has_value());
        EXPECT_EQ(client.trading_config()->market_type, cases[i].market);
        EXPECT_EQ(client.trading_config()->environment, cases[i].environment);
        EXPECT_EQ(client.resolved_endpoint(), cases[i].expected_endpoint);
        EXPECT_EQ(client.depth_snapshot_path(), cases[i].expected_depth_path);
        resolved_hosts[i] = std::string(client.resolved_endpoint().host);
    }

    for (std::size_t i = 0; i < resolved_hosts.size(); ++i) {
        for (std::size_t j = i + 1; j < resolved_hosts.size(); ++j) {
            EXPECT_NE(resolved_hosts[i], resolved_hosts[j])
                << "pair (" << i << ", " << j << ")";
        }
    }
}

TEST(BinanceRestClientEndpointConfigTest, CustomHostConstructorPreservesExplicitEndpointAndPath) {
    const quantxcore::data::BinanceRestClient default_port_client("custom.binance.local");
    EXPECT_FALSE(default_port_client.trading_config().has_value());
    EXPECT_EQ(default_port_client.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"custom.binance.local", "443"}));
    EXPECT_EQ(default_port_client.depth_snapshot_path(), "/api/v3/depth");

    const quantxcore::data::BinanceRestClient custom_client(
        "custom.binance.local", "8443", "/fapi/v1/depth");
    EXPECT_FALSE(custom_client.trading_config().has_value());
    EXPECT_EQ(custom_client.resolved_endpoint(),
              (QuantXCore::config::Endpoint{"custom.binance.local", "8443"}));
    EXPECT_EQ(custom_client.depth_snapshot_path(), "/fapi/v1/depth");
}

TEST(BinanceRestClientEndpointConfigTest, RejectsIncompatibleAndInvalidConfigurations) {
    struct InvalidCase {
        QuantXCore::config::TradingConfig trading_config;
        std::string_view expected_diagnostic_substring;
    };

    const std::array<InvalidCase, 8> invalid_cases = {{
        {{QuantXCore::config::MarketType::Spot, QuantXCore::config::Environment::FuturesTestnet},
         "Incompatible"},
        {{QuantXCore::config::MarketType::UsdMFutures, QuantXCore::config::Environment::SpotTestnet},
         "Incompatible"},
        {{static_cast<QuantXCore::config::MarketType>(-1),
          QuantXCore::config::Environment::Production},
         "MarketType"},
        {{static_cast<QuantXCore::config::MarketType>(2),
          QuantXCore::config::Environment::SpotTestnet},
         "MarketType"},
        {{static_cast<QuantXCore::config::MarketType>(99),
          QuantXCore::config::Environment::FuturesTestnet},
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
        try {
            (void)quantxcore::data::BinanceRestClient(entry.trading_config);
            FAIL() << "Expected std::invalid_argument for invalid TradingConfig.";
        } catch (const std::invalid_argument& ex) {
            EXPECT_NE(std::string_view(ex.what()).find(entry.expected_diagnostic_substring),
                      std::string_view::npos)
                << "Unexpected diagnostic: " << ex.what();
        }
    }
}

TEST(BinanceRestClientEndpointConfigTest, DomainOracleMatchesEndpointRegistry) {
    const std::array<QuantXCore::config::MarketType, 5> markets = {
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::MarketType::UsdMFutures,
        static_cast<QuantXCore::config::MarketType>(-1),
        static_cast<QuantXCore::config::MarketType>(2),
        static_cast<QuantXCore::config::MarketType>(99),
    };
    const std::array<QuantXCore::config::Environment, 6> environments = {
        QuantXCore::config::Environment::SpotTestnet,
        QuantXCore::config::Environment::FuturesTestnet,
        QuantXCore::config::Environment::Production,
        static_cast<QuantXCore::config::Environment>(-1),
        static_cast<QuantXCore::config::Environment>(3),
        static_cast<QuantXCore::config::Environment>(99),
    };

    for (const auto market : markets) {
        for (const auto environment : environments) {
            SCOPED_TRACE(::testing::Message()
                         << "market=" << static_cast<int>(market)
                         << " environment=" << static_cast<int>(environment));

            const QuantXCore::config::TradingConfig config{market, environment};
            const auto expected = QuantXCore::config::try_resolve_binance_endpoints(config);
            if (expected.has_value()) {
                const quantxcore::data::BinanceRestClient client(config);
                ASSERT_TRUE(client.trading_config().has_value());
                EXPECT_EQ(client.trading_config()->market_type, market);
                EXPECT_EQ(client.trading_config()->environment, environment);
                EXPECT_EQ(client.resolved_endpoint(), expected->rest);
                EXPECT_EQ(client.depth_snapshot_path(), expected->depth_snapshot_path);
            } else {
                EXPECT_THROW((void)quantxcore::data::BinanceRestClient(config),
                             std::invalid_argument);
            }
        }
    }
}

TEST_F(BinanceRestClientTlsTest, SpotTestnetConfigUsesTestnetHostAndSpotDepthPath) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 208);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"testnet.binance.vision", "443"}));
    EXPECT_EQ(client->depth_snapshot_path(), "/api/v3/depth");

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    const auto& snapshot = result.value();
    EXPECT_EQ(snapshot.last_update_id, 123456u);
    ASSERT_EQ(snapshot.bids.size(), 2u);
    ASSERT_EQ(snapshot.asks.size(), 2u);
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_host_header(), "testnet.binance.vision");
    EXPECT_EQ(server.observed_target(), "/api/v3/depth?symbol=BTCUSDT&limit=5");
}

TEST_F(BinanceRestClientTlsTest, SpotProductionConfigUsesProductionHostAndSpotDepthPath) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 209);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::Production,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"api.binance.com", "443"}));
    EXPECT_EQ(client->depth_snapshot_path(), "/api/v3/depth");

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    const auto& snapshot = result.value();
    EXPECT_EQ(snapshot.last_update_id, 123456u);
    ASSERT_EQ(snapshot.bids.size(), 2u);
    ASSERT_EQ(snapshot.asks.size(), 2u);
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "api.binance.com");
    EXPECT_EQ(server.observed_host_header(), "api.binance.com");
    EXPECT_EQ(server.observed_target(), "/api/v3/depth?symbol=BTCUSDT&limit=5");
}

TEST_F(BinanceRestClientTlsTest, FuturesTestnetConfigUsesFuturesTestnetHostAndFuturesDepthPath) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "demo-fapi.binance.com", "DNS:demo-fapi.binance.com", 210);
    const std::string futures_depth_response =
        R"({"lastUpdateId":987654,"E":1700000000100,"T":1700000000099,"bids":[["43000.50","1.25"]],"asks":[["43001.00","0.75"]]})";
    LocalTlsHttpServer server(leaf, futures_depth_response);

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::UsdMFutures,
        QuantXCore::config::Environment::FuturesTestnet,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"demo-fapi.binance.com", "443"}));
    EXPECT_EQ(client->depth_snapshot_path(), "/fapi/v1/depth");

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    const auto& snapshot = result.value();
    EXPECT_EQ(snapshot.last_update_id, 987654u);
    EXPECT_EQ(snapshot.event_time_ms, 1700000000100LL);
    EXPECT_EQ(snapshot.transaction_time_ms, 1700000000099LL);
    EXPECT_TRUE(snapshot.received_time_ms.has_value());
    EXPECT_EQ(snapshot.symbol, "BTCUSDT");
    ASSERT_EQ(snapshot.bids.size(), 1u);
    EXPECT_DOUBLE_EQ(snapshot.bids[0].price, 43000.50);
    EXPECT_DOUBLE_EQ(snapshot.bids[0].quantity, 1.25);
    ASSERT_EQ(snapshot.asks.size(), 1u);
    EXPECT_DOUBLE_EQ(snapshot.asks[0].price, 43001.00);
    EXPECT_DOUBLE_EQ(snapshot.asks[0].quantity, 0.75);
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "demo-fapi.binance.com");
    EXPECT_EQ(server.observed_host_header(), "demo-fapi.binance.com");
    EXPECT_EQ(server.observed_target(), "/fapi/v1/depth?symbol=BTCUSDT&limit=5");
}

TEST_F(BinanceRestClientTlsTest, FuturesProductionConfigUsesFuturesProductionHostAndFuturesDepthPath) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 211);
    const std::string futures_depth_response =
        R"({"lastUpdateId":555444,"E":1700000000200,"T":1700000000199,"bids":[["43100.00","2.50"]],"asks":[["43100.50","1.50"]]})";
    LocalTlsHttpServer server(leaf, futures_depth_response);

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::UsdMFutures,
        QuantXCore::config::Environment::Production,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    ASSERT_TRUE(client->trading_config().has_value());
    EXPECT_EQ(client->resolved_endpoint(),
              (QuantXCore::config::Endpoint{"fapi.binance.com", "443"}));
    EXPECT_EQ(client->depth_snapshot_path(), "/fapi/v1/depth");

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    const auto& snapshot = result.value();
    EXPECT_EQ(snapshot.last_update_id, 555444u);
    EXPECT_EQ(snapshot.event_time_ms, 1700000000200LL);
    EXPECT_EQ(snapshot.transaction_time_ms, 1700000000199LL);
    EXPECT_TRUE(snapshot.received_time_ms.has_value());
    EXPECT_EQ(snapshot.symbol, "BTCUSDT");
    ASSERT_EQ(snapshot.bids.size(), 1u);
    ASSERT_EQ(snapshot.asks.size(), 1u);
    EXPECT_TRUE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "fapi.binance.com");
    EXPECT_EQ(server.observed_host_header(), "fapi.binance.com");
    EXPECT_EQ(server.observed_target(), "/fapi/v1/depth?symbol=BTCUSDT&limit=5");
}

TEST_F(BinanceRestClientTlsTest, InvalidTradingConfigThrowsBeforeTlsInitOrConnection) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 212);
    LocalTlsHttpServer server(leaf, sample_depth_response());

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
        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = nonexistent_ca_path;
        override_opts.use_system_ca = false;

        try {
            (void)quantxcore::data::detail::make_binance_rest_client_for_test(
                entry.config, std::move(override_opts));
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

TEST_F(BinanceRestClientTlsTest, RejectsProductionCertificateWhenConfiguredForSpotTestnet) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 213);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::TlsError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_FALSE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "testnet.binance.vision");
}

TEST_F(BinanceRestClientTlsTest, RejectsProductionCertificateWhenConfiguredForFuturesTestnet) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 214);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::UsdMFutures,
        QuantXCore::config::Environment::FuturesTestnet,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::TlsError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_FALSE(server.http_request_received());
    EXPECT_EQ(server.observed_sni(), "demo-fapi.binance.com");
}

TEST_F(BinanceRestClientTlsTest, ReturnsHttpErrorWithExchangeCodeOnBinanceJsonError) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 215);
    LocalTlsHttpServer server(
        leaf,
        R"({"code":-1121,"msg":"Invalid symbol."})",
        http::status::bad_request);

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("INVALIDSYM", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::HttpError);
    EXPECT_EQ(result.error().http_status, 400u);
    EXPECT_EQ(result.error().exchange_code, -1121);
    EXPECT_NE(result.error().message.find("Invalid symbol."), std::string::npos);
    EXPECT_TRUE(server.http_request_received());
}

TEST_F(BinanceRestClientTlsTest, ReturnsHttpErrorOnNonJsonServerError) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 216);
    LocalTlsHttpServer server(
        leaf,
        "Service Unavailable",
        http::status::service_unavailable);

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::HttpError);
    EXPECT_EQ(result.error().http_status, 503u);
    EXPECT_FALSE(result.error().exchange_code.has_value());
    EXPECT_NE(result.error().message.find("Service Unavailable"), std::string::npos);
}

TEST_F(BinanceRestClientTlsTest, ReturnsJsonParseErrorOnMalformedHttp200Body) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 217);
    LocalTlsHttpServer server(leaf, R"({"lastUpdateId": 123, "bids": [)");

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::JsonParseError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_TRUE(server.http_request_received());
}

TEST_F(BinanceRestClientTlsTest, ReturnsValidationErrorAtomicallyOnInvalidLevelOverHttps) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 218);
    LocalTlsHttpServer server(
        leaf,
        R"({"lastUpdateId":123456,"bids":[["43000.50","1.25"]],"asks":[["43001.00","0.75"],["43002.00","-0.10"]]})");

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::ValidationError);
    EXPECT_EQ(result.error().field, "asks[1][1]");
    EXPECT_THROW((void)result.value(), std::bad_variant_access);
}

TEST_F(BinanceRestClientTlsTest, ReturnsNumericParseErrorAtomicallyOnMalformedNumberOverHttps) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 221);
    LocalTlsHttpServer server(
        leaf,
        R"({"lastUpdateId":123456,"bids":[["43000.50","1.25"]],"asks":[["43001.00","0.75"],["43002.00","1.50abc"]]})");

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::NumericParseError);
    EXPECT_EQ(result.error().field, "asks[1][1]");
    EXPECT_THROW((void)result.value(), std::bad_variant_access);
}

TEST_F(BinanceRestClientTlsTest, ReturnsSchemaErrorAtomicallyOnMissingFieldOverHttps) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 222);
    LocalTlsHttpServer server(
        leaf,
        R"({"lastUpdateId":123456,"bids":[["43000.50","1.25"]]})");

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::SchemaError);
    EXPECT_EQ(result.error().field, "asks");
    EXPECT_THROW((void)result.value(), std::bad_variant_access);
}

TEST_F(BinanceRestClientTlsTest, ReturnsNetworkErrorOnConnectionRefused) {
    asio::io_context ioc;
    tcp::acceptor probe(ioc, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
    const std::uint16_t closed_port = probe.local_endpoint().port();
    probe.close();

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(closed_port);
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::NetworkError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_THROW((void)result.value(), std::bad_variant_access);
}

TEST_F(BinanceRestClientTlsTest, ReturnsHttpErrorWithoutWraparoundOnOversizedUnsignedExchangeCode) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 223);
    for (const std::string_view body : {
             std::string_view{R"({"code":18446744073709551615,"msg":"Max uint64 code"})"},
             std::string_view{R"({"code":9223372036854775808,"msg":"Above int64 max"})"},
         }) {
        LocalTlsHttpServer server(leaf, std::string(body), http::status::bad_request);

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "api.binance.com", "443", std::move(override_opts));

        const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
        server.stop();

        ASSERT_TRUE(result.has_error());
        EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::HttpError);
        EXPECT_EQ(result.error().http_status, 400u);
        EXPECT_FALSE(result.error().exchange_code.has_value());
        EXPECT_EQ(result.error().message.find("Binance code"), std::string::npos);
    }
}

TEST_F(BinanceRestClientTlsTest, ReturnsHttpErrorWithValidPositiveUnsignedExchangeCode) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 224);
    LocalTlsHttpServer server(
        leaf,
        R"({"code":9223372036854775807,"msg":"Max int64 code"})",
        http::status::bad_request);

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::HttpError);
    EXPECT_EQ(result.error().http_status, 400u);
    EXPECT_EQ(result.error().exchange_code, std::numeric_limits<std::int64_t>::max());
    EXPECT_NE(result.error().message.find("Max int64 code"), std::string::npos);
}

TEST_F(BinanceRestClientTlsTest, BoundsLongJsonErrorMessageAndRawErrorBodyTo256Bytes) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "api.binance.com", "DNS:api.binance.com", 225);

    {
        const std::string long_msg(500, 'x');
        const std::string json_body = R"({"code":-1000,"msg":")" + long_msg + R"("})";
        LocalTlsHttpServer server(leaf, json_body, http::status::bad_request);

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "api.binance.com", "443", std::move(override_opts));

        const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
        server.stop();

        ASSERT_TRUE(result.has_error());
        EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::HttpError);
        EXPECT_EQ(result.error().http_status, 400u);
        EXPECT_EQ(result.error().exchange_code, -1000);
        const std::string expected_suffix = std::string(256, 'x') + "...";
        EXPECT_NE(result.error().message.find(expected_suffix), std::string::npos);
        EXPECT_EQ(result.error().message.find(std::string(257, 'x')), std::string::npos);
    }

    {
        const std::string long_body(500, 'z');
        LocalTlsHttpServer server(leaf, long_body, http::status::bad_gateway);

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "api.binance.com", "443", std::move(override_opts));

        const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
        server.stop();

        ASSERT_TRUE(result.has_error());
        EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::HttpError);
        EXPECT_EQ(result.error().http_status, 502u);
        EXPECT_FALSE(result.error().exchange_code.has_value());
        const std::string expected_suffix = std::string(256, 'z') + "...";
        EXPECT_NE(result.error().message.find(expected_suffix), std::string::npos);
        EXPECT_EQ(result.error().message.find(std::string(257, 'z')), std::string::npos);
    }

    {
        LocalTlsHttpServer server(leaf, "", http::status::internal_server_error);

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "api.binance.com", "443", std::move(override_opts));

        const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
        server.stop();

        ASSERT_TRUE(result.has_error());
        EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::HttpError);
        EXPECT_EQ(result.error().http_status, 500u);
        EXPECT_FALSE(result.error().exchange_code.has_value());
        EXPECT_EQ(result.error().message, "HTTP status 500");
    }
}

TEST_F(BinanceRestClientTlsTest, ReturnsNetworkErrorWhenPeerClosesTcpDuringTlsHandshake) {
    asio::io_context server_ioc;
    tcp::acceptor acceptor(server_ioc, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
    const std::uint16_t port = acceptor.local_endpoint().port();

    std::thread server_thread([&] {
        boost::system::error_code accept_ec;
        tcp::socket peer(server_ioc);
        acceptor.accept(peer, accept_ec);
        if (!accept_ec) {
            boost::system::error_code close_ec;
            peer.shutdown(tcp::socket::shutdown_both, close_ec);
            peer.close(close_ec);
        }
    });

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(port);
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        "api.binance.com", "443", std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server_thread.join();

    ASSERT_TRUE(result.has_error());
    EXPECT_EQ(result.error().code, quantxcore::data::RestErrorCode::NetworkError);
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_THROW((void)result.value(), std::bad_variant_access);
}

TEST_F(BinanceRestClientTlsTest, ParsedSnapshotFeedsDirectlyIntoOrderBookSync) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 220);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;

    QuantXCore::data::OrderBook book;
    QuantXCore::data::OrderBookSync sync("BTCUSDT", QuantXCore::config::MarketType::Spot, book);

    QuantXCore::data::DepthEvent bridge;
    bridge.symbol = "BTCUSDT";
    bridge.first_update_id = 123457;
    bridge.final_update_id = 123457;
    bridge.bids = {{43000.75, 0.50}};
    ASSERT_EQ(sync.process_depth_event(bridge), QuantXCore::data::SyncResult::Buffered);

    ASSERT_EQ(sync.apply_snapshot(result.value()), QuantXCore::data::SyncResult::Applied);
    EXPECT_TRUE(sync.is_in_sync());
    EXPECT_EQ(sync.last_applied_update_id(), 123457u);
    ASSERT_TRUE(book.get_best_bid().has_value());
    EXPECT_DOUBLE_EQ(book.get_best_bid()->price, 43000.75);
    ASSERT_TRUE(book.get_best_ask().has_value());
    EXPECT_DOUBLE_EQ(book.get_best_ask()->price, 43001.00);
}

TEST_F(BinanceRestClientTlsTest, FuturesParsedSnapshotFeedsDirectlyIntoOrderBookSyncWithPuChainedBridge) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "demo-fapi.binance.com", "DNS:demo-fapi.binance.com", 226);
    const std::string futures_depth_response =
        R"({"lastUpdateId":987654,"E":1700000000100,"T":1700000000099,"bids":[["43000.50","1.25"]],"asks":[["43001.00","0.75"]]})";
    LocalTlsHttpServer server(leaf, futures_depth_response);

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    const QuantXCore::config::TradingConfig config{
        QuantXCore::config::MarketType::UsdMFutures,
        QuantXCore::config::Environment::FuturesTestnet,
    };
    auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
        config, std::move(override_opts));

    const auto result = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    ASSERT_TRUE(result.ok()) << result.error().message;
    EXPECT_EQ(result.value().last_update_id, 987654u);
    EXPECT_EQ(result.value().event_time_ms, 1700000000100LL);
    EXPECT_EQ(result.value().transaction_time_ms, 1700000000099LL);

    QuantXCore::data::OrderBook book;
    QuantXCore::data::OrderBookSync sync(
        "BTCUSDT", QuantXCore::config::MarketType::UsdMFutures, book);

    // Stale event prior to snapshot (u < L) is discarded during bootstrap.
    QuantXCore::data::DepthEvent stale;
    stale.symbol = "BTCUSDT";
    stale.pu_update_id = 987640;
    stale.first_update_id = 987641;
    stale.final_update_id = 987650;
    stale.bids = {{42990.00, 10.0}};
    ASSERT_EQ(sync.process_depth_event(stale), QuantXCore::data::SyncResult::Buffered);

    // Valid Futures bridge event satisfying U <= L <= u with pu < U.
    QuantXCore::data::DepthEvent bridge;
    bridge.symbol = "BTCUSDT";
    bridge.pu_update_id = 987650;
    bridge.first_update_id = 987651;
    bridge.final_update_id = 987656;
    bridge.bids = {{43000.75, 2.00}};
    ASSERT_EQ(sync.process_depth_event(bridge), QuantXCore::data::SyncResult::Buffered);

    // Follow-up buffered event strictly pu-chained to bridge (pu == 987656).
    QuantXCore::data::DepthEvent chained_replay;
    chained_replay.symbol = "BTCUSDT";
    chained_replay.pu_update_id = 987656;
    chained_replay.first_update_id = 987658;
    chained_replay.final_update_id = 987660;
    chained_replay.asks = {{43000.90, 1.50}};
    ASSERT_EQ(sync.process_depth_event(chained_replay), QuantXCore::data::SyncResult::Buffered);

    ASSERT_EQ(sync.apply_snapshot(result.value()), QuantXCore::data::SyncResult::Applied);
    EXPECT_TRUE(sync.is_in_sync());
    EXPECT_EQ(sync.last_applied_update_id(), 987660u);
    ASSERT_TRUE(book.get_best_bid().has_value());
    EXPECT_DOUBLE_EQ(book.get_best_bid()->price, 43000.75);
    ASSERT_TRUE(book.get_best_ask().has_value());
    EXPECT_DOUBLE_EQ(book.get_best_ask()->price, 43000.90);

    // Live pu-chained delta continues seamlessly after bootstrap.
    QuantXCore::data::DepthEvent live_delta;
    live_delta.symbol = "BTCUSDT";
    live_delta.pu_update_id = 987660;
    live_delta.first_update_id = 987661;
    live_delta.final_update_id = 987662;
    live_delta.bids = {{43000.80, 3.00}};
    ASSERT_EQ(sync.process_depth_event(live_delta), QuantXCore::data::SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 987662u);
    ASSERT_TRUE(book.get_best_bid().has_value());
    EXPECT_DOUBLE_EQ(book.get_best_bid()->price, 43000.80);
}

TEST_F(BinanceRestClientTlsTest, InvalidDepthRequestsFailBeforeAnyNetworkConnection) {
    const auto leaf = make_test_leaf(
        trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 227);
    LocalTlsHttpServer server(leaf, sample_depth_response());

    quantxcore::data::detail::RestClientConnectionOverride override_opts;
    override_opts.connect_host = "127.0.0.1";
    override_opts.connect_port = std::to_string(server.port());
    override_opts.ca_bundle_path = trusted_ca_pem_path_;
    override_opts.use_system_ca = false;

    auto spot_client = quantxcore::data::detail::make_binance_rest_client_for_test(
        QuantXCore::config::TradingConfig{
            QuantXCore::config::MarketType::Spot,
            QuantXCore::config::Environment::SpotTestnet,
        },
        override_opts);

    const auto bad_sym = spot_client->fetch_order_book_snapshot("BTCUSDT&limit=1", 5);
    const auto bad_spot_limit = spot_client->fetch_order_book_snapshot("BTCUSDT", 5001);

    auto futures_client = quantxcore::data::detail::make_binance_rest_client_for_test(
        QuantXCore::config::TradingConfig{
            QuantXCore::config::MarketType::UsdMFutures,
            QuantXCore::config::Environment::FuturesTestnet,
        },
        std::move(override_opts));

    const auto bad_futures_limit = futures_client->fetch_order_book_snapshot("BTCUSDT", 5000);
    server.stop();

    ASSERT_TRUE(bad_sym.has_error());
    EXPECT_EQ(bad_sym.error().code, quantxcore::data::RestErrorCode::ValidationError);
    EXPECT_EQ(bad_sym.error().field, "symbol");
    EXPECT_EQ(bad_sym.error().attempts, 0u);

    ASSERT_TRUE(bad_spot_limit.has_error());
    EXPECT_EQ(bad_spot_limit.error().code, quantxcore::data::RestErrorCode::ValidationError);
    EXPECT_EQ(bad_spot_limit.error().field, "limit");
    EXPECT_EQ(bad_spot_limit.error().attempts, 0u);

    ASSERT_TRUE(bad_futures_limit.has_error());
    EXPECT_EQ(bad_futures_limit.error().code, quantxcore::data::RestErrorCode::ValidationError);
    EXPECT_EQ(bad_futures_limit.error().field, "limit");
    EXPECT_EQ(bad_futures_limit.error().attempts, 0u);

    EXPECT_FALSE(server.http_request_received());
}

TEST_F(BinanceRestClientTlsTest, ValidSpotAndFuturesDepthLimitsReachServerWithExactTarget) {
    // Spot boundary limit = 5000.
    {
        const auto leaf = make_test_leaf(
            trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 228);
        LocalTlsHttpServer server(leaf, sample_depth_response());

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            QuantXCore::config::TradingConfig{
                QuantXCore::config::MarketType::Spot,
                QuantXCore::config::Environment::SpotTestnet,
            },
            std::move(override_opts));

        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5000);
        server.stop();

        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_TRUE(server.http_request_received());
        EXPECT_EQ(server.observed_target(), "/api/v3/depth?symbol=BTCUSDT&limit=5000");
    }

    // Futures allowed limit = 1000.
    {
        const auto leaf = make_test_leaf(
            trusted_ca_, "demo-fapi.binance.com", "DNS:demo-fapi.binance.com", 229);
        LocalTlsHttpServer server(leaf, sample_depth_response());

        quantxcore::data::detail::RestClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(server.port());
        override_opts.ca_bundle_path = trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            QuantXCore::config::TradingConfig{
                QuantXCore::config::MarketType::UsdMFutures,
                QuantXCore::config::Environment::FuturesTestnet,
            },
            std::move(override_opts));

        const auto res = client->fetch_order_book_snapshot("BTCUSDT_240628", 1000);
        server.stop();

        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_TRUE(server.http_request_received());
        EXPECT_EQ(server.observed_target(), "/fapi/v1/depth?symbol=BTCUSDT_240628&limit=1000");
    }
}
