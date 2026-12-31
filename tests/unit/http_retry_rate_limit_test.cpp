#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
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
#include <type_traits>
#include <utility>
#include <variant>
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

#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/BinanceRestClient.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/utils/HttpRetryPolicy.hpp"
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
using QuantXCore::utils::classify_http_status;
using QuantXCore::utils::compute_retry_delay;
using QuantXCore::utils::HttpErrorCategory;
using QuantXCore::utils::HttpRequestPhase;
using QuantXCore::utils::HttpRetryPolicy;
using QuantXCore::utils::HttpsError;
using QuantXCore::utils::HttpsErrorCode;
using QuantXCore::utils::HttpsRequest;
using QuantXCore::utils::HttpTimeoutConfig;
using QuantXCore::utils::is_retryable_http_status;
using QuantXCore::utils::is_retryable_transport_error;
using QuantXCore::utils::is_valid_http_retry_policy;
using QuantXCore::utils::parse_binance_rate_limit_headers;
using QuantXCore::utils::parse_retry_after_header;
using QuantXCore::utils::parse_retry_after_value;
using QuantXCore::utils::RateLimitInfo;
using QuantXCore::utils::validate_http_retry_policy;
using quantxcore::data::BinanceRestClient;
using quantxcore::data::RestError;
using quantxcore::data::RestErrorCode;
using quantxcore::execution::BinanceOmsClient;
using quantxcore::execution::OmsError;
using quantxcore::execution::OmsErrorCode;
using quantxcore::execution::OrderRequest;
using quantxcore::execution::OrderSide;
using quantxcore::execution::OrderType;

// Compile-time aggregate compatibility checks
static_assert(std::is_aggregate_v<RestError>, "RestError must remain an aggregate");
static_assert(std::is_aggregate_v<OmsError>, "OmsError must remain an aggregate");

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
        throw std::runtime_error("Failed to initialize test CA cert");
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
        throw std::runtime_error("Failed to sign test CA cert");
    }
    return TestCertKeyPair{std::move(cert), std::move(key)};
}

TestCertKeyPair make_test_leaf(const TestCertKeyPair& ca,
                               const std::string& dns_name,
                               long serial) {
    EvpPkeyPtr key = make_test_ec_key();
    X509Ptr cert(::X509_new());
    if (!cert ||
        ::X509_set_version(cert.get(), 2) != 1 ||
        ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), serial) != 1 ||
        ::X509_time_adj_ex(::X509_getm_notBefore(cert.get()), 0, -3600, nullptr) == nullptr ||
        ::X509_time_adj_ex(::X509_getm_notAfter(cert.get()), 0, 86400, nullptr) == nullptr ||
        ::X509_set_pubkey(cert.get(), key.get()) != 1) {
        throw std::runtime_error("Failed to initialize test leaf cert");
    }

    X509_NAME* name = ::X509_get_subject_name(cert.get());
    if (::X509_NAME_add_entry_by_txt(
            name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(dns_name.c_str()),
            static_cast<int>(dns_name.size()), -1, 0) != 1 ||
        ::X509_set_issuer_name(cert.get(), ::X509_get_subject_name(ca.cert.get())) != 1) {
        throw std::runtime_error("Failed to set test leaf subject/issuer");
    }

    const std::string san = "DNS:" + dns_name;
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_basic_constraints, "critical,CA:FALSE");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_key_usage, "critical,digitalSignature");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_ext_key_usage, "serverAuth");
    add_test_x509_ext(ca.cert.get(), cert.get(), NID_subject_alt_name, san.c_str());

    if (::X509_sign(cert.get(), ca.key.get(), ::EVP_sha256()) == 0) {
        throw std::runtime_error("Failed to sign test leaf cert");
    }
    return TestCertKeyPair{std::move(cert), std::move(key)};
}

std::string to_pem(X509* cert) {
    BioPtr bio(::BIO_new(::BIO_s_mem()));
    if (!bio || ::PEM_write_bio_X509(bio.get(), cert) != 1) {
        throw std::runtime_error("PEM_write_bio_X509 failed");
    }
    char* data = nullptr;
    const long len = ::BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(len));
}

std::string to_pem(EVP_PKEY* key) {
    BioPtr bio(::BIO_new(::BIO_s_mem()));
    if (!bio || ::PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        throw std::runtime_error("PEM_write_bio_PrivateKey failed");
    }
    char* data = nullptr;
    const long len = ::BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(len));
}

struct TempCaFile {
    std::filesystem::path path;

    explicit TempCaFile(const std::string& pem) {
        static std::atomic<std::uint64_t> counter{0};
        path = std::filesystem::temp_directory_path() /
               ("quantxcore_retry_ca_" + std::to_string(::getpid()) + "_" +
                std::to_string(++counter) + ".pem");
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << pem;
    }

    ~TempCaFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

enum class ScriptedBehavior {
    NormalResponse,
    DropConnectionBeforeResponse,
    StallBeforeResponse,
    RespondAndStallTlsShutdown,
};

struct ScriptedResponse {
    bool drop_connection_before_response{false};
    unsigned int status{200};
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    ScriptedBehavior behavior{ScriptedBehavior::NormalResponse};
};

struct RecordedRequest {
    std::string method;
    std::string target;
};

/// Offline local TLS server serving a scripted sequence of responses, drops, or stalls.
class ScriptedTlsServer {
public:
    ScriptedTlsServer(const std::string& server_cert_pem,
                      const std::string& server_key_pem,
                      std::vector<ScriptedResponse> responses)
        : ssl_ctx_(ssl::context::tls_server),
          acceptor_(ioc_, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)),
          responses_(responses.begin(), responses.end()) {
        ssl_ctx_.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 |
                             ssl::context::no_sslv3 | ssl::context::no_tlsv1 |
                             ssl::context::no_tlsv1_1);
        ssl_ctx_.use_certificate_chain(asio::buffer(server_cert_pem));
        ssl_ctx_.use_private_key(asio::buffer(server_key_pem), ssl::context::pem);

        port_ = std::to_string(acceptor_.local_endpoint().port());
        do_accept();
        thread_ = std::thread([this] { ioc_.run(); });
    }

    ~ScriptedTlsServer() {
        stop();
    }

    void stop() {
        bool expected = false;
        if (!stopping_.compare_exchange_strong(expected, true)) {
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

    [[nodiscard]] const std::string& port() const noexcept { return port_; }

    [[nodiscard]] std::size_t request_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return recorded_.size();
    }

    [[nodiscard]] bool wait_for_requests(std::size_t expected_count,
                                         std::chrono::milliseconds timeout = 2000ms) const {
        std::unique_lock<std::mutex> lock(mu_);
        return req_cv_.wait_for(lock, timeout, [&] { return recorded_.size() >= expected_count; });
    }

    [[nodiscard]] std::size_t accepted_connections() const noexcept {
        return accepted_connections_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::vector<RecordedRequest> recorded_requests() const {
        std::lock_guard<std::mutex> lock(mu_);
        return recorded_;
    }

private:
    void do_accept() {
        acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
            if (ec || stopping_.load(std::memory_order_acquire)) {
                return;
            }
            accepted_connections_.fetch_add(1, std::memory_order_release);
            handle_connection(std::move(socket));
            if (!stopping_.load(std::memory_order_acquire)) {
                do_accept();
            }
        });
    }

    void handle_connection(tcp::socket socket) {
        // Bound blocking reads on stalled test connections so teardown can never hang.
        timeval tv{};
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        ScriptedResponse next_resp;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!responses_.empty()) {
                next_resp = responses_.front();
                if (responses_.size() > 1) {
                    responses_.pop_front();
                }
            }
        }

        const ScriptedBehavior effective_behavior =
            next_resp.drop_connection_before_response
                ? ScriptedBehavior::DropConnectionBeforeResponse
                : next_resp.behavior;

        boost::system::error_code ec;
        ssl::stream<tcp::socket> stream(std::move(socket), ssl_ctx_);
        stream.handshake(ssl::stream_base::server, ec);
        if (ec) {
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
            recorded_.push_back(RecordedRequest{
                std::string(req.method_string()),
                std::string(req.target()),
            });
        }
        req_cv_.notify_all();

        if (effective_behavior == ScriptedBehavior::DropConnectionBeforeResponse) {
            boost::system::error_code close_ec;
            beast::get_lowest_layer(stream).shutdown(tcp::socket::shutdown_both, close_ec);
            beast::get_lowest_layer(stream).close(close_ec);
            return;
        }

        if (effective_behavior == ScriptedBehavior::StallBeforeResponse) {
            char discard[64];
            stream.read_some(asio::buffer(discard), ec);
            return;
        }

        http::response<http::string_body> res;
        res.version(11);
        res.result(next_resp.status);
        res.set(http::field::content_type, "application/json");
        res.set(http::field::connection, "close");
        for (const auto& [name, value] : next_resp.headers) {
            res.insert(name, value);
        }
        res.body() = next_resp.body;
        res.prepare_payload();

        http::write(stream, res, ec);

        if (effective_behavior == ScriptedBehavior::RespondAndStallTlsShutdown) {
            // Do not send TLS close_notify; keep socket open until client closes TCP connection.
            char discard[64];
            while (!ec && !stopping_.load(std::memory_order_acquire)) {
                beast::get_lowest_layer(stream).read_some(asio::buffer(discard), ec);
            }
            return;
        }

        stream.shutdown(ec);
    }

    asio::io_context ioc_;
    ssl::context ssl_ctx_;
    tcp::acceptor acceptor_;
    std::string port_;
    std::atomic<bool> stopping_{false};
    std::atomic<std::size_t> accepted_connections_{0};

    mutable std::mutex mu_;
    mutable std::condition_variable req_cv_;
    std::deque<ScriptedResponse> responses_;
    std::vector<RecordedRequest> recorded_;
    std::thread thread_;
};

const std::string kValidDepthSnapshotBody =
    R"({"lastUpdateId":1027024,"bids":[["50000.00","1.50000000"]],"asks":[["50001.00","2.00000000"]]})";

const std::string kValidAccountBody =
    R"({"balances":[{"asset":"USDT","free":"1234.56","locked":"0.00"}]})";

const std::string kValidOrderBody =
    R"({"symbol":"BTCUSDT","orderId":42,"clientOrderId":"cid-retry-42","status":"NEW","executedQty":"0.00000000","cummulativeQuoteQty":"0.00000000"})";

std::string extract_query_param(std::string_view target, std::string_view key) {
    const auto qpos = target.find('?');
    if (qpos == std::string_view::npos) {
        return {};
    }
    std::string_view query = target.substr(qpos + 1);
    while (!query.empty()) {
        const auto amp = query.find('&');
        const std::string_view part =
            (amp == std::string_view::npos) ? query : query.substr(0, amp);
        const auto eq = part.find('=');
        if (eq != std::string_view::npos && part.substr(0, eq) == key) {
            return std::string(part.substr(eq + 1));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        query.remove_prefix(amp + 1);
    }
    return {};
}

std::string strip_signature_param(std::string_view target) {
    const auto qpos = target.find('?');
    if (qpos == std::string_view::npos) {
        return {};
    }
    const std::string_view query = target.substr(qpos + 1);
    const std::string_view marker = "&signature=";
    const auto spos = query.find(marker);
    if (spos == std::string_view::npos) {
        return {};
    }
    return std::string(query.substr(0, spos));
}

// ============================================================================
// Pure Unit & Property-Based Tests
// ============================================================================

TEST(HttpRetryPolicyTest, AggregateCompatibilityAndErrorEnumPreservation) {
    RestError rest_err{
        RestErrorCode::HttpError,
        "test",
        503U,
        std::nullopt,
        std::nullopt,
    };
    EXPECT_EQ(rest_err.code, RestErrorCode::HttpError);
    EXPECT_EQ(rest_err.http_status, 503U);
    EXPECT_FALSE(rest_err.http_category.has_value());
    EXPECT_FALSE(rest_err.retry_after.has_value());
    EXPECT_FALSE(rest_err.rate_limit.has_value());
    EXPECT_EQ(rest_err.attempts, 0U);

    OmsError oms_err{
        OmsErrorCode::HttpError,
        "test",
        429U,
        -1003LL,
        std::nullopt,
    };
    EXPECT_EQ(oms_err.code, OmsErrorCode::HttpError);
    EXPECT_EQ(oms_err.http_status, 429U);
    EXPECT_EQ(oms_err.exchange_code, -1003LL);
    EXPECT_FALSE(oms_err.http_category.has_value());
    EXPECT_FALSE(oms_err.retry_after.has_value());
    EXPECT_FALSE(oms_err.rate_limit.has_value());
    EXPECT_EQ(oms_err.attempts, 0U);

    EXPECT_EQ(QuantXCore::utils::to_string(HttpErrorCategory::RateLimited), "RateLimited");
    EXPECT_EQ(QuantXCore::utils::to_string(HttpErrorCategory::IpBanned), "IpBanned");
    EXPECT_EQ(QuantXCore::utils::to_string(HttpErrorCategory::ServerError), "ServerError");
    EXPECT_EQ(QuantXCore::utils::to_string(HttpErrorCategory::ClientError), "ClientError");
    EXPECT_EQ(QuantXCore::utils::to_string(HttpErrorCategory::UnexpectedStatus), "UnexpectedStatus");
}

TEST(HttpRetryPolicyTest, ClassifyHttpStatusExhaustivePartitionProperty) {
    for (unsigned int status = 0; status <= 999; ++status) {
        const auto cat = classify_http_status(status);
        const bool retryable = is_retryable_http_status(status);
        if (status == 429U) {
            EXPECT_EQ(cat, HttpErrorCategory::RateLimited);
            EXPECT_TRUE(retryable);
        } else if (status == 418U) {
            EXPECT_EQ(cat, HttpErrorCategory::IpBanned);
            EXPECT_FALSE(retryable);
        } else if (status >= 500U && status <= 599U) {
            EXPECT_EQ(cat, HttpErrorCategory::ServerError);
            EXPECT_TRUE(retryable);
        } else if (status >= 400U && status <= 499U) {
            EXPECT_EQ(cat, HttpErrorCategory::ClientError);
            EXPECT_FALSE(retryable);
        } else {
            EXPECT_EQ(cat, HttpErrorCategory::UnexpectedStatus);
            EXPECT_FALSE(retryable);
        }
    }
    EXPECT_EQ(classify_http_status(std::numeric_limits<unsigned int>::max()),
              HttpErrorCategory::UnexpectedStatus);
    EXPECT_FALSE(is_retryable_http_status(std::numeric_limits<unsigned int>::max()));
}

TEST(HttpRetryPolicyTest, RetryableTransportErrorClassification) {
    for (const auto phase : {
             HttpRequestPhase::DnsResolve,
             HttpRequestPhase::TcpConnect,
             HttpRequestPhase::TlsHandshake,
             HttpRequestPhase::HttpWrite,
             HttpRequestPhase::HttpRead,
         }) {
        EXPECT_TRUE(is_retryable_transport_error(HttpsError{HttpsErrorCode::NetworkError, phase, ""}));
        EXPECT_TRUE(is_retryable_transport_error(HttpsError{HttpsErrorCode::TimeoutError, phase, ""}));
        EXPECT_FALSE(is_retryable_transport_error(HttpsError{HttpsErrorCode::TlsError, phase, ""}));
        EXPECT_FALSE(is_retryable_transport_error(HttpsError{HttpsErrorCode::CancelledError, phase, ""}));
    }

    // Init-phase failures are NEVER retryable regardless of error code.
    EXPECT_FALSE(is_retryable_transport_error(
        HttpsError{HttpsErrorCode::NetworkError, HttpRequestPhase::Init, ""}));
    EXPECT_FALSE(is_retryable_transport_error(
        HttpsError{HttpsErrorCode::TimeoutError, HttpRequestPhase::Init, ""}));
    EXPECT_FALSE(is_retryable_transport_error(
        HttpsError{HttpsErrorCode::TlsError, HttpRequestPhase::Init, ""}));
    EXPECT_FALSE(is_retryable_transport_error(
        HttpsError{HttpsErrorCode::CancelledError, HttpRequestPhase::Init, ""}));
}

TEST(HttpRetryPolicyTest, RetryAfterAndRateLimitHeaderParsingProperties) {
    std::mt19937_64 rng(0x5EED1234ULL);
    constexpr std::uint64_t kMaxSafeSeconds =
        static_cast<std::uint64_t>(std::numeric_limits<std::chrono::milliseconds::rep>::max()) /
        1000ULL;

    auto randomize_case = [&rng](std::string s) {
        std::uniform_int_distribution<int> bit(0, 1);
        for (char& c : s) {
            if (c >= 'a' && c <= 'z' && bit(rng) == 1) {
                c = static_cast<char>(c - ('a' - 'A'));
            } else if (c >= 'A' && c <= 'Z' && bit(rng) == 1) {
                c = static_cast<char>(c + ('a' - 'A'));
            }
        }
        return s;
    };

    std::uniform_int_distribution<std::uint64_t> small_sec(0, 86400);
    std::uniform_int_distribution<std::uint64_t> large_sec(0, kMaxSafeSeconds);

    for (int i = 0; i < 200; ++i) {
        const std::uint64_t sec = (i % 2 == 0) ? small_sec(rng) : large_sec(rng);
        const std::string padded = " \t " + std::to_string(sec) + "\t  ";
        const auto parsed = parse_retry_after_value(padded);
        ASSERT_TRUE(parsed.has_value()) << "sec=" << sec;
        EXPECT_EQ(parsed->count(), static_cast<std::int64_t>(sec * 1000ULL));

        const std::vector<std::pair<std::string, std::string>> headers{
            {randomize_case("Retry-After"), padded},
            {randomize_case("X-MBX-USED-WEIGHT-1M"), " " + std::to_string(sec % 1200) + " "},
            {randomize_case("X-MBX-ORDER-COUNT-10S"), std::to_string(sec % 50)},
        };
        const auto ra = parse_retry_after_header(headers);
        ASSERT_TRUE(ra.has_value());
        EXPECT_EQ(*ra, *parsed);

        const auto rl = parse_binance_rate_limit_headers(headers);
        ASSERT_TRUE(rl.has_value());
        EXPECT_EQ(rl->used_weight_1m, sec % 1200);
        EXPECT_EQ(rl->order_count_10s, sec % 50);
    }

    // Malformed & overflow Retry-After values must return nullopt without throwing.
    const std::vector<std::string> invalid_values{
        "",
        "   \t  ",
        "-1",
        "+5",
        "1.5",
        "10s",
        "abc",
        "Wed, 21 Oct 2015 07:28:00 GMT",
        std::to_string(kMaxSafeSeconds + 1ULL),
        "18446744073709551615",
        "18446744073709551616",
        "999999999999999999999999999999",
    };
    for (const auto& bad : invalid_values) {
        EXPECT_FALSE(parse_retry_after_value(bad).has_value()) << "value=" << bad;
    }

    // Empty / non-matching headers return nullopt for rate limit info.
    EXPECT_FALSE(parse_binance_rate_limit_headers({{"Content-Type", "application/json"}}).has_value());
    EXPECT_FALSE(parse_binance_rate_limit_headers({{"X-MBX-USED-WEIGHT-1M", "-5"}}).has_value());
}

TEST(HttpRetryPolicyTest, PolicyValidationBoundsAndConsistency) {
    // Default policy is valid and has max_retries == 0.
    const HttpRetryPolicy def{};
    EXPECT_EQ(def.max_retries, 0U);
    EXPECT_TRUE(is_valid_http_retry_policy(def));
    EXPECT_NO_THROW(validate_http_retry_policy(def));

    auto expect_invalid = [](const HttpRetryPolicy& p) {
        EXPECT_FALSE(is_valid_http_retry_policy(p));
        EXPECT_THROW(validate_http_retry_policy(p), std::invalid_argument);
    };

    {
        HttpRetryPolicy p;
        p.max_retries = HttpRetryPolicy::kMaxAllowedRetries + 1U;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.base_backoff = 0ms;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.base_backoff = -10ms;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.base_backoff = 500ms;
        p.max_backoff = 400ms;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.max_backoff = HttpRetryPolicy::kMaxAllowedBackoff + 1ms;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.max_retry_after = -1ms;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.max_retry_after = HttpRetryPolicy::kMaxAllowedRetryAfter + 1ms;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.backoff_multiplier = 0.5;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.backoff_multiplier = std::numeric_limits<double>::quiet_NaN();
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.backoff_multiplier = std::numeric_limits<double>::infinity();
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.backoff_multiplier = HttpRetryPolicy::kMaxAllowedBackoffMultiplier + 0.1;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.jitter_ratio = -0.01;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.jitter_ratio = 1.01;
        expect_invalid(p);
    }
    {
        HttpRetryPolicy p;
        p.jitter_ratio = std::numeric_limits<double>::quiet_NaN();
        expect_invalid(p);
    }
}

TEST(HttpRetryPolicyTest, ComputeRetryDelayOverflowSafeAndNoTightLoopProperty) {
    std::mt19937_64 rng(0xC0FFEEULL);
    std::uniform_int_distribution<std::int64_t> base_dist(1, 5000);
    std::uniform_int_distribution<std::int64_t> max_extra_dist(0, 60000);
    std::uniform_int_distribution<std::int64_t> ra_max_dist(0, 60000);
    std::uniform_real_distribution<double> mult_dist(1.0, 10.0);
    std::uniform_real_distribution<double> jitter_dist(0.0, 1.0);

    const std::vector<std::uint32_t> attempts{
        0U, 1U, 2U, 5U, 10U, 50U, 1000U, std::numeric_limits<std::uint32_t>::max(),
    };
    const std::vector<double> jitter_units{
        0.0, 0.25, 0.5, 0.75, 1.0, -10.0, 10.0, std::numeric_limits<double>::quiet_NaN(),
    };

    for (int trial = 0; trial < 200; ++trial) {
        HttpRetryPolicy policy;
        policy.max_retries = 5U;
        policy.base_backoff = std::chrono::milliseconds(base_dist(rng));
        policy.max_backoff = policy.base_backoff + std::chrono::milliseconds(max_extra_dist(rng));
        policy.max_retry_after = std::chrono::milliseconds(ra_max_dist(rng));
        policy.backoff_multiplier = mult_dist(rng);
        policy.jitter_ratio = jitter_dist(rng);
        ASSERT_TRUE(is_valid_http_retry_policy(policy));

        for (const auto attempt : attempts) {
            for (const double ju : jitter_units) {
                const auto d_no_ra = compute_retry_delay(policy, attempt, std::nullopt, ju);
                EXPECT_GE(d_no_ra, 1ms);
                EXPECT_LE(d_no_ra, policy.max_backoff);

                // Retry-After: 0 must NEVER produce a 0ms tight loop.
                const auto d_zero_ra = compute_retry_delay(policy, attempt, 0ms, ju);
                EXPECT_GE(d_zero_ra, 1ms);
                EXPECT_LE(d_zero_ra, policy.max_backoff);

                // Valid positive Retry-After <= max_retry_after is honored as a lower bound.
                const auto d_max_ra =
                    compute_retry_delay(policy, attempt, policy.max_retry_after, ju);
                EXPECT_GE(d_max_ra, 1ms);
                EXPECT_GE(d_max_ra, policy.max_retry_after);
                EXPECT_LE(d_max_ra, std::max(policy.max_backoff, policy.max_retry_after));
            }
        }

        // Deterministic monotonicity when jitter_ratio == 0.
        policy.jitter_ratio = 0.0;
        std::chrono::milliseconds prev = 1ms;
        for (std::uint32_t a = 0; a < 12; ++a) {
            const auto d = compute_retry_delay(policy, a, std::nullopt, 0.5);
            EXPECT_GE(d, prev);
            EXPECT_LE(d, policy.max_backoff);
            prev = d;
        }
    }
}

TEST(HttpRetryPolicyTest, DuplicateHeaderParsingTakesConservativeMax) {
    // Duplicate Retry-After headers: conservative max among valid entries.
    EXPECT_EQ(
        parse_retry_after_header({{"Retry-After", "2"}, {"retry-after", "7"}}),
        7000ms);
    EXPECT_EQ(
        parse_retry_after_header({{"Retry-After", "invalid"}, {"Retry-After", "5"}}),
        5000ms);
    EXPECT_EQ(
        parse_retry_after_header({{"Retry-After", "5"}, {"Retry-After", "999999999999999999999999"}}),
        5000ms);
    EXPECT_FALSE(
        parse_retry_after_header({{"Retry-After", "-1"}, {"Retry-After", "abc"}}).has_value());

    // Duplicate Binance rate-limit headers: conservative max among valid entries.
    const auto rl = parse_binance_rate_limit_headers({
        {"X-MBX-USED-WEIGHT-1M", "100"},
        {"x-mbx-used-weight-1m", "450"},
        {"X-MBX-USED-WEIGHT-1M", "not-a-number"},
        {"X-MBX-USED-WEIGHT", "20"},
        {"X-MBX-USED-WEIGHT", "80"},
        {"X-MBX-ORDER-COUNT-10S", "3"},
        {"X-MBX-ORDER-COUNT-10S", "9"},
        {"X-MBX-ORDER-COUNT-1M", "bad"},
        {"X-MBX-ORDER-COUNT-1M", "42"},
        {"X-MBX-ORDER-COUNT-1D", "500"},
        {"X-MBX-ORDER-COUNT-1D", "120"},
    });
    ASSERT_TRUE(rl.has_value());
    EXPECT_EQ(rl->used_weight_1m, 450ULL);
    EXPECT_EQ(rl->used_weight, 80ULL);
    EXPECT_EQ(rl->order_count_10s, 9ULL);
    EXPECT_EQ(rl->order_count_1m, 42ULL);
    EXPECT_EQ(rl->order_count_1d, 500ULL);
}

TEST(HttpRetryPolicyTest, ComputeRetryDelayNearOneMultiplierMaxAttemptIsFastAndBounded) {
    HttpRetryPolicy policy;
    policy.max_retries = 5U;
    policy.base_backoff = 10ms;
    policy.max_backoff = 60'000ms;
    policy.backoff_multiplier = 1.0 + 1e-12;
    policy.jitter_ratio = 0.0;
    ASSERT_TRUE(is_valid_http_retry_policy(policy));

    const auto start = std::chrono::steady_clock::now();
    const auto delay = compute_retry_delay(
        policy, std::numeric_limits<std::uint32_t>::max(), std::nullopt, 0.5);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_LT(elapsed, 50ms);
    EXPECT_GE(delay, policy.base_backoff);
    EXPECT_LE(delay, policy.max_backoff);

    // Exception-safe jitter sampler always yields finite values in [0.0, 1.0].
    for (int i = 0; i < 128; ++i) {
        const double u = QuantXCore::utils::sample_retry_jitter_unit();
        EXPECT_TRUE(std::isfinite(u));
        EXPECT_GE(u, 0.0);
        EXPECT_LE(u, 1.0);
    }
}

TEST(HttpRetryPolicyTest, InvalidPolicyRejectedByAllClientConstructors) {
    HttpRetryPolicy invalid_policy;
    invalid_policy.max_retries = HttpRetryPolicy::kMaxAllowedRetries + 1U;

    EXPECT_THROW(
        BinanceRestClient(
            TradingConfig{MarketType::Spot, Environment::SpotTestnet},
            HttpTimeoutConfig{},
            invalid_policy),
        std::invalid_argument);
    EXPECT_THROW(
        BinanceRestClient(
            "testnet.binance.vision", "443", "/api/v3/depth", HttpTimeoutConfig{}, invalid_policy),
        std::invalid_argument);
    EXPECT_THROW(
        BinanceOmsClient(
            "key",
            "secret",
            TradingConfig{MarketType::Spot, Environment::SpotTestnet},
            HttpTimeoutConfig{},
            invalid_policy),
        std::invalid_argument);
    EXPECT_THROW(
        BinanceOmsClient(
            "key", "secret", "testnet.binance.vision", "443", HttpTimeoutConfig{}, invalid_policy),
        std::invalid_argument);
}

// ============================================================================
// Offline TLS Integration Tests
// ============================================================================

class OfflineTlsRetryFixture : public ::testing::Test {
protected:
    void SetUp() override {
        ca_ = make_test_ca("QuantXCore Retry Test CA", 1001);
        leaf_ = make_test_leaf(ca_, "api.binance.com", 1002);
        untrusted_ca_ = make_test_ca("Untrusted CA", 2001);

        ca_pem_ = to_pem(ca_.cert.get());
        untrusted_ca_pem_ = to_pem(untrusted_ca_.cert.get());
        leaf_cert_pem_ = to_pem(leaf_.cert.get());
        leaf_key_pem_ = to_pem(leaf_.key.get());

        ca_file_ = std::make_unique<TempCaFile>(ca_pem_);
        untrusted_ca_file_ = std::make_unique<TempCaFile>(untrusted_ca_pem_);
    }

    std::unique_ptr<BinanceRestClient> make_rest_client(
        const std::string& port,
        std::optional<HttpRetryPolicy> retry_policy = std::nullopt,
        bool trusted_ca = true,
        HttpTimeoutConfig timeouts = HttpTimeoutConfig{2000ms, 2000ms, 2000ms, 2000ms, 2000ms, 200ms}) {
        quantxcore::data::detail::RestClientConnectionOverride ov;
        ov.connect_host = "127.0.0.1";
        ov.connect_port = port;
        ov.tls_server_host = "api.binance.com";
        ov.ca_bundle_path = trusted_ca ? ca_file_->path : untrusted_ca_file_->path;
        ov.use_system_ca = false;
        ov.timeouts = timeouts;
        ov.retry_policy = retry_policy;
        return quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::Production}, std::move(ov));
    }

    std::unique_ptr<BinanceOmsClient> make_oms_client(
        const std::string& port,
        std::optional<HttpRetryPolicy> retry_policy = std::nullopt,
        bool trusted_ca = true,
        HttpTimeoutConfig timeouts = HttpTimeoutConfig{2000ms, 2000ms, 2000ms, 2000ms, 2000ms, 200ms}) {
        quantxcore::execution::detail::OmsClientConnectionOverride ov;
        ov.connect_host = "127.0.0.1";
        ov.connect_port = port;
        ov.tls_server_host = "api.binance.com";
        ov.ca_bundle_path = trusted_ca ? ca_file_->path : untrusted_ca_file_->path;
        ov.use_system_ca = false;
        ov.timeouts = timeouts;
        ov.retry_policy = retry_policy;
        return quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test-api-key",
            "test-api-secret",
            TradingConfig{MarketType::Spot, Environment::Production},
            std::move(ov));
    }

    TestCertKeyPair ca_;
    TestCertKeyPair leaf_;
    TestCertKeyPair untrusted_ca_;
    std::string ca_pem_;
    std::string untrusted_ca_pem_;
    std::string leaf_cert_pem_;
    std::string leaf_key_pem_;
    std::unique_ptr<TempCaFile> ca_file_;
    std::unique_ptr<TempCaFile> untrusted_ca_file_;
};

TEST_F(OfflineTlsRetryFixture, DefaultPolicyDoesNotRetryAndCapturesHeaders) {
    ScriptedTlsServer server(
        leaf_cert_pem_,
        leaf_key_pem_,
        {
            ScriptedResponse{
                false,
                429,
                R"({"code":-1003,"msg":"Too much request weight used"})",
                {
                    {"Retry-After", "5"},
                    {"X-MBX-USED-WEIGHT-1M", "1200"},
                    {"X-MBX-ORDER-COUNT-10S", "45"},
                    {"X-MBX-ORDER-COUNT-1M", "150"},
                    {"X-MBX-ORDER-COUNT-1D", "900"},
                },
            },
        });

    auto client = make_rest_client(server.port());
    EXPECT_EQ(client->retry_policy().max_retries, 0U);

    const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
    ASSERT_FALSE(res.ok());
    EXPECT_EQ(server.request_count(), 1U);

    const auto& err = res.error();
    EXPECT_EQ(err.code, RestErrorCode::HttpError);
    EXPECT_EQ(err.http_status, 429U);
    EXPECT_EQ(err.exchange_code, -1003LL);
    EXPECT_EQ(err.http_category, HttpErrorCategory::RateLimited);
    ASSERT_TRUE(err.retry_after.has_value());
    EXPECT_EQ(*err.retry_after, 5000ms);
    ASSERT_TRUE(err.rate_limit.has_value());
    EXPECT_EQ(err.rate_limit->used_weight_1m, 1200ULL);
    EXPECT_EQ(err.rate_limit->order_count_10s, 45ULL);
    EXPECT_EQ(err.rate_limit->order_count_1m, 150ULL);
    EXPECT_EQ(err.rate_limit->order_count_1d, 900ULL);
    EXPECT_EQ(err.attempts, 1U);
}

TEST_F(OfflineTlsRetryFixture, NeverRetries418ClientErrorOrUnexpectedStatus) {
    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 5ms;
    policy.max_backoff = 20ms;
    policy.jitter_ratio = 0.0;

    // 418 IpBanned: never retried, preserves Retry-After and rate-limit headers.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{
                    false,
                    418,
                    R"({"code":-1003,"msg":"IP banned"})",
                    {{"Retry-After", "120"}, {"X-MBX-USED-WEIGHT-1M", "2400"}},
                },
            });
        auto client = make_rest_client(server.port(), policy);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_FALSE(res.ok());
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_EQ(res.error().code, RestErrorCode::HttpError);
        EXPECT_EQ(res.error().http_status, 418U);
        EXPECT_EQ(res.error().http_category, HttpErrorCategory::IpBanned);
        EXPECT_EQ(res.error().retry_after, 120000ms);
        ASSERT_TRUE(res.error().rate_limit.has_value());
        EXPECT_EQ(res.error().rate_limit->used_weight_1m, 2400ULL);
        EXPECT_EQ(res.error().attempts, 1U);
    }

    // 400 ClientError: never retried.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {ScriptedResponse{false, 400, R"({"code":-1100,"msg":"Illegal characters"})", {}}});
        auto client = make_rest_client(server.port(), policy);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_FALSE(res.ok());
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_EQ(res.error().http_category, HttpErrorCategory::ClientError);
        EXPECT_EQ(res.error().attempts, 1U);
    }

    // 302 UnexpectedStatus: never retried.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {ScriptedResponse{false, 302, "", {}}});
        auto client = make_rest_client(server.port(), policy);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_FALSE(res.ok());
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_EQ(res.error().http_category, HttpErrorCategory::UnexpectedStatus);
        EXPECT_EQ(res.error().attempts, 1U);
    }
}

TEST_F(OfflineTlsRetryFixture, RetriesOn5xx429AndTransientNetworkThenSucceeds) {
    ScriptedTlsServer server(
        leaf_cert_pem_,
        leaf_key_pem_,
        {
            ScriptedResponse{false, 503, R"({"msg":"Service Unavailable"})", {}},
            ScriptedResponse{
                false, 429, R"({"code":-1003,"msg":"Rate limited"})", {{"Retry-After", "0"}}},
            ScriptedResponse{true, 0, "", {}},  // Drop TCP connection mid-response (transient NetworkError)
            ScriptedResponse{false, 200, kValidDepthSnapshotBody, {{"X-MBX-USED-WEIGHT-1M", "10"}}},
        });

    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 5ms;
    policy.max_backoff = 20ms;
    policy.jitter_ratio = 0.0;

    auto client = make_rest_client(server.port(), policy);
    const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
    ASSERT_TRUE(res.ok()) << res.error().message;
    EXPECT_EQ(res.value().last_update_id, 1027024ULL);
    EXPECT_EQ(server.request_count(), 4U);
}

TEST_F(OfflineTlsRetryFixture, StopsAtConfiguredMaxRetriesLimit) {
    ScriptedTlsServer server(
        leaf_cert_pem_,
        leaf_key_pem_,
        {ScriptedResponse{false, 503, R"({"msg":"down"})", {{"X-MBX-USED-WEIGHT-1M", "77"}}}});

    HttpRetryPolicy policy;
    policy.max_retries = 2;
    policy.base_backoff = 5ms;
    policy.max_backoff = 20ms;
    policy.jitter_ratio = 0.0;

    auto client = make_rest_client(server.port(), policy);
    const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
    ASSERT_FALSE(res.ok());
    EXPECT_EQ(server.request_count(), 3U);  // 1 initial + 2 retries
    EXPECT_EQ(res.error().code, RestErrorCode::HttpError);
    EXPECT_EQ(res.error().http_status, 503U);
    EXPECT_EQ(res.error().http_category, HttpErrorCategory::ServerError);
    EXPECT_EQ(res.error().attempts, 3U);
    ASSERT_TRUE(res.error().rate_limit.has_value());
    EXPECT_EQ(res.error().rate_limit->used_weight_1m, 77ULL);
}

TEST_F(OfflineTlsRetryFixture, MalformedAndOverflowRetryAfterFallsBackWithoutTightLoop) {
    ScriptedTlsServer server(
        leaf_cert_pem_,
        leaf_key_pem_,
        {
            ScriptedResponse{false, 429, R"({"msg":"bad"})", {{"Retry-After", "not-a-number"}}},
            ScriptedResponse{
                false, 429, R"({"msg":"overflow"})", {{"Retry-After", "999999999999999999999999"}}},
            ScriptedResponse{
                false, 429, R"({"msg":"ms-overflow"})", {{"Retry-After", "9223372036854776"}}},
        });

    HttpRetryPolicy policy;
    policy.max_retries = 2;
    policy.base_backoff = 10ms;
    policy.max_backoff = 30ms;
    policy.jitter_ratio = 0.0;

    auto client = make_rest_client(server.port(), policy);
    const auto start = std::chrono::steady_clock::now();
    const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    ASSERT_FALSE(res.ok());
    EXPECT_EQ(server.request_count(), 3U);
    EXPECT_EQ(res.error().http_category, HttpErrorCategory::RateLimited);
    EXPECT_FALSE(res.error().retry_after.has_value());
    EXPECT_EQ(res.error().attempts, 3U);
    // Backoffs: 10ms + 20ms = 30ms; verify no tight 0ms loop.
    EXPECT_GE(elapsed, 20ms);
}

TEST_F(OfflineTlsRetryFixture, FailsFastWhen429RetryAfterExceedsConfiguredMax) {
    ScriptedTlsServer server(
        leaf_cert_pem_,
        leaf_key_pem_,
        {
            ScriptedResponse{
                false,
                429,
                R"({"code":-1003,"msg":"Way too many requests"})",
                {{"Retry-After", "60"}, {"X-MBX-USED-WEIGHT-1M", "1500"}},
            },
            ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
        });

    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 5ms;
    policy.max_backoff = 50ms;
    policy.max_retry_after = 500ms;
    policy.jitter_ratio = 0.0;

    auto client = make_rest_client(server.port(), policy);
    const auto start = std::chrono::steady_clock::now();
    const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    ASSERT_FALSE(res.ok());
    EXPECT_LT(elapsed, 1000ms);
    EXPECT_EQ(server.request_count(), 1U);
    EXPECT_EQ(res.error().code, RestErrorCode::HttpError);
    EXPECT_EQ(res.error().http_status, 429U);
    EXPECT_EQ(res.error().http_category, HttpErrorCategory::RateLimited);
    ASSERT_TRUE(res.error().retry_after.has_value());
    EXPECT_EQ(*res.error().retry_after, 60000ms);
    ASSERT_TRUE(res.error().rate_limit.has_value());
    EXPECT_EQ(res.error().rate_limit->used_weight_1m, 1500ULL);
    EXPECT_EQ(res.error().attempts, 1U);
}

TEST_F(OfflineTlsRetryFixture, NeverRetriesTlsErrorsOrInitPhaseFailures) {
    // Untrusted CA => TlsError, must not retry even with max_retries = 3.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}}});

        HttpRetryPolicy policy;
        policy.max_retries = 3;
        policy.base_backoff = 5ms;
        policy.max_backoff = 20ms;
        policy.jitter_ratio = 0.0;

        auto client = make_rest_client(server.port(), policy, /*trusted_ca=*/false);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, RestErrorCode::TlsError);
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_EQ(server.accepted_connections(), 1U);
    }

    // Init-phase failure (invalid timeout config) via execute_https_with_retry => never retried.
    {
        auto ssl_ctx = QuantXCore::utils::make_client_tls_context(
            QuantXCore::utils::TlsClientOptions{ca_file_->path, false});
        HttpRetryPolicy policy;
        policy.max_retries = 3;
        policy.base_backoff = 5ms;
        policy.max_backoff = 20ms;

        std::uint32_t factory_calls = 0;
        auto make_bad_req = [&factory_calls]() {
            ++factory_calls;
            HttpsRequest req;
            req.connect_host = "127.0.0.1";
            req.connect_port = "443";
            req.tls_host = "api.binance.com";
            req.host_header = "api.binance.com";
            req.target = "/api/v3/depth";
            req.timeouts.dns_timeout = 0ms;  // Triggers Init-phase failure
            return req;
        };

        const auto outcome = QuantXCore::utils::execute_https_with_retry(
            ssl_ctx, make_bad_req, policy, /*retry_eligible=*/true);
        ASSERT_TRUE(std::holds_alternative<HttpsError>(outcome.result));
        const auto& err = std::get<HttpsError>(outcome.result);
        EXPECT_EQ(err.code, HttpsErrorCode::NetworkError);
        EXPECT_EQ(err.phase, HttpRequestPhase::Init);
        EXPECT_EQ(outcome.attempts, 1U);
        EXPECT_EQ(factory_calls, 1U);
    }
}

TEST_F(OfflineTlsRetryFixture, SignedGetOperationsRegenerateTimestampAndSignaturePerAttempt) {
    HttpRetryPolicy policy;
    policy.max_retries = 2;
    policy.base_backoff = 10ms;
    policy.max_backoff = 30ms;
    policy.jitter_ratio = 0.0;

    // 1. get_account_balance()
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"busy"})", {}},
                ScriptedResponse{false, 429, R"({"msg":"slow down"})", {{"Retry-After", "0"}}},
                ScriptedResponse{false, 200, kValidAccountBody, {}},
            });

        auto client = make_oms_client(server.port(), policy);
        const auto res = client->get_account_balance("USDT");
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_DOUBLE_EQ(res.value(), 1234.56);

        const auto reqs = server.recorded_requests();
        ASSERT_EQ(reqs.size(), 3U);

        std::vector<std::int64_t> timestamps;
        std::set<std::string> signatures;
        for (const auto& r : reqs) {
            EXPECT_EQ(r.method, "GET");
            const std::string ts_str = extract_query_param(r.target, "timestamp");
            const std::string sig = extract_query_param(r.target, "signature");
            const std::string unsigned_query = strip_signature_param(r.target);
            ASSERT_FALSE(ts_str.empty());
            ASSERT_FALSE(sig.empty());
            EXPECT_EQ(sig, BinanceOmsClient::hmac_sha256("test-api-secret", unsigned_query));
            timestamps.push_back(std::stoll(ts_str));
            signatures.insert(sig);
        }
        EXPECT_LT(timestamps[0], timestamps[1]);
        EXPECT_LT(timestamps[1], timestamps[2]);
        EXPECT_EQ(signatures.size(), 3U);
    }

    // 2. query_order()
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 502, R"({"msg":"bad gateway"})", {}},
                ScriptedResponse{false, 503, R"({"msg":"unavailable"})", {}},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });

        auto client = make_oms_client(server.port(), policy);
        const auto res = client->query_order("BTCUSDT", 42);
        ASSERT_TRUE(res.success) << res.raw_response;
        EXPECT_EQ(res.order_id, 42);

        const auto reqs = server.recorded_requests();
        ASSERT_EQ(reqs.size(), 3U);

        std::vector<std::int64_t> timestamps;
        std::set<std::string> signatures;
        for (const auto& r : reqs) {
            EXPECT_EQ(r.method, "GET");
            const std::string ts_str = extract_query_param(r.target, "timestamp");
            const std::string sig = extract_query_param(r.target, "signature");
            const std::string unsigned_query = strip_signature_param(r.target);
            ASSERT_FALSE(ts_str.empty());
            ASSERT_FALSE(sig.empty());
            EXPECT_EQ(sig, BinanceOmsClient::hmac_sha256("test-api-secret", unsigned_query));
            timestamps.push_back(std::stoll(ts_str));
            signatures.insert(sig);
        }
        EXPECT_LT(timestamps[0], timestamps[1]);
        EXPECT_LT(timestamps[1], timestamps[2]);
        EXPECT_EQ(signatures.size(), 3U);
    }
}

TEST_F(OfflineTlsRetryFixture, PlaceOrderAndCancelOrderAreStrictlySingleAttempt) {
    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 5ms;
    policy.max_backoff = 20ms;
    policy.jitter_ratio = 0.0;

    // place_order() on 503 -> must NEVER retry.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{
                    false, 503, R"({"msg":"temp error"})", {{"X-MBX-ORDER-COUNT-10S", "12"}}},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });

        auto client = make_oms_client(server.port(), policy);
        OrderRequest req;
        req.symbol = "BTCUSDT";
        req.side = OrderSide::BUY;
        req.type = OrderType::MARKET;
        req.quantity = 0.001;

        const auto res = client->place_order(req);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::HttpError);
        EXPECT_EQ(res.error->http_status, 503U);
        EXPECT_EQ(res.error->http_category, HttpErrorCategory::ServerError);
        EXPECT_EQ(res.error->attempts, 1U);
        ASSERT_TRUE(res.error->rate_limit.has_value());
        EXPECT_EQ(res.error->rate_limit->order_count_10s, 12ULL);
    }

    // cancel_order() on 429 and connection drop -> must NEVER retry.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{
                    false, 429, R"({"code":-1003,"msg":"rate limit"})", {{"Retry-After", "1"}}},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });

        auto client = make_oms_client(server.port(), policy);
        const auto res = client->cancel_order("BTCUSDT", 42);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::HttpError);
        EXPECT_EQ(res.error->http_category, HttpErrorCategory::RateLimited);
        EXPECT_EQ(res.error->retry_after, 1000ms);
        EXPECT_EQ(res.error->attempts, 1U);
    }

    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{true, 0, "", {}},  // Transient network drop
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });

        auto client = make_oms_client(server.port(), policy);
        const auto res = client->cancel_order("BTCUSDT", 42);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::NetworkError);
        EXPECT_EQ(res.error->attempts, 1U);
    }
}

TEST_F(OfflineTlsRetryFixture, CancellationDuringRetryDelayViaStopTokenAndCancelAll) {
    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 5000ms;  // Long delay that must be interrupted promptly
    policy.max_backoff = 10000ms;
    policy.jitter_ratio = 0.0;

    // 1. Pre-cancelled stop_token -> 0 attempts.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}}});
        auto client = make_rest_client(server.port(), policy);
        std::stop_source stop_src;
        stop_src.request_stop();

        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5, stop_src.get_token());
        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 0U);
        EXPECT_EQ(server.request_count(), 0U);
    }

    // 2. stop_token cancelled during retry delay -> prompt CancelledError, 1 attempt.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"retry me"})", {}},
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        auto client = make_rest_client(server.port(), policy);
        std::stop_source stop_src;

        std::thread canceller([&] {
            while (server.request_count() < 1U) {
                std::this_thread::sleep_for(5ms);
            }
            std::this_thread::sleep_for(30ms);
            stop_src.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5, stop_src.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_LT(elapsed, 1500ms);
    }

    // 3. client.cancel_all() during retry delay -> prompt CancelledError, 1 attempt,
    //    and subsequent request on same client still succeeds.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"retry me"})", {}},
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        auto client = make_rest_client(server.port(), policy);

        std::thread canceller([&] {
            while (server.request_count() < 1U) {
                std::this_thread::sleep_for(5ms);
            }
            std::this_thread::sleep_for(30ms);
            client->cancel_all();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_LT(elapsed, 1500ms);

        // Subsequent request after cancel_all() succeeds cleanly.
        const auto follow_up = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_TRUE(follow_up.ok()) << follow_up.error().message;
        EXPECT_EQ(follow_up.value().last_update_id, 1027024ULL);
    }

    // 4. OMS client.cancel_all() during retry delay on signed GET.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"retry me"})", {}},
                ScriptedResponse{false, 200, kValidAccountBody, {}},
            });
        auto client = make_oms_client(server.port(), policy);

        std::thread canceller([&] {
            while (server.request_count() < 1U) {
                std::this_thread::sleep_for(5ms);
            }
            std::this_thread::sleep_for(30ms);
            client->cancel_all();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->get_account_balance("USDT");
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, OmsErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_LT(elapsed, 1500ms);
    }
}

TEST_F(OfflineTlsRetryFixture, SetRetryPolicyRejectsInvalidAndPreservesPrevious) {
    ScriptedTlsServer server(
        leaf_cert_pem_,
        leaf_key_pem_,
        {ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}}});

    HttpRetryPolicy valid_policy;
    valid_policy.max_retries = 2;
    valid_policy.base_backoff = 25ms;
    valid_policy.max_backoff = 100ms;

    auto rest_client = make_rest_client(server.port(), valid_policy);
    auto oms_client = make_oms_client(server.port(), valid_policy);

    HttpRetryPolicy invalid_policy;
    invalid_policy.base_backoff = 0ms;

    EXPECT_THROW(rest_client->set_retry_policy(invalid_policy), std::invalid_argument);
    EXPECT_EQ(rest_client->retry_policy(), valid_policy);

    EXPECT_THROW(oms_client->set_retry_policy(invalid_policy), std::invalid_argument);
    EXPECT_EQ(oms_client->retry_policy(), valid_policy);
}

TEST_F(OfflineTlsRetryFixture, CancellationDuringTlsShutdownOnNon200ReturnsCancelledError) {
    HttpRetryPolicy policy;
    policy.max_retries = 2;
    policy.base_backoff = 5ms;
    policy.max_backoff = 20ms;
    policy.jitter_ratio = 0.0;

    HttpTimeoutConfig timeouts{2000ms, 2000ms, 2000ms, 2000ms, 2000ms, 5000ms};

    // 1. Cancel via stop_token during stalled TLS shutdown of a retryable 503 response.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{
                    false,
                    503,
                    R"({"msg":"Service Unavailable"})",
                    {},
                    ScriptedBehavior::RespondAndStallTlsShutdown,
                },
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        auto client = make_rest_client(server.port(), policy, true, timeouts);
        std::stop_source stop_src;

        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests(1, 2000ms));
            std::this_thread::sleep_for(30ms);
            stop_src.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5, stop_src.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_LT(elapsed, 1500ms);
    }

    // 2. Cancel via cancel_all() during stalled TLS shutdown of a retryable 503 response.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{
                    false,
                    503,
                    R"({"msg":"Service Unavailable"})",
                    {},
                    ScriptedBehavior::RespondAndStallTlsShutdown,
                },
                ScriptedResponse{false, 200, kValidAccountBody, {}},
            });
        auto client = make_oms_client(server.port(), policy, true, timeouts);

        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests(1, 2000ms));
            std::this_thread::sleep_for(30ms);
            client->cancel_all();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->get_account_balance("USDT");
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, OmsErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_EQ(server.request_count(), 1U);
        EXPECT_LT(elapsed, 1500ms);
    }
}

TEST_F(OfflineTlsRetryFixture, CancellationDuringAttempt2ViaStopTokenAndCancelAll) {
    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 10ms;
    policy.max_backoff = 50ms;
    policy.jitter_ratio = 0.0;

    HttpTimeoutConfig timeouts{2000ms, 2000ms, 2000ms, 2000ms, 5000ms, 200ms};

    // 1. Cancel attempt 2 via stop_token.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"try again"})", {}},
                ScriptedResponse{false, 200, "", {}, ScriptedBehavior::StallBeforeResponse},
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        auto client = make_rest_client(server.port(), policy, true, timeouts);
        std::stop_source stop_src;

        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests(2, 2000ms));
            std::this_thread::sleep_for(30ms);
            stop_src.request_stop();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5, stop_src.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 2U);
        EXPECT_EQ(server.request_count(), 2U);
        EXPECT_LT(elapsed, 1500ms);
    }

    // 2. Cancel attempt 2 via client.cancel_all().
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"try again"})", {}},
                ScriptedResponse{false, 200, "", {}, ScriptedBehavior::StallBeforeResponse},
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        auto client = make_rest_client(server.port(), policy, true, timeouts);

        std::thread canceller([&] {
            ASSERT_TRUE(server.wait_for_requests(2, 2000ms));
            std::this_thread::sleep_for(30ms);
            client->cancel_all();
        });

        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        canceller.join();

        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 2U);
        EXPECT_EQ(server.request_count(), 2U);
        EXPECT_LT(elapsed, 1500ms);
    }
}

TEST_F(OfflineTlsRetryFixture, RetriesOnTimeoutErrorThenSucceeds) {
    HttpRetryPolicy policy;
    policy.max_retries = 2;
    policy.base_backoff = 10ms;
    policy.max_backoff = 30ms;
    policy.jitter_ratio = 0.0;

    HttpTimeoutConfig timeouts{2000ms, 2000ms, 2000ms, 2000ms, 80ms, 200ms};

    // 1. BinanceRestClient recovers after read TimeoutError on attempt 1.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 200, "", {}, ScriptedBehavior::StallBeforeResponse},
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        auto client = make_rest_client(server.port(), policy, true, timeouts);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_EQ(res.value().last_update_id, 1027024ULL);
        EXPECT_EQ(server.request_count(), 2U);
    }

    // 2. BinanceOmsClient signed GET recovers after read TimeoutError on attempt 1.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 200, "", {}, ScriptedBehavior::StallBeforeResponse},
                ScriptedResponse{false, 200, kValidAccountBody, {}},
            });
        auto client = make_oms_client(server.port(), policy, true, timeouts);
        const auto res = client->get_account_balance("USDT");
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_DOUBLE_EQ(res.value(), 1234.56);
        EXPECT_EQ(server.request_count(), 2U);
    }
}

TEST_F(OfflineTlsRetryFixture, RetryAfterBoundaryAndExceededMaxGating) {
    // 1. Exact boundary: Retry-After == max_retry_after (0s == 0ms) retries with positive floor.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 429, R"({"msg":"rl"})", {{"Retry-After", "0"}}},
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        HttpRetryPolicy policy;
        policy.max_retries = 1;
        policy.base_backoff = 10ms;
        policy.max_backoff = 50ms;
        policy.max_retry_after = 0ms;
        policy.jitter_ratio = 0.0;

        auto client = make_rest_client(server.port(), policy);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_EQ(server.request_count(), 2U);
    }

    // 2. Exact boundary: Retry-After == max_retry_after (1s == 1000ms) retries and honors ~1s wait.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 429, R"({"msg":"rl"})", {{"Retry-After", "1"}}},
                ScriptedResponse{false, 200, kValidDepthSnapshotBody, {}},
            });
        HttpRetryPolicy policy;
        policy.max_retries = 1;
        policy.base_backoff = 10ms;
        policy.max_backoff = 50ms;
        policy.max_retry_after = 1000ms;
        policy.jitter_ratio = 0.0;

        auto client = make_rest_client(server.port(), policy);
        const auto start = std::chrono::steady_clock::now();
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_EQ(server.request_count(), 2U);
        EXPECT_GE(elapsed, 900ms);
    }

    // 3. max_retries == 0 with Retry-After > max_retry_after: no retry available,
    //    so retry_after_exceeded_max must remain false (no misleading fail-fast message).
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 429, R"({"msg":"rl"})", {{"Retry-After", "60"}}},
            });
        HttpRetryPolicy policy;
        policy.max_retries = 0;
        policy.max_retry_after = 500ms;

        auto client = make_rest_client(server.port(), policy);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_EQ(res.error().retry_after, 60000ms);
        EXPECT_EQ(res.error().message.find("exceeds configured max_retry_after"), std::string::npos);
    }

    // 4. Final attempt (retries exhausted) returns 429 with Retry-After > max_retry_after:
    //    no retry available, so retry_after_exceeded_max must remain false.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"busy"})", {}},
                ScriptedResponse{false, 429, R"({"msg":"rl"})", {{"Retry-After", "60"}}},
            });
        HttpRetryPolicy policy;
        policy.max_retries = 1;
        policy.base_backoff = 5ms;
        policy.max_backoff = 20ms;
        policy.max_retry_after = 500ms;
        policy.jitter_ratio = 0.0;

        auto client = make_rest_client(server.port(), policy);
        const auto res = client->fetch_order_book_snapshot("BTCUSDT", 5);
        ASSERT_FALSE(res.ok());
        EXPECT_EQ(res.error().attempts, 2U);
        EXPECT_EQ(res.error().retry_after, 60000ms);
        EXPECT_EQ(res.error().message.find("exceeds configured max_retry_after"), std::string::npos);
    }
}

TEST_F(OfflineTlsRetryFixture, PlaceOrderAndCancelOrderSingleAttemptAcrossAllRetryableFailures) {
    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 5ms;
    policy.max_backoff = 20ms;
    policy.max_retry_after = 500ms;
    policy.jitter_ratio = 0.0;

    HttpTimeoutConfig short_read_timeouts{2000ms, 2000ms, 2000ms, 2000ms, 80ms, 200ms};

    OrderRequest order_req;
    order_req.symbol = "BTCUSDT";
    order_req.side = OrderSide::BUY;
    order_req.type = OrderType::MARKET;
    order_req.quantity = 0.001;

    // place_order() on 429 (with Retry-After > max_retry_after): single attempt, no fail-fast note.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 429, R"({"code":-1003,"msg":"rl"})", {{"Retry-After", "60"}}},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });
        auto client = make_oms_client(server.port(), policy);
        const auto res = client->place_order(order_req);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::HttpError);
        EXPECT_EQ(res.error->http_category, HttpErrorCategory::RateLimited);
        EXPECT_EQ(res.error->retry_after, 60000ms);
        EXPECT_EQ(res.error->attempts, 1U);
        EXPECT_EQ(res.error->message.find("exceeds configured max_retry_after"), std::string::npos);
    }

    // place_order() on transient network drop: single attempt.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{true, 0, "", {}},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });
        auto client = make_oms_client(server.port(), policy);
        const auto res = client->place_order(order_req);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::NetworkError);
        EXPECT_EQ(res.error->attempts, 1U);
    }

    // place_order() on TimeoutError: single attempt.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 200, "", {}, ScriptedBehavior::StallBeforeResponse},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });
        auto client = make_oms_client(server.port(), policy, true, short_read_timeouts);
        const auto res = client->place_order(order_req);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::TimeoutError);
        EXPECT_EQ(res.error->attempts, 1U);
    }

    // cancel_order() on 503: single attempt.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 503, R"({"msg":"unavailable"})", {}},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });
        auto client = make_oms_client(server.port(), policy);
        const auto res = client->cancel_order("BTCUSDT", 42);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::HttpError);
        EXPECT_EQ(res.error->http_category, HttpErrorCategory::ServerError);
        EXPECT_EQ(res.error->attempts, 1U);
    }

    // cancel_order() on TimeoutError: single attempt.
    {
        ScriptedTlsServer server(
            leaf_cert_pem_,
            leaf_key_pem_,
            {
                ScriptedResponse{false, 200, "", {}, ScriptedBehavior::StallBeforeResponse},
                ScriptedResponse{false, 200, kValidOrderBody, {}},
            });
        auto client = make_oms_client(server.port(), policy, true, short_read_timeouts);
        const auto res = client->cancel_order("BTCUSDT", 42);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(server.request_count(), 1U);
        ASSERT_TRUE(res.error.has_value());
        EXPECT_EQ(res.error->code, OmsErrorCode::TimeoutError);
        EXPECT_EQ(res.error->attempts, 1U);
    }
}

TEST_F(OfflineTlsRetryFixture,
       OperationAbortedFromStoppedOrShutdownDnsResolverFailsFastWithoutRetryOrBackoff) {
    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 500ms;
    policy.max_backoff = 2000ms;
    policy.max_retry_after = 5000ms;
    policy.jitter_ratio = 0.0;

    const HttpTimeoutConfig timeouts{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};

    // 1. Direct execute_https_with_retry() submitted to an already-stopped DnsResolverService.
    {
        auto stopped_resolver = std::make_shared<QuantXCore::utils::DnsResolverService>(
            /*worker_count=*/1,
            /*max_queue_size=*/4,
            [](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
                return boost::system::error_code(boost::asio::error::host_not_found);
            });
        stopped_resolver->shutdown();

        ssl::context ssl_ctx(ssl::context::tls_client);
        std::uint32_t factory_calls = 0;

        const auto start = std::chrono::steady_clock::now();
        const auto outcome = QuantXCore::utils::execute_https_with_retry(
            ssl_ctx,
            [&]() {
                ++factory_calls;
                HttpsRequest req;
                req.method = http::verb::get;
                req.connect_host = "stopped-resolver.invalid";
                req.connect_port = "443";
                req.tls_host = "api.binance.com";
                req.host_header = "api.binance.com";
                req.target = "/api/v3/depth?symbol=BTCUSDT&limit=10";
                req.timeouts = timeouts;
                return req;
            },
            policy,
            /*retry_eligible=*/true,
            std::stop_token{},
            /*registry=*/nullptr,
            stopped_resolver.get());
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(std::holds_alternative<HttpsError>(outcome.result));
        const auto& err = std::get<HttpsError>(outcome.result);
        EXPECT_EQ(err.code, HttpsErrorCode::CancelledError);
        EXPECT_EQ(err.phase, HttpRequestPhase::DnsResolve);
        EXPECT_EQ(outcome.attempts, 1U);
        EXPECT_EQ(factory_calls, 1U);
        EXPECT_LT(elapsed, 350ms);
    }

    // 2. Read-only REST (fetch_order_book_snapshot) and OMS (get_account_balance, query_order)
    //    submitted to an already-stopped DnsResolverService must fail fast with CancelledError,
    //    attempts == 1, and zero backoff sleep.
    {
        auto stopped_resolver = std::make_shared<QuantXCore::utils::DnsResolverService>(
            /*worker_count=*/1,
            /*max_queue_size=*/4,
            [](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
                return boost::system::error_code(boost::asio::error::host_not_found);
            });
        stopped_resolver->shutdown();

        quantxcore::data::detail::RestClientConnectionOverride rest_ov;
        rest_ov.connect_host = "stopped-rest.invalid";
        rest_ov.connect_port = "443";
        rest_ov.tls_server_host = "api.binance.com";
        rest_ov.ca_bundle_path = ca_file_->path;
        rest_ov.use_system_ca = false;
        rest_ov.timeouts = timeouts;
        rest_ov.retry_policy = policy;
        rest_ov.custom_dns_resolver = stopped_resolver;
        auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::Production}, std::move(rest_ov));

        const auto rest_start = std::chrono::steady_clock::now();
        const auto rest_res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        const auto rest_elapsed = std::chrono::steady_clock::now() - rest_start;
        ASSERT_TRUE(rest_res.has_error());
        EXPECT_EQ(rest_res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(rest_res.error().attempts, 1U);
        EXPECT_LT(rest_elapsed, 350ms);

        quantxcore::execution::detail::OmsClientConnectionOverride oms_ov;
        oms_ov.connect_host = "stopped-oms.invalid";
        oms_ov.connect_port = "443";
        oms_ov.tls_server_host = "api.binance.com";
        oms_ov.ca_bundle_path = ca_file_->path;
        oms_ov.use_system_ca = false;
        oms_ov.timeouts = timeouts;
        oms_ov.retry_policy = policy;
        oms_ov.custom_dns_resolver = stopped_resolver;
        auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test-api-key",
            "test-api-secret",
            TradingConfig{MarketType::Spot, Environment::Production},
            std::move(oms_ov));

        const auto bal_start = std::chrono::steady_clock::now();
        const auto bal_res = oms_client->get_account_balance("USDT");
        const auto bal_elapsed = std::chrono::steady_clock::now() - bal_start;
        ASSERT_TRUE(bal_res.has_error());
        EXPECT_EQ(bal_res.error().code, OmsErrorCode::CancelledError);
        EXPECT_EQ(bal_res.error().attempts, 1U);
        EXPECT_LT(bal_elapsed, 350ms);

        const auto query_start = std::chrono::steady_clock::now();
        const auto query_res = oms_client->query_order("BTCUSDT", 42);
        const auto query_elapsed = std::chrono::steady_clock::now() - query_start;
        EXPECT_FALSE(query_res.success);
        ASSERT_TRUE(query_res.error.has_value());
        EXPECT_EQ(query_res.error->code, OmsErrorCode::CancelledError);
        EXPECT_EQ(query_res.error->attempts, 1U);
        EXPECT_LT(query_elapsed, 350ms);
    }

    // 3. Queued DNS job aborted mid-flight by DnsResolverService::shutdown() must fail fast
    //    with CancelledError, attempts == 1, and zero backoff sleep.
    {
        std::mutex mu;
        std::condition_variable cv;
        bool release_worker = false;
        std::promise<void> worker_entered;
        auto worker_entered_future = worker_entered.get_future();

        auto resolver = std::make_shared<QuantXCore::utils::DnsResolverService>(
            /*worker_count=*/1,
            /*max_queue_size=*/8,
            [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
                worker_entered.set_value();
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 10s, [&] { return release_worker; });
                return boost::system::error_code(boost::asio::error::host_not_found);
            });

        asio::io_context blocker_ioc;
        auto blocker_job = resolver->submit(
            blocker_ioc,
            "blocker.invalid",
            "443",
            [](boost::system::error_code, std::vector<tcp::endpoint>) {});
        ASSERT_NE(blocker_job, nullptr);
        ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

        quantxcore::data::detail::RestClientConnectionOverride rest_ov;
        rest_ov.connect_host = "queued-abort-rest.invalid";
        rest_ov.connect_port = "443";
        rest_ov.tls_server_host = "api.binance.com";
        rest_ov.ca_bundle_path = ca_file_->path;
        rest_ov.use_system_ca = false;
        rest_ov.timeouts = timeouts;
        rest_ov.retry_policy = policy;
        rest_ov.custom_dns_resolver = resolver;
        auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::Production}, std::move(rest_ov));

        std::optional<RestError> rest_err;
        std::chrono::steady_clock::duration rest_elapsed{};
        std::thread rest_thread([&] {
            const auto start = std::chrono::steady_clock::now();
            const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
            rest_elapsed = std::chrono::steady_clock::now() - start;
            if (res.has_error()) {
                rest_err = res.error();
            }
        });

        std::this_thread::sleep_for(40ms);
        std::thread shutdown_thread([&] { resolver->shutdown(); });

        rest_thread.join();

        ASSERT_TRUE(rest_err.has_value());
        EXPECT_EQ(rest_err->code, RestErrorCode::CancelledError);
        EXPECT_EQ(rest_err->attempts, 1U);
        EXPECT_LT(rest_elapsed, 400ms);

        blocker_job->abandon();
        {
            std::lock_guard<std::mutex> lock(mu);
            release_worker = true;
        }
        cv.notify_all();
        shutdown_thread.join();
    }
}

TEST_F(OfflineTlsRetryFixture,
       OmsQueuedDnsJobsAbortedMidFlightByResolverShutdownFailFastWithoutRetry) {
    using QuantXCore::utils::detail::dns_resolver_pending_queue_size_for_test;

    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 500ms;
    policy.max_backoff = 2000ms;
    policy.max_retry_after = 5000ms;
    policy.jitter_ratio = 0.0;

    const HttpTimeoutConfig timeouts{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};

    std::mutex mu;
    std::condition_variable cv;
    bool release_worker = false;
    std::promise<void> worker_entered;
    auto worker_entered_future = worker_entered.get_future();

    auto resolver = std::make_shared<QuantXCore::utils::DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/8,
        [&](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            worker_entered.set_value();
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, 10s, [&] { return release_worker; });
            return boost::system::error_code(boost::asio::error::host_not_found);
        });

    asio::io_context blocker_ioc;
    auto blocker_job = resolver->submit(
        blocker_ioc,
        "blocker-oms.invalid",
        "443",
        [](boost::system::error_code, std::vector<tcp::endpoint>) {});
    ASSERT_NE(blocker_job, nullptr);
    ASSERT_EQ(worker_entered_future.wait_for(2s), std::future_status::ready);

    quantxcore::execution::detail::OmsClientConnectionOverride oms_ov;
    oms_ov.connect_host = "queued-abort-oms.invalid";
    oms_ov.connect_port = "443";
    oms_ov.tls_server_host = "api.binance.com";
    oms_ov.ca_bundle_path = ca_file_->path;
    oms_ov.use_system_ca = false;
    oms_ov.timeouts = timeouts;
    oms_ov.retry_policy = policy;
    oms_ov.custom_dns_resolver = resolver;
    auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
        "test-api-key",
        "test-api-secret",
        TradingConfig{MarketType::Spot, Environment::Production},
        std::move(oms_ov));

    std::optional<OmsError> balance_err;
    std::chrono::steady_clock::duration balance_elapsed{};
    std::thread balance_thread([&] {
        const auto start = std::chrono::steady_clock::now();
        const auto res = oms_client->get_account_balance("USDT");
        balance_elapsed = std::chrono::steady_clock::now() - start;
        if (res.has_error()) {
            balance_err = res.error();
        }
    });

    std::optional<OmsError> query_err;
    std::chrono::steady_clock::duration query_elapsed{};
    std::thread query_thread([&] {
        const auto start = std::chrono::steady_clock::now();
        const auto res = oms_client->query_order("BTCUSDT", 42);
        query_elapsed = std::chrono::steady_clock::now() - start;
        if (res.error.has_value()) {
            query_err = *res.error;
        }
    });

    const auto wait_deadline = std::chrono::steady_clock::now() + 3000ms;
    while (dns_resolver_pending_queue_size_for_test(*resolver) < 2U &&
           std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_EQ(dns_resolver_pending_queue_size_for_test(*resolver), 2U);

    std::thread shutdown_thread([&] { resolver->shutdown(); });

    balance_thread.join();
    query_thread.join();

    ASSERT_TRUE(balance_err.has_value());
    EXPECT_EQ(balance_err->code, OmsErrorCode::CancelledError);
    EXPECT_EQ(balance_err->attempts, 1U);
    EXPECT_LT(balance_elapsed, 400ms);

    ASSERT_TRUE(query_err.has_value());
    EXPECT_EQ(query_err->code, OmsErrorCode::CancelledError);
    EXPECT_EQ(query_err->attempts, 1U);
    EXPECT_LT(query_elapsed, 400ms);

    blocker_job->abandon();
    {
        std::lock_guard<std::mutex> lock(mu);
        release_worker = true;
    }
    cv.notify_all();
    shutdown_thread.join();
}

TEST_F(OfflineTlsRetryFixture,
       GenericOperationCanceledFromCustomDnsResolverClassifiesAsNonRetryableCancelledError) {
    HttpRetryPolicy policy;
    policy.max_retries = 3;
    policy.base_backoff = 500ms;
    policy.max_backoff = 2000ms;
    policy.max_retry_after = 5000ms;
    policy.jitter_ratio = 0.0;

    const HttpTimeoutConfig timeouts{5000ms, 500ms, 500ms, 500ms, 500ms, 500ms};

    auto generic_cancel_resolver = std::make_shared<QuantXCore::utils::DnsResolverService>(
        /*worker_count=*/1,
        /*max_queue_size=*/4,
        [](const std::string&, const std::string&, std::vector<tcp::endpoint>&) {
            return boost::system::errc::make_error_code(
                boost::system::errc::operation_canceled);
        });

    // 1. Direct execute_https_with_retry()
    {
        ssl::context ssl_ctx(ssl::context::tls_client);
        std::uint32_t factory_calls = 0;

        const auto start = std::chrono::steady_clock::now();
        const auto outcome = QuantXCore::utils::execute_https_with_retry(
            ssl_ctx,
            [&]() {
                ++factory_calls;
                HttpsRequest req;
                req.method = http::verb::get;
                req.connect_host = "generic-cancel.invalid";
                req.connect_port = "443";
                req.tls_host = "api.binance.com";
                req.host_header = "api.binance.com";
                req.target = "/api/v3/depth?symbol=BTCUSDT&limit=10";
                req.timeouts = timeouts;
                return req;
            },
            policy,
            /*retry_eligible=*/true,
            std::stop_token{},
            /*registry=*/nullptr,
            generic_cancel_resolver.get());
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(std::holds_alternative<HttpsError>(outcome.result));
        const auto& err = std::get<HttpsError>(outcome.result);
        EXPECT_EQ(err.code, HttpsErrorCode::CancelledError);
        EXPECT_EQ(err.phase, HttpRequestPhase::DnsResolve);
        EXPECT_EQ(outcome.attempts, 1U);
        EXPECT_EQ(factory_calls, 1U);
        EXPECT_LT(elapsed, 350ms);
    }

    // 2. BinanceRestClient
    {
        quantxcore::data::detail::RestClientConnectionOverride rest_ov;
        rest_ov.connect_host = "generic-cancel-rest.invalid";
        rest_ov.connect_port = "443";
        rest_ov.tls_server_host = "api.binance.com";
        rest_ov.ca_bundle_path = ca_file_->path;
        rest_ov.use_system_ca = false;
        rest_ov.timeouts = timeouts;
        rest_ov.retry_policy = policy;
        rest_ov.custom_dns_resolver = generic_cancel_resolver;
        auto rest_client = quantxcore::data::detail::make_binance_rest_client_for_test(
            TradingConfig{MarketType::Spot, Environment::Production}, std::move(rest_ov));

        const auto start = std::chrono::steady_clock::now();
        const auto res = rest_client->fetch_order_book_snapshot("BTCUSDT", 10);
        const auto elapsed = std::chrono::steady_clock::now() - start;

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, RestErrorCode::CancelledError);
        EXPECT_EQ(res.error().attempts, 1U);
        EXPECT_LT(elapsed, 350ms);
    }

    // 3. BinanceOmsClient (get_account_balance + query_order)
    {
        quantxcore::execution::detail::OmsClientConnectionOverride oms_ov;
        oms_ov.connect_host = "generic-cancel-oms.invalid";
        oms_ov.connect_port = "443";
        oms_ov.tls_server_host = "api.binance.com";
        oms_ov.ca_bundle_path = ca_file_->path;
        oms_ov.use_system_ca = false;
        oms_ov.timeouts = timeouts;
        oms_ov.retry_policy = policy;
        oms_ov.custom_dns_resolver = generic_cancel_resolver;
        auto oms_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "test-api-key",
            "test-api-secret",
            TradingConfig{MarketType::Spot, Environment::Production},
            std::move(oms_ov));

        const auto bal_start = std::chrono::steady_clock::now();
        const auto bal_res = oms_client->get_account_balance("USDT");
        const auto bal_elapsed = std::chrono::steady_clock::now() - bal_start;
        ASSERT_TRUE(bal_res.has_error());
        EXPECT_EQ(bal_res.error().code, OmsErrorCode::CancelledError);
        EXPECT_EQ(bal_res.error().attempts, 1U);
        EXPECT_LT(bal_elapsed, 350ms);

        const auto query_start = std::chrono::steady_clock::now();
        const auto query_res = oms_client->query_order("BTCUSDT", 42);
        const auto query_elapsed = std::chrono::steady_clock::now() - query_start;
        EXPECT_FALSE(query_res.success);
        ASSERT_TRUE(query_res.error.has_value());
        EXPECT_EQ(query_res.error->code, OmsErrorCode::CancelledError);
        EXPECT_EQ(query_res.error->attempts, 1U);
        EXPECT_LT(query_elapsed, 350ms);
    }
}

} // namespace
