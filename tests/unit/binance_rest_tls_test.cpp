#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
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
    LocalTlsHttpServer(const TestCertKeyPair& leaf, std::string response_body)
        : ssl_ctx_(ssl::context::tls_server),
          acceptor_(ioc_, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)),
          response_body_(std::move(response_body)) {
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

    const auto snapshot = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    EXPECT_EQ(snapshot.last_update_id, 123456);
    ASSERT_EQ(snapshot.bids.size(), 2u);
    EXPECT_DOUBLE_EQ(snapshot.bids[0].first, 43000.50);
    EXPECT_DOUBLE_EQ(snapshot.bids[0].second, 1.25);
    ASSERT_EQ(snapshot.asks.size(), 2u);
    EXPECT_DOUBLE_EQ(snapshot.asks[0].first, 43001.00);
    EXPECT_DOUBLE_EQ(snapshot.asks[0].second, 0.75);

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

    const auto snapshot = client->fetch_order_book_snapshot("BTCUSDT", 10);
    server.stop();

    EXPECT_EQ(snapshot.last_update_id, 123456);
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

    const auto snapshot = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_EQ(snapshot.last_update_id, 0);
    EXPECT_TRUE(snapshot.bids.empty());
    EXPECT_TRUE(snapshot.asks.empty());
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

    const auto snapshot = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_EQ(snapshot.last_update_id, 0);
    EXPECT_TRUE(snapshot.bids.empty());
    EXPECT_TRUE(snapshot.asks.empty());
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

    const auto snapshot = client->fetch_order_book_snapshot("BTCUSDT", 5);

    EXPECT_TRUE(server.wait_for_handshake_failure(3s));
    server.stop();

    EXPECT_EQ(snapshot.last_update_id, 0);
    EXPECT_TRUE(snapshot.bids.empty());
    EXPECT_TRUE(snapshot.asks.empty());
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

    const auto snapshot = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    EXPECT_EQ(snapshot.last_update_id, 0);
    EXPECT_TRUE(snapshot.bids.empty());
    EXPECT_TRUE(snapshot.asks.empty());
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

    const auto snapshot = client->fetch_order_book_snapshot("BTCUSDT", 5);
    server.stop();

    EXPECT_EQ(snapshot.last_update_id, 123456);
    EXPECT_TRUE(server.http_request_received());
    EXPECT_TRUE(server.observed_sni().empty());
}
