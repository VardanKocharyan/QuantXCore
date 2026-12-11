#include <gtest/gtest.h>

#include "QuantXCore/utils/TlsUtils.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/ssl/ssl_stream.hpp>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace QuantXCore::utils {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace ssl = boost::asio::ssl;
using tcp = boost::asio::ip::tcp;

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

struct CertKeyPair {
    X509Ptr cert;
    EvpPkeyPtr key;
};

EvpPkeyPtr generate_ec_key() {
    EvpPkeyPtr key(::EVP_EC_gen("P-256"));
    if (!key) {
        throw std::runtime_error("EVP_EC_gen(P-256) failed");
    }
    return key;
}

void add_x509_extension(X509* issuer, X509* subject, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    ::X509V3_set_ctx(&ctx, issuer, subject, nullptr, nullptr, 0);
    X509ExtPtr ext(::X509V3_EXT_conf_nid(nullptr, &ctx, nid, value));
    if (!ext) {
        throw std::runtime_error(std::string("X509V3_EXT_conf_nid failed for value: ") + value);
    }
    if (::X509_add_ext(subject, ext.get(), -1) != 1) {
        throw std::runtime_error("X509_add_ext failed");
    }
}

CertKeyPair make_ca(const std::string& common_name, long serial) {
    EvpPkeyPtr key = generate_ec_key();
    X509Ptr cert(::X509_new());
    if (!cert) {
        throw std::runtime_error("X509_new failed");
    }

    if (::X509_set_version(cert.get(), 2) != 1 ||
        ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), serial) != 1 ||
        ::X509_time_adj_ex(::X509_getm_notBefore(cert.get()), 0, -3600, nullptr) == nullptr ||
        ::X509_time_adj_ex(::X509_getm_notAfter(cert.get()), 0, 86400, nullptr) == nullptr ||
        ::X509_set_pubkey(cert.get(), key.get()) != 1) {
        throw std::runtime_error("Failed to populate CA certificate fields");
    }

    X509_NAME* name = ::X509_get_subject_name(cert.get());
    if (::X509_NAME_add_entry_by_txt(
            name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(common_name.c_str()),
            static_cast<int>(common_name.size()), -1, 0) != 1 ||
        ::X509_set_issuer_name(cert.get(), name) != 1) {
        throw std::runtime_error("Failed to set CA subject/issuer");
    }

    add_x509_extension(cert.get(), cert.get(), NID_basic_constraints, "critical,CA:TRUE");
    add_x509_extension(cert.get(), cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign");
    add_x509_extension(cert.get(), cert.get(), NID_subject_key_identifier, "hash");

    if (::X509_sign(cert.get(), key.get(), ::EVP_sha256()) == 0) {
        throw std::runtime_error("X509_sign failed for CA");
    }

    return CertKeyPair{std::move(cert), std::move(key)};
}

struct LeafCertSpec {
    std::string common_name = "stream.binance.test";
    std::optional<std::string> san = "DNS:stream.binance.test";
    long not_before_offset_sec = -3600;
    long not_after_offset_sec = 86400;
    long serial = 100;
};

CertKeyPair make_leaf_cert(const CertKeyPair& ca, const LeafCertSpec& spec) {
    EvpPkeyPtr key = generate_ec_key();
    X509Ptr cert(::X509_new());
    if (!cert) {
        throw std::runtime_error("X509_new failed");
    }

    if (::X509_set_version(cert.get(), 2) != 1 ||
        ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), spec.serial) != 1 ||
        ::X509_time_adj_ex(::X509_getm_notBefore(cert.get()), 0, spec.not_before_offset_sec, nullptr) == nullptr ||
        ::X509_time_adj_ex(::X509_getm_notAfter(cert.get()), 0, spec.not_after_offset_sec, nullptr) == nullptr ||
        ::X509_set_pubkey(cert.get(), key.get()) != 1) {
        throw std::runtime_error("Failed to populate leaf certificate fields");
    }

    X509_NAME* subject = ::X509_get_subject_name(cert.get());
    if (::X509_NAME_add_entry_by_txt(
            subject, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(spec.common_name.c_str()),
            static_cast<int>(spec.common_name.size()), -1, 0) != 1 ||
        ::X509_set_issuer_name(cert.get(), ::X509_get_subject_name(ca.cert.get())) != 1) {
        throw std::runtime_error("Failed to set leaf subject/issuer");
    }

    add_x509_extension(ca.cert.get(), cert.get(), NID_basic_constraints, "critical,CA:FALSE");
    add_x509_extension(ca.cert.get(), cert.get(), NID_key_usage, "critical,digitalSignature");
    add_x509_extension(ca.cert.get(), cert.get(), NID_ext_key_usage, "serverAuth");
    if (spec.san.has_value()) {
        add_x509_extension(ca.cert.get(), cert.get(), NID_subject_alt_name, spec.san->c_str());
    }

    if (::X509_sign(cert.get(), ca.key.get(), ::EVP_sha256()) == 0) {
        throw std::runtime_error("X509_sign failed for leaf");
    }

    return CertKeyPair{std::move(cert), std::move(key)};
}

std::string cert_to_pem(X509* cert) {
    BioPtr bio(::BIO_new(::BIO_s_mem()));
    if (!bio || ::PEM_write_bio_X509(bio.get(), cert) != 1) {
        throw std::runtime_error("PEM_write_bio_X509 failed");
    }
    char* data = nullptr;
    const long len = ::BIO_get_mem_data(bio.get(), &data);
    if (len <= 0 || data == nullptr) {
        throw std::runtime_error("BIO_get_mem_data failed");
    }
    return std::string(data, static_cast<std::size_t>(len));
}

std::filesystem::path make_unique_temp_dir() {
    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    const std::uint64_t pid = 0;
#else
    const std::uint64_t pid = static_cast<std::uint64_t>(::getpid());
#endif
    const auto dir = std::filesystem::temp_directory_path() /
                     ("quantxcore_tls_utils_test_" + std::to_string(pid) + "_" +
                      std::to_string(seq));
    std::filesystem::create_directories(dir);
    return dir;
}

struct HandshakeOutcome {
    boost::system::error_code client_ec;
    boost::system::error_code server_ec;
    std::optional<std::string> server_observed_sni;
    int negotiated_version = 0;
    long client_verify_result = X509_V_ERR_UNSPECIFIED;
};

int record_sni_callback(SSL* ssl, int* /*ad*/, void* arg) {
    auto* observed = static_cast<std::optional<std::string>*>(arg);
    const char* name = ::SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (name != nullptr) {
        *observed = std::string(name);
    } else {
        observed->reset();
    }
    return SSL_TLSEXT_ERR_OK;
}

ssl::context make_test_server_context(const CertKeyPair& leaf,
                                      int min_proto_version = TLS1_2_VERSION,
                                      int max_proto_version = 0,
                                      std::optional<std::string>* observed_sni = nullptr) {
    ssl::context server_ctx(ssl::context::tls_server);
    if (SSL_CTX_set_min_proto_version(server_ctx.native_handle(), min_proto_version) != 1) {
        throw std::runtime_error("Failed to set server min_proto_version");
    }
    if (max_proto_version != 0 &&
        SSL_CTX_set_max_proto_version(server_ctx.native_handle(), max_proto_version) != 1) {
        throw std::runtime_error("Failed to set server max_proto_version");
    }
    if (::SSL_CTX_use_certificate(server_ctx.native_handle(), leaf.cert.get()) != 1 ||
        ::SSL_CTX_use_PrivateKey(server_ctx.native_handle(), leaf.key.get()) != 1 ||
        ::SSL_CTX_check_private_key(server_ctx.native_handle()) != 1) {
        throw std::runtime_error("Failed to load server cert/key");
    }
    if (observed_sni != nullptr) {
        SSL_CTX_set_tlsext_servername_callback(server_ctx.native_handle(), &record_sni_callback);
        SSL_CTX_set_tlsext_servername_arg(server_ctx.native_handle(), observed_sni);
    }
    return server_ctx;
}

HandshakeOutcome run_loopback_handshake(ssl::context& client_ctx,
                                        ssl::context& server_ctx,
                                        std::string_view server_host,
                                        std::optional<std::string>* observed_sni = nullptr) {
    HandshakeOutcome out;
    asio::io_context ioc;

    tcp::acceptor acceptor(ioc, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
    const tcp::endpoint ep = acceptor.local_endpoint();

    ssl::stream<tcp::socket> server_stream(ioc, server_ctx);
    ssl::stream<tcp::socket> client_stream(ioc, client_ctx);

    configure_client_tls_session(client_stream, server_host);

    acceptor.async_accept(server_stream.next_layer(), [&](const boost::system::error_code& accept_ec) {
        if (accept_ec) {
            out.server_ec = accept_ec;
            return;
        }
        server_stream.async_handshake(ssl::stream_base::server,
                                      [&](const boost::system::error_code& hs_ec) {
                                          out.server_ec = hs_ec;
                                          if (hs_ec) {
                                              boost::system::error_code ignored;
                                              server_stream.next_layer().close(ignored);
                                          }
                                      });
    });

    client_stream.next_layer().async_connect(ep, [&](const boost::system::error_code& conn_ec) {
        if (conn_ec) {
            out.client_ec = conn_ec;
            return;
        }
        client_stream.async_handshake(ssl::stream_base::client,
                                      [&](const boost::system::error_code& hs_ec) {
                                          out.client_ec = hs_ec;
                                          out.negotiated_version = ::SSL_version(client_stream.native_handle());
                                          out.client_verify_result =
                                              ::SSL_get_verify_result(client_stream.native_handle());
                                          if (hs_ec) {
                                              boost::system::error_code ignored;
                                              client_stream.next_layer().close(ignored);
                                          }
                                      });
    });

    ioc.run();
    if (observed_sni != nullptr) {
        out.server_observed_sni = *observed_sni;
    }
    return out;
}

class TlsUtilsTest : public ::testing::Test {
protected:
    void SetUp() override {
        temp_dir_ = make_unique_temp_dir();
        trusted_ca_ = make_ca("QuantXCore Test Trusted CA", 1);
        untrusted_ca_ = make_ca("QuantXCore Test Untrusted CA", 2);
        trusted_ca_pem_path_ = write_pem("trusted_ca.pem", cert_to_pem(trusted_ca_.cert.get()));
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    std::filesystem::path write_pem(const std::string& filename, const std::string& content) {
        const auto path = temp_dir_ / filename;
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs << content;
        ofs.close();
        return path;
    }

    TlsClientOptions trusted_ca_only_options() const {
        TlsClientOptions opts;
        opts.ca_bundle_path = trusted_ca_pem_path_;
        opts.use_system_ca = false;
        return opts;
    }

    std::filesystem::path temp_dir_;
    CertKeyPair trusted_ca_;
    CertKeyPair untrusted_ca_;
    std::filesystem::path trusted_ca_pem_path_;
};

// ============================================================================
// Context Policy & Options Validation
// ============================================================================

TEST_F(TlsUtilsTest, DefaultContextEnforcesTls12MinimumAndPeerVerification) {
    ssl::context ctx = make_client_tls_context();
    EXPECT_EQ(SSL_CTX_get_min_proto_version(ctx.native_handle()), TLS1_2_VERSION);
    EXPECT_EQ(SSL_CTX_get_max_proto_version(ctx.native_handle()), 0);
    EXPECT_EQ(::SSL_CTX_get_verify_mode(ctx.native_handle()), SSL_VERIFY_PEER);
}

TEST_F(TlsUtilsTest, RejectsInvalidClientOptions) {
    {
        TlsClientOptions opts;
        opts.ca_bundle_path = std::filesystem::path{};
        EXPECT_THROW((void)make_client_tls_context(opts), std::invalid_argument);
    }
    {
        TlsClientOptions opts;
        opts.use_system_ca = false;
        opts.ca_bundle_path = std::nullopt;
        EXPECT_THROW((void)make_client_tls_context(opts), std::invalid_argument);
    }
    {
        TlsClientOptions opts;
        opts.ca_bundle_path = temp_dir_ / "does_not_exist.pem";
        EXPECT_THROW((void)make_client_tls_context(opts), boost::system::system_error);
    }
    {
        const auto bad_pem = write_pem("corrupt.pem", "not a valid certificate");
        TlsClientOptions opts;
        opts.ca_bundle_path = bad_pem;
        opts.use_system_ca = false;
        EXPECT_THROW((void)make_client_tls_context(opts), boost::system::system_error);
    }
}

TEST_F(TlsUtilsTest, ConfigureSessionRejectsNullHandleAndMalformedHosts) {
    boost::system::error_code ec;
    configure_client_tls_session(static_cast<SSL*>(nullptr), "stream.binance.com", ec);
    EXPECT_EQ(ec, asio::error::invalid_argument);
    EXPECT_THROW(configure_client_tls_session(static_cast<SSL*>(nullptr), "stream.binance.com"),
                 boost::system::system_error);

    ssl::context ctx = make_client_tls_context(trusted_ca_only_options());
    asio::io_context ioc;
    ssl::stream<tcp::socket> stream(ioc, ctx);

    const std::vector<std::string> invalid_hosts = {
        "",
        " ",
        "stream.binance.com ",
        " stream.binance.com",
        "stream.binance.com:9443",
        "stream.binance.com\n",
        "stream\tbinance.com",
        std::string("stream.binance\0.com", 19),
        "[::1",
        "::1]",
        "[stream.binance.com]",
        "[127.0.0.1]",
        "fe80::1%0",
        "[fe80::1%0]",
        "::1%0",
        "[::1%0]",
        "fe80::1%1",
        "[fe80::1%1]",
        "fe80::1%eth0",
        "[fe80::1%eth0]",
        "bad_host.binance.com",
        "*.binance.com",
        "bad/host.binance.com",
        "user@binance.com",
        "-leading.binance.com",
        "trailing-.binance.com",
        ".leadingdot.binance.com",
        "double..dot.binance.com",
        ".",
        "stream.binance.com..",
        "caf\xC3\xA9.binance.com",
        std::string(1, static_cast<char>(0x80)) + ".binance.com",
        std::string(64, 'a') + ".com",
        std::string(256, 'a'),
    };

    for (const auto& host : invalid_hosts) {
        ec.clear();
        configure_client_tls_session(stream, host, ec);
        EXPECT_EQ(ec, asio::error::invalid_argument) << "Expected rejection for host: " << host;
        EXPECT_THROW(configure_client_tls_session(stream, host), boost::system::system_error);
    }

    // Valid DNS edge cases (hyphenated labels, max 63-byte label, single trailing FQDN dot).
    const std::vector<std::string> valid_hosts = {
        "localhost",
        "api-v3.binance.com",
        "stream.binance.com.",
        std::string(63, 'a') + ".binance.com",
    };
    for (const auto& host : valid_hosts) {
        ec.clear();
        configure_client_tls_session(stream, host, ec);
        EXPECT_FALSE(ec) << "Expected acceptance for host: " << host << " err=" << ec.message();
    }
}

// ============================================================================
// Offline Loopback Handshakes: Trusted, Untrusted, Expired, SAN Mismatch
// ============================================================================

TEST_F(TlsUtilsTest, TrustedDnsSanCertificateSucceedsAndSendsSni) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "stream.binance.test",
        .san = "DNS:stream.binance.test",
    });

    std::optional<std::string> observed_sni;
    ssl::context server_ctx = make_test_server_context(leaf, TLS1_2_VERSION, 0, &observed_sni);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "stream.binance.test", &observed_sni);
    EXPECT_FALSE(outcome.client_ec) << outcome.client_ec.message();
    EXPECT_FALSE(outcome.server_ec) << outcome.server_ec.message();
    EXPECT_EQ(outcome.client_verify_result, X509_V_OK);
    EXPECT_GE(outcome.negotiated_version, TLS1_2_VERSION);
    ASSERT_TRUE(outcome.server_observed_sni.has_value());
    EXPECT_EQ(*outcome.server_observed_sni, "stream.binance.test");
}

TEST_F(TlsUtilsTest, TrustedCustomCaWorksAlongsideSystemCa) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "api.binance.test",
        .san = "DNS:api.binance.test",
    });

    TlsClientOptions opts;
    opts.use_system_ca = true;
    opts.ca_bundle_path = trusted_ca_pem_path_;

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(opts);

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "api.binance.test");
    EXPECT_FALSE(outcome.client_ec) << outcome.client_ec.message();
    EXPECT_EQ(outcome.client_verify_result, X509_V_OK);
}

TEST_F(TlsUtilsTest, BeastSslStreamWorksWithConfigureClientTlsSession) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "fstream.binance.test",
        .san = "DNS:fstream.binance.test",
    });

    std::optional<std::string> observed_sni;
    ssl::context server_ctx = make_test_server_context(leaf, TLS1_2_VERSION, 0, &observed_sni);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    asio::io_context ioc;
    tcp::acceptor acceptor(ioc, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
    const tcp::endpoint ep = acceptor.local_endpoint();

    ssl::stream<tcp::socket> server_stream(ioc, server_ctx);
    beast::ssl_stream<beast::tcp_stream> client_stream(ioc, client_ctx);

    boost::system::error_code cfg_ec;
    configure_client_tls_session(client_stream, "fstream.binance.test", cfg_ec);
    ASSERT_FALSE(cfg_ec) << cfg_ec.message();

    boost::system::error_code client_ec;
    boost::system::error_code server_ec;

    acceptor.async_accept(server_stream.next_layer(), [&](const boost::system::error_code& accept_ec) {
        ASSERT_FALSE(accept_ec);
        server_stream.async_handshake(ssl::stream_base::server,
                                      [&](const boost::system::error_code& hs_ec) {
                                          server_ec = hs_ec;
                                          if (hs_ec) {
                                              boost::system::error_code ignored;
                                              server_stream.next_layer().close(ignored);
                                          }
                                      });
    });

    beast::get_lowest_layer(client_stream).async_connect(ep, [&](const boost::system::error_code& conn_ec) {
        ASSERT_FALSE(conn_ec);
        client_stream.async_handshake(ssl::stream_base::client,
                                      [&](const boost::system::error_code& hs_ec) {
                                          client_ec = hs_ec;
                                          if (hs_ec) {
                                              beast::get_lowest_layer(client_stream).close();
                                          }
                                      });
    });

    ioc.run();
    EXPECT_FALSE(client_ec) << client_ec.message();
    EXPECT_FALSE(server_ec) << server_ec.message();
    ASSERT_TRUE(observed_sni.has_value());
    EXPECT_EQ(*observed_sni, "fstream.binance.test");
}

TEST_F(TlsUtilsTest, WildcardDnsSanMatchesSingleLabelAndRejectsNestedSubdomain) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "*.binance.test",
        .san = "DNS:*.binance.test",
    });

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto ok_outcome = run_loopback_handshake(client_ctx, server_ctx, "stream.binance.test");
    EXPECT_FALSE(ok_outcome.client_ec) << ok_outcome.client_ec.message();
    EXPECT_EQ(ok_outcome.client_verify_result, X509_V_OK);

    const auto nested_outcome = run_loopback_handshake(client_ctx, server_ctx, "a.b.binance.test");
    EXPECT_TRUE(nested_outcome.client_ec);
    EXPECT_NE(nested_outcome.client_verify_result, X509_V_OK);
}

TEST_F(TlsUtilsTest, TrustedIpv4SanSucceedsWithoutSendingSni) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "127.0.0.1",
        .san = "IP:127.0.0.1",
    });

    std::optional<std::string> observed_sni = "stale-value";
    ssl::context server_ctx = make_test_server_context(leaf, TLS1_2_VERSION, 0, &observed_sni);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "127.0.0.1", &observed_sni);
    EXPECT_FALSE(outcome.client_ec) << outcome.client_ec.message();
    EXPECT_EQ(outcome.client_verify_result, X509_V_OK);
    EXPECT_FALSE(outcome.server_observed_sni.has_value());
}

TEST_F(TlsUtilsTest, TrustedIpv6SanSucceedsUnbracketedAndBracketedWithoutSni) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "::1",
        .san = "IP:::1",
    });

    for (const std::string_view host : {std::string_view{"::1"}, std::string_view{"[::1]"}}) {
        std::optional<std::string> observed_sni = "stale-value";
        ssl::context server_ctx = make_test_server_context(leaf, TLS1_2_VERSION, 0, &observed_sni);
        ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

        const auto outcome = run_loopback_handshake(client_ctx, server_ctx, host, &observed_sni);
        EXPECT_FALSE(outcome.client_ec) << "host=" << host << " err=" << outcome.client_ec.message();
        EXPECT_EQ(outcome.client_verify_result, X509_V_OK);
        EXPECT_FALSE(outcome.server_observed_sni.has_value());
    }
}

TEST_F(TlsUtilsTest, UntrustedCertificateRejectedWithSystemCaOnly) {
    const auto leaf = make_leaf_cert(untrusted_ca_, LeafCertSpec{
        .common_name = "stream.binance.test",
        .san = "DNS:stream.binance.test",
    });

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(); // System CA only

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "stream.binance.test");
    EXPECT_TRUE(outcome.client_ec);
    EXPECT_NE(outcome.client_verify_result, X509_V_OK);
}

TEST_F(TlsUtilsTest, UntrustedCertificateRejectedWithWrongCustomCa) {
    const auto leaf = make_leaf_cert(untrusted_ca_, LeafCertSpec{
        .common_name = "stream.binance.test",
        .san = "DNS:stream.binance.test",
    });

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "stream.binance.test");
    EXPECT_TRUE(outcome.client_ec);
    EXPECT_NE(outcome.client_verify_result, X509_V_OK);
}

TEST_F(TlsUtilsTest, ExpiredCertificateIsRejected) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "stream.binance.test",
        .san = "DNS:stream.binance.test",
        .not_before_offset_sec = -172800, // -48h
        .not_after_offset_sec = -86400,   // -24h
    });

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "stream.binance.test");
    EXPECT_TRUE(outcome.client_ec);
    EXPECT_EQ(outcome.client_verify_result, X509_V_ERR_CERT_HAS_EXPIRED);
}

TEST_F(TlsUtilsTest, NotYetValidCertificateIsRejected) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "stream.binance.test",
        .san = "DNS:stream.binance.test",
        .not_before_offset_sec = 86400,  // +24h
        .not_after_offset_sec = 172800,  // +48h
    });

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "stream.binance.test");
    EXPECT_TRUE(outcome.client_ec);
    EXPECT_EQ(outcome.client_verify_result, X509_V_ERR_CERT_NOT_YET_VALID);
}

TEST_F(TlsUtilsTest, HostnameMismatchDnsSanIsRejected) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "other.binance.test",
        .san = "DNS:other.binance.test",
    });

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "stream.binance.test");
    EXPECT_TRUE(outcome.client_ec);
    EXPECT_EQ(outcome.client_verify_result, X509_V_ERR_HOSTNAME_MISMATCH);
}

TEST_F(TlsUtilsTest, IpMismatchIpv4AndIpv6SanAreRejected) {
    {
        const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
            .common_name = "127.0.0.2",
            .san = "IP:127.0.0.2",
        });
        ssl::context server_ctx = make_test_server_context(leaf);
        ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

        const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "127.0.0.1");
        EXPECT_TRUE(outcome.client_ec);
        EXPECT_EQ(outcome.client_verify_result, X509_V_ERR_IP_ADDRESS_MISMATCH);
    }
    {
        const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
            .common_name = "::2",
            .san = "IP:::2",
        });
        ssl::context server_ctx = make_test_server_context(leaf);
        ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

        const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "::1");
        EXPECT_TRUE(outcome.client_ec);
        EXPECT_EQ(outcome.client_verify_result, X509_V_ERR_IP_ADDRESS_MISMATCH);
    }
}

TEST_F(TlsUtilsTest, IpLiteralDoesNotMatchDnsSan) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "127.0.0.1",
        .san = "DNS:127.0.0.1",
    });

    ssl::context server_ctx = make_test_server_context(leaf);
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    const auto outcome = run_loopback_handshake(client_ctx, server_ctx, "127.0.0.1");
    EXPECT_TRUE(outcome.client_ec);
    EXPECT_EQ(outcome.client_verify_result, X509_V_ERR_IP_ADDRESS_MISMATCH);
}

TEST_F(TlsUtilsTest, NegotiatesBothTls12AndTls13) {
    const auto leaf = make_leaf_cert(trusted_ca_, LeafCertSpec{
        .common_name = "stream.binance.test",
        .san = "DNS:stream.binance.test",
    });

    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());

    {
        ssl::context tls12_server = make_test_server_context(leaf, TLS1_2_VERSION, TLS1_2_VERSION);
        const auto outcome = run_loopback_handshake(client_ctx, tls12_server, "stream.binance.test");
        EXPECT_FALSE(outcome.client_ec) << outcome.client_ec.message();
        EXPECT_FALSE(outcome.server_ec) << outcome.server_ec.message();
        EXPECT_EQ(outcome.negotiated_version, TLS1_2_VERSION);
    }
    {
        ssl::context tls13_server = make_test_server_context(leaf, TLS1_3_VERSION, TLS1_3_VERSION);
        const auto outcome = run_loopback_handshake(client_ctx, tls13_server, "stream.binance.test");
        EXPECT_FALSE(outcome.client_ec) << outcome.client_ec.message();
        EXPECT_FALSE(outcome.server_ec) << outcome.server_ec.message();
        EXPECT_EQ(outcome.negotiated_version, TLS1_3_VERSION);
    }
}

TEST_F(TlsUtilsTest, ReconfiguringSessionClearsPriorSniAndHostConstraint) {
    ssl::context client_ctx = make_client_tls_context(trusted_ca_only_options());
    asio::io_context ioc;
    ssl::stream<tcp::socket> stream(ioc, client_ctx);

    configure_client_tls_session(stream, "stream.binance.test");
    const char* sni_dns = ::SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name);
    ASSERT_NE(sni_dns, nullptr);
    EXPECT_EQ(std::string_view(sni_dns), "stream.binance.test");

    configure_client_tls_session(stream, "127.0.0.1");
    EXPECT_EQ(::SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name), nullptr);
}

// ============================================================================
// Property-Based Tests (Deterministic Seeded Generators, No External Deps)
// ============================================================================

std::string gen_dns_label(std::mt19937_64& rng) {
    static constexpr std::string_view kAlphaNum = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::uniform_int_distribution<std::size_t> len_dist(1, 12);
    std::uniform_int_distribution<std::size_t> char_dist(0, kAlphaNum.size() - 1);
    const std::size_t len = len_dist(rng);
    std::string label;
    label.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        label.push_back(kAlphaNum[char_dist(rng)]);
    }
    return label;
}

std::string gen_dns_hostname(std::mt19937_64& rng) {
    std::uniform_int_distribution<int> label_count_dist(1, 4);
    const int count = label_count_dist(rng);
    std::string host = gen_dns_label(rng);
    for (int i = 1; i < count; ++i) {
        host.push_back('.');
        host += gen_dns_label(rng);
    }
    return host;
}

std::string gen_ipv4(std::mt19937_64& rng) {
    std::uniform_int_distribution<unsigned int> octet(0, 255);
    return std::to_string(octet(rng)) + "." + std::to_string(octet(rng)) + "." +
           std::to_string(octet(rng)) + "." + std::to_string(octet(rng));
}

std::string gen_ipv6(std::mt19937_64& rng) {
    std::uniform_int_distribution<unsigned int> group(0, 0xFFFFU);
    asio::ip::address_v6::bytes_type bytes{};
    for (std::size_t i = 0; i < 8; ++i) {
        const unsigned int g = group(rng);
        bytes[2 * i] = static_cast<unsigned char>((g >> 8U) & 0xFFU);
        bytes[2 * i + 1] = static_cast<unsigned char>(g & 0xFFU);
    }
    return asio::ip::make_address_v6(bytes).to_string();
}

TEST(TlsUtilsPropertyTest, HostClassificationInvariantsAndSessionConsistency) {
    std::mt19937_64 rng(0x715060120260001ULL);
    ssl::context ctx = make_client_tls_context();
    asio::io_context ioc;
    ssl::stream<tcp::socket> stream(ioc, ctx);

    std::size_t dns_count = 0;
    std::size_t ipv4_count = 0;
    std::size_t ipv6_count = 0;
    std::size_t bracketed_ipv6_count = 0;
    std::size_t invalid_count = 0;

    for (int i = 0; i < 200; ++i) {
        // 1. DNS hostname invariants
        {
            const std::string dns = gen_dns_hostname(rng);
            const auto id = classify_tls_host(dns);
            ASSERT_TRUE(id.has_value()) << "dns=" << dns;
            EXPECT_EQ(id->kind, TlsHostKind::DnsName);
            EXPECT_TRUE(id->send_sni);
            EXPECT_EQ(id->host, dns);
            // Idempotence
            EXPECT_EQ(classify_tls_host(id->host), id);

            boost::system::error_code ec;
            configure_client_tls_session(stream, dns, ec);
            ASSERT_FALSE(ec) << ec.message();
            const char* sni = ::SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name);
            ASSERT_NE(sni, nullptr);
            EXPECT_EQ(std::string_view(sni), dns);
            ++dns_count;
        }

        // 2. IPv4 invariants (RFC 6066: no SNI)
        {
            const std::string ip4 = gen_ipv4(rng);
            const auto id = classify_tls_host(ip4);
            ASSERT_TRUE(id.has_value()) << "ip4=" << ip4;
            EXPECT_EQ(id->kind, TlsHostKind::IpAddress);
            EXPECT_FALSE(id->send_sni);
            EXPECT_EQ(id->host, ip4);
            EXPECT_EQ(classify_tls_host(id->host), id);

            boost::system::error_code ec;
            configure_client_tls_session(stream, ip4, ec);
            ASSERT_FALSE(ec) << ec.message();
            EXPECT_EQ(::SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name), nullptr);
            ++ipv4_count;
        }

        // 3. IPv6 & bracketed IPv6 equivalence + idempotence (RFC 6066: no SNI)
        {
            const std::string ip6 = gen_ipv6(rng);
            const std::string bracketed = "[" + ip6 + "]";
            const auto id_plain = classify_tls_host(ip6);
            const auto id_bracketed = classify_tls_host(bracketed);
            ASSERT_TRUE(id_plain.has_value()) << "ip6=" << ip6;
            ASSERT_TRUE(id_bracketed.has_value()) << "bracketed=" << bracketed;
            EXPECT_EQ(id_plain, id_bracketed);
            EXPECT_EQ(id_plain->kind, TlsHostKind::IpAddress);
            EXPECT_FALSE(id_plain->send_sni);
            EXPECT_EQ(classify_tls_host(id_bracketed->host), id_plain);

            boost::system::error_code ec;
            configure_client_tls_session(stream, bracketed, ec);
            ASSERT_FALSE(ec) << ec.message();
            EXPECT_EQ(::SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name), nullptr);
            ++ipv6_count;
            ++bracketed_ipv6_count;
        }

        // 4. Structured invalid mutations are always rejected by both classify and configure
        {
            const std::string base = gen_dns_hostname(rng);
            const std::string ip6_base = gen_ipv6(rng);
            std::string mutated;
            switch (i % 10) {
                case 0: mutated = base + ":443"; break;
                case 1: mutated = " " + base; break;
                case 2: mutated = "[" + base + "]"; break;
                case 3: mutated = base + '\0' + "evil"; break;
                case 4: mutated = base + '\n'; break;
                case 5: mutated = ip6_base + "%0"; break;
                case 6: mutated = "[" + ip6_base + "%0]"; break;
                case 7: mutated = base + "_bad"; break;
                case 8: mutated = "-" + base; break;
                case 9: mutated = base + "\xC3\xA9"; break;
                default: break;
            }
            EXPECT_FALSE(classify_tls_host(mutated).has_value());
            boost::system::error_code ec;
            configure_client_tls_session(stream, mutated, ec);
            EXPECT_EQ(ec, asio::error::invalid_argument);
            ++invalid_count;
        }
    }

    // Non-vacuity checks
    EXPECT_EQ(dns_count, 200U);
    EXPECT_EQ(ipv4_count, 200U);
    EXPECT_EQ(ipv6_count, 200U);
    EXPECT_EQ(bracketed_ipv6_count, 200U);
    EXPECT_EQ(invalid_count, 200U);
}

} // namespace
} // namespace QuantXCore::utils
