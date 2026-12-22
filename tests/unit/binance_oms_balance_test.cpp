#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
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

#include "QuantXCore/alpha/AlphaEngine.hpp"
#include "QuantXCore/alpha/AlphaStrategy.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/BinanceStreamer.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/execution/LiveEngine.hpp"
#include "QuantXCore/risk/RiskEngine.hpp"

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
using tcp = asio::ip::tcp;
using namespace std::chrono_literals;

using quantxcore::execution::BalanceResult;
using quantxcore::execution::BinanceOmsClient;
using quantxcore::execution::OmsError;
using quantxcore::execution::OmsErrorCode;
using quantxcore::execution::parse_account_balance;
using quantxcore::execution::parse_account_balance_json;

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

struct MockHttpReply {
    http::status status{http::status::ok};
    std::string body;
    std::string content_type{"application/json"};
    bool drop_without_response{false};
};

struct ObservedHttpRequest {
    http::verb method{http::verb::unknown};
    std::string target;
    std::string host;
    std::string api_key;
};

class ScriptedTlsOmsServer {
public:
    ScriptedTlsOmsServer(const TestCertKeyPair& leaf, std::vector<MockHttpReply> replies)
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

    ~ScriptedTlsOmsServer() { stop(); }

    ScriptedTlsOmsServer(const ScriptedTlsOmsServer&) = delete;
    ScriptedTlsOmsServer& operator=(const ScriptedTlsOmsServer&) = delete;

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

    [[nodiscard]] std::vector<ObservedHttpRequest> observed_requests() const {
        std::lock_guard<std::mutex> lock(mu_);
        return observed_requests_;
    }

    [[nodiscard]] std::size_t accepted_connections() const {
        std::lock_guard<std::mutex> lock(mu_);
        return accepted_connections_;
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
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++accepted_connections_;
        }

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

        MockHttpReply reply;
        {
            std::lock_guard<std::mutex> lock(mu_);
            ObservedHttpRequest obs;
            obs.method = req.method();
            obs.target = std::string(req.target());
            obs.host = std::string(req[http::field::host]);
            if (const auto it = req.find("X-MBX-APIKEY"); it != req.end()) {
                obs.api_key = std::string(it->value());
            }
            observed_requests_.push_back(std::move(obs));

            if (!replies_.empty()) {
                reply = replies_.front();
                if (replies_.size() > 1) {
                    replies_.pop_front();
                }
            } else {
                reply = MockHttpReply{http::status::internal_server_error, R"({"code":-1000,"msg":"No scripted reply"})"};
            }
        }

        if (reply.drop_without_response) {
            beast::get_lowest_layer(stream).close();
            return;
        }

        http::response<http::string_body> res{reply.status, req.version()};
        res.set(http::field::content_type, reply.content_type);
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
    std::deque<MockHttpReply> replies_;
    std::vector<ObservedHttpRequest> observed_requests_;
    std::size_t accepted_connections_{0};
};

class AlwaysBuyStrategy final : public QuantXCore::alpha::AlphaStrategy {
public:
    explicit AlwaysBuyStrategy(std::string symbol) : symbol_(std::move(symbol)) {}

    std::string name() const override { return "AlwaysBuyTestStrategy"; }

    std::optional<QuantXCore::alpha::Signal> on_tick(
        const QuantXCore::data::MarketTick& tick) override {
        if (tick.symbol != symbol_) {
            return std::nullopt;
        }
        QuantXCore::alpha::Signal sig;
        sig.symbol = tick.symbol;
        sig.price = tick.price;
        sig.timestamp = tick.timestamp;
        sig.strategy_name = name();
        sig.type = QuantXCore::alpha::SignalType::BUY;
        sig.strength = 0.9;
        return sig;
    }

    void reset() override {}

private:
    std::string symbol_;
};

class BinanceOmsBalanceTlsTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto unique_suffix =
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(std::random_device{}());
        temp_dir_ = std::filesystem::temp_directory_path() /
                    ("quantxcore_oms_balance_test_" + unique_suffix);
        std::filesystem::create_directories(temp_dir_);

        trusted_ca_ = make_test_ca("QuantXCore OMS Balance Test CA", 11);
        untrusted_ca_ = make_test_ca("QuantXCore OMS Balance Untrusted CA", 12);

        trusted_ca_pem_path_ = temp_dir_ / "trusted_ca.pem";
        untrusted_ca_pem_path_ = temp_dir_ / "untrusted_ca.pem";
        write_text_file(trusted_ca_pem_path_, cert_to_pem(trusted_ca_.cert.get()));
        write_text_file(untrusted_ca_pem_path_, cert_to_pem(untrusted_ca_.cert.get()));

        spot_testnet_leaf_ = make_test_leaf(
            trusted_ca_, "testnet.binance.vision", "DNS:testnet.binance.vision", 401);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    std::shared_ptr<BinanceOmsClient> make_spot_testnet_oms(
        std::uint16_t port,
        std::string api_key = "CANARY_BALANCE_KEY_123",
        std::string api_secret = "CANARY_BALANCE_SECRET_999",
        std::optional<std::filesystem::path> ca_path = std::nullopt) const {
        quantxcore::execution::detail::OmsClientConnectionOverride override_opts;
        override_opts.connect_host = "127.0.0.1";
        override_opts.connect_port = std::to_string(port);
        override_opts.ca_bundle_path = ca_path.has_value() ? *ca_path : trusted_ca_pem_path_;
        override_opts.use_system_ca = false;

        const QuantXCore::config::TradingConfig cfg{
            QuantXCore::config::MarketType::Spot,
            QuantXCore::config::Environment::SpotTestnet,
        };
        auto unique_client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            std::move(api_key), std::move(api_secret), cfg, std::move(override_opts));
        return std::shared_ptr<BinanceOmsClient>(std::move(unique_client));
    }

    std::filesystem::path temp_dir_;
    TestCertKeyPair trusted_ca_;
    TestCertKeyPair untrusted_ca_;
    std::filesystem::path trusted_ca_pem_path_;
    std::filesystem::path untrusted_ca_pem_path_;
    TestCertKeyPair spot_testnet_leaf_;
};

} // namespace

// ============================================================================
// Pure Parser Unit Tests
// ============================================================================

TEST(BinanceOmsBalanceParserTest, ParsesValidPositiveAndGenuineZeroBalances) {
    const std::string payload = R"({
        "makerCommission": 10,
        "balances": [
            {"asset": "BTC", "free": "0.00000000", "locked": "0.50000000"},
            {"asset": "USDT", "free": "12345.67890123", "locked": "0.00000000"},
            {"asset": "ETH", "free": "0", "locked": "0"}
        ]
    })";

    const auto usdt = parse_account_balance_json(payload, "USDT");
    ASSERT_TRUE(usdt.ok());
    EXPECT_DOUBLE_EQ(usdt.value(), 12345.67890123);

    const auto btc = parse_account_balance_json(payload, "BTC");
    ASSERT_TRUE(btc.ok());
    EXPECT_DOUBLE_EQ(btc.value(), 0.0);
    EXPECT_FALSE(std::signbit(btc.value()));

    const auto eth = parse_account_balance_json(payload, "ETH");
    ASSERT_TRUE(eth.ok());
    EXPECT_DOUBLE_EQ(eth.value(), 0.0);

    // Scientific notation and minimal satoshi precision are valid decimals.
    const auto sci = parse_account_balance_json(
        R"({"balances":[{"asset":"USDT","free":"1e2"},{"asset":"BTC","free":"1e-8"}]})", "USDT");
    ASSERT_TRUE(sci.ok());
    EXPECT_DOUBLE_EQ(sci.value(), 100.0);

    const auto sat = parse_account_balance_json(
        R"({"balances":[{"asset":"USDT","free":"1e2"},{"asset":"BTC","free":"1e-8"}]})", "BTC");
    ASSERT_TRUE(sat.ok());
    EXPECT_DOUBLE_EQ(sat.value(), 1e-8);
}

TEST(BinanceOmsBalanceParserTest, RejectsInvalidAssetSymbols) {
    const std::string valid_payload = R"({"balances":[{"asset":"USDT","free":"100.0"}]})";
    const std::array<std::string_view, 5> bad_assets = {
        "", " ", "USDT ", " US", "USDT\n"
    };

    for (const auto asset : bad_assets) {
        const auto res = parse_account_balance_json(valid_payload, asset);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::ValidationError);
        EXPECT_EQ(res.error().field, "asset");
    }
}

TEST(BinanceOmsBalanceParserTest, RejectsEmptyAndMalformedJson) {
    const std::array<std::string_view, 4> bad_payloads = {
        "",
        "{",
        "not json at all",
        R"({"balances": [{"asset": "USDT", "free": "100.0")",
    };

    for (const auto payload : bad_payloads) {
        const auto res = parse_account_balance_json(payload, "USDT");
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::JsonParseError);
    }
}

TEST(BinanceOmsBalanceParserTest, RejectsMalformedSchemasWithoutReturningZero) {
    struct SchemaCase {
        std::string payload;
        std::optional<std::string> expected_field;
    };

    const std::vector<SchemaCase> cases = {
        {R"([])", std::nullopt},
        {R"("hello")", std::nullopt},
        {R"(null)", std::nullopt},
        {R"({"accountType":"SPOT"})", "balances"},
        {R"({"balances":{}})", "balances"},
        {R"({"balances":"100.0"})", "balances"},
        {R"({"balances":[123]})", "balances[0]"},
        {R"({"balances":[{"free":"100.0"}]})", "balances[0].asset"},
        {R"({"balances":[{"asset":42,"free":"100.0"}]})", "balances[0].asset"},
        {R"({"balances":[{"asset":"USDT"}]})", "balances[0].free"},
        {R"({"balances":[{"asset":"USDT","free":100.0}]})", "balances[0].free"},
        {R"({"balances":[{"asset":"USDT","free":null}]})", "balances[0].free"},
        {R"({"balances":[{"asset":"USDT","free":true}]})", "balances[0].free"},
        // Malformed sibling entry after valid matching entry must still fail atomically
        {R"({"balances":[{"asset":"USDT","free":"100.0"}, "bad_entry"]})", "balances[1]"},
    };

    for (const auto& c : cases) {
        SCOPED_TRACE(c.payload);
        const auto res = parse_account_balance_json(c.payload, "USDT");
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::SchemaError);
        EXPECT_EQ(res.error().field, c.expected_field);
    }
}

TEST(BinanceOmsBalanceParserTest, MissingAssetReturnsAssetNotFoundNotZero) {
    const auto empty_res = parse_account_balance_json(R"({"balances":[]})", "USDT");
    ASSERT_TRUE(empty_res.has_error());
    EXPECT_EQ(empty_res.error().code, OmsErrorCode::AssetNotFound);
    EXPECT_EQ(empty_res.error().field, "balances");

    const auto other_asset_res = parse_account_balance_json(
        R"({"balances":[{"asset":"BTC","free":"1.5"}]})", "USDT");
    ASSERT_TRUE(other_asset_res.has_error());
    EXPECT_EQ(other_asset_res.error().code, OmsErrorCode::AssetNotFound);
    EXPECT_EQ(other_asset_res.error().field, "balances");
}

TEST(BinanceOmsBalanceParserTest, RejectsDuplicateAssetEntries) {
    const std::string payload = R"({
        "balances": [
            {"asset": "USDT", "free": "100.0"},
            {"asset": "USDT", "free": "200.0"}
        ]
    })";

    const auto res = parse_account_balance_json(payload, "USDT");
    ASSERT_TRUE(res.has_error());
    EXPECT_EQ(res.error().code, OmsErrorCode::ValidationError);
    EXPECT_EQ(res.error().field, "balances[1].asset");
}

TEST(BinanceOmsBalanceParserTest, RejectsMalformedNumericAndNegativeFreeValues) {
    const std::array<std::string_view, 13> numeric_errors = {
        "",
        " ",
        " 100.0",
        "100.0 ",
        "100.0abc",
        "NaN",
        "nan",
        "inf",
        "-inf",
        "0x1p4",
        "+100.0",
        "1e400",
        "1e-400",
    };

    for (const auto raw : numeric_errors) {
        SCOPED_TRACE(std::string(raw));
        nlohmann::json j = {{"balances", nlohmann::json::array({{{"asset", "USDT"}, {"free", std::string(raw)}}})}};
        const auto res = parse_account_balance(j, "USDT");
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::NumericParseError);
        EXPECT_EQ(res.error().field, "balances[0].free");
    }

    const std::array<std::string_view, 3> negative_values = {
        "-0.0",
        "-0.00000001",
        "-500.25",
    };

    for (const auto raw : negative_values) {
        SCOPED_TRACE(std::string(raw));
        nlohmann::json j = {{"balances", nlohmann::json::array({{{"asset", "USDT"}, {"free", std::string(raw)}}})}};
        const auto res = parse_account_balance(j, "USDT");
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::ValidationError);
        EXPECT_EQ(res.error().field, "balances[0].free");
    }
}

TEST(BinanceOmsBalanceParserPropertyTest, RoundtripAndPermutationInvarianceOverValidDomain) {
    std::mt19937_64 rng(0xB1A4CE2026ULL);
    std::uniform_real_distribution<double> bal_dist(0.0, 1'000'000.0);
    const std::array<std::string, 5> distractors = {"BTC", "ETH", "BNB", "SOL", "XRP"};

    for (int iter = 0; iter < 200; ++iter) {
        const double expected = (iter == 0) ? 0.0 : bal_dist(rng);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(8) << expected;
        const std::string encoded = oss.str();

        nlohmann::json balances = nlohmann::json::array();
        const std::size_t insert_pos = static_cast<std::size_t>(iter) % (distractors.size() + 1);
        for (std::size_t i = 0; i <= distractors.size(); ++i) {
            if (i == insert_pos) {
                balances.push_back({{"asset", "USDT"}, {"free", encoded}, {"locked", "0.00000000"}});
            }
            if (i < distractors.size()) {
                balances.push_back({{"asset", distractors[i]}, {"free", "1.25000000"}, {"locked", "0.00000000"}});
            }
        }

        const std::string payload = nlohmann::json{{"balances", balances}}.dump();
        const auto parsed = parse_account_balance_json(payload, "USDT");
        ASSERT_TRUE(parsed.ok()) << "iter=" << iter << " encoded=" << encoded;
        EXPECT_NEAR(parsed.value(), expected, 1e-7);
        EXPECT_GE(parsed.value(), 0.0);
        EXPECT_TRUE(std::isfinite(parsed.value()));
    }
}

// ============================================================================
// Offline Local TLS End-to-End Tests (BinanceOmsClient::get_account_balance)
// ============================================================================

TEST_F(BinanceOmsBalanceTlsTest, FetchesValidBalanceOverTlsAndVerifiesSignedRequest) {
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {MockHttpReply{
            http::status::ok,
            R"({"balances":[{"asset":"BTC","free":"0.5"},{"asset":"USDT","free":"9876.54321"}]})",
        }});

    auto oms = make_spot_testnet_oms(server.port());
    const auto res = oms->get_account_balance("USDT");
    server.stop();

    ASSERT_TRUE(res.ok());
    EXPECT_DOUBLE_EQ(res.value(), 9876.54321);

    const auto reqs = server.observed_requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].method, http::verb::get);
    EXPECT_EQ(reqs[0].host, "testnet.binance.vision");
    EXPECT_EQ(reqs[0].api_key, "CANARY_BALANCE_KEY_123");
    EXPECT_EQ(reqs[0].target.rfind("/api/v3/account?timestamp=", 0), 0u);
    EXPECT_NE(reqs[0].target.find("&signature="), std::string::npos);
}

TEST_F(BinanceOmsBalanceTlsTest, PropagatesHttpApiFailureWithExchangeCodeWithoutLeakingSecrets) {
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {MockHttpReply{
            http::status::unauthorized,
            R"({"code":-2015,"msg":"Invalid API-key, IP, or permissions for action."})",
        }});

    auto oms = make_spot_testnet_oms(server.port(), "CANARY_KEY_SECRET_CHECK", "CANARY_SECRET_NEVER_LEAK");
    const auto res = oms->get_account_balance("USDT");
    server.stop();

    ASSERT_TRUE(res.has_error());
    EXPECT_EQ(res.error().code, OmsErrorCode::HttpError);
    EXPECT_EQ(res.error().http_status, 401u);
    EXPECT_EQ(res.error().exchange_code, -2015);
    EXPECT_NE(res.error().message.find("Invalid API-key"), std::string::npos);
    EXPECT_EQ(res.error().message.find("CANARY_KEY_SECRET_CHECK"), std::string::npos);
    EXPECT_EQ(res.error().message.find("CANARY_SECRET_NEVER_LEAK"), std::string::npos);
}

TEST_F(BinanceOmsBalanceTlsTest, PropagatesMalformedHttp200PayloadAsStructuredError) {
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"-50.0"}]})"},
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"BTC","free":"1.0"}]})"},
            MockHttpReply{http::status::ok, "not-json"},
        });

    auto oms = make_spot_testnet_oms(server.port());

    const auto neg_res = oms->get_account_balance("USDT");
    ASSERT_TRUE(neg_res.has_error());
    EXPECT_EQ(neg_res.error().code, OmsErrorCode::ValidationError);

    const auto missing_res = oms->get_account_balance("USDT");
    ASSERT_TRUE(missing_res.has_error());
    EXPECT_EQ(missing_res.error().code, OmsErrorCode::AssetNotFound);

    const auto bad_json_res = oms->get_account_balance("USDT");
    ASSERT_TRUE(bad_json_res.has_error());
    EXPECT_EQ(bad_json_res.error().code, OmsErrorCode::JsonParseError);

    server.stop();
}

TEST_F(BinanceOmsBalanceTlsTest, PropagatesTlsAndNetworkErrors) {
    // 1. Untrusted CA -> TlsError
    {
        ScriptedTlsOmsServer server(
            spot_testnet_leaf_,
            {MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"500.0"}]})"}});

        auto oms = make_spot_testnet_oms(
            server.port(), "key", "secret", untrusted_ca_pem_path_);
        const auto res = oms->get_account_balance("USDT");
        server.stop();

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::TlsError);
        EXPECT_TRUE(server.observed_requests().empty());
    }

    // 2. Closed port -> NetworkError
    {
        asio::io_context ioc;
        tcp::acceptor temp_acceptor(ioc, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
        const std::uint16_t closed_port = temp_acceptor.local_endpoint().port();
        temp_acceptor.close();

        auto oms = make_spot_testnet_oms(closed_port);
        const auto res = oms->get_account_balance("USDT");

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::NetworkError);
    }
}

TEST_F(BinanceOmsBalanceTlsTest, RejectsInvalidAssetBeforeTouchingNetwork) {
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"500.0"}]})"}});

    auto oms = make_spot_testnet_oms(server.port());
    const auto res = oms->get_account_balance("");
    server.stop();

    ASSERT_TRUE(res.has_error());
    EXPECT_EQ(res.error().code, OmsErrorCode::ValidationError);
    EXPECT_EQ(server.accepted_connections(), 0u);
}

// ============================================================================
// Downstream Error Propagation Tests (LiveEngine -> RiskEngine)
// ============================================================================

TEST_F(BinanceOmsBalanceTlsTest, LiveEngineSyncAccountBalancePropagatesErrorsAndProtectsRiskEngine) {
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {
            MockHttpReply{http::status::internal_server_error, R"({"code":-1001,"msg":"Internal error"})"},
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"not_a_number"}]})"},
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"12500.50"}]})"},
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"0.00000000"}]})"},
        });

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;

    QuantXCore::risk::RiskLimits limits;
    QuantXCore::risk::AccountState initial_state{10000.0, 10000.0, 10000.0, 0};
    QuantXCore::risk::RiskEngine risk_engine(limits, initial_state);

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    EXPECT_FALSE(live_engine.last_balance_error().has_value());

    // 1. HTTP 500 failure -> RiskEngine balance untouched (never 0.0), structured error recorded.
    const auto err1 = live_engine.sync_account_balance("USDT");
    ASSERT_TRUE(err1.has_error());
    EXPECT_EQ(err1.error().code, OmsErrorCode::HttpError);
    EXPECT_EQ(err1.error().http_status, 500u);
    EXPECT_EQ(err1.error().exchange_code, -1001);
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10000.0);
    EXPECT_DOUBLE_EQ(risk_engine.current_drawdown_pct(), 0.0);
    ASSERT_TRUE(live_engine.last_balance_error().has_value());
    EXPECT_EQ(*live_engine.last_balance_error(), err1.error());

    // 2. Malformed numeric response -> RiskEngine balance untouched, error updated.
    const auto err2 = live_engine.sync_account_balance("USDT");
    ASSERT_TRUE(err2.has_error());
    EXPECT_EQ(err2.error().code, OmsErrorCode::NumericParseError);
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10000.0);
    ASSERT_TRUE(live_engine.last_balance_error().has_value());
    EXPECT_EQ(live_engine.last_balance_error()->code, OmsErrorCode::NumericParseError);

    // 3. Valid response -> RiskEngine updated, last_balance_error cleared.
    const auto ok1 = live_engine.sync_account_balance("USDT");
    ASSERT_TRUE(ok1.ok());
    EXPECT_DOUBLE_EQ(ok1.value(), 12500.50);
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 12500.50);
    EXPECT_DOUBLE_EQ(risk_engine.account_state().peak_balance, 12500.50);
    EXPECT_FALSE(live_engine.last_balance_error().has_value());

    // 4. Genuine 0.0 balance -> RiskEngine updated to 0.0 (distinguished from error).
    const auto ok_zero = live_engine.sync_account_balance("USDT");
    ASSERT_TRUE(ok_zero.ok());
    EXPECT_DOUBLE_EQ(ok_zero.value(), 0.0);
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 0.0);
    EXPECT_FALSE(live_engine.last_balance_error().has_value());

    server.stop();
}

TEST_F(BinanceOmsBalanceTlsTest, PreEntryBalanceFailureBlocksLiveOrderAndPreservesRiskCapital) {
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {MockHttpReply{http::status::service_unavailable, R"({"code":-1003,"msg":"Service unavailable"})"}});

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;
    alpha_engine.register_strategy(std::make_shared<AlwaysBuyStrategy>("BTCUSDT"));

    QuantXCore::risk::RiskLimits limits;
    limits.max_position_size_usd = 5000.0;
    QuantXCore::risk::AccountState initial_state{10000.0, 10000.0, 10000.0, 0};
    QuantXCore::risk::RiskEngine risk_engine(limits, initial_state);

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    QuantXCore::data::MarketTick tick;
    tick.symbol = "BTCUSDT";
    tick.price = 50000.0;
    tick.volume = 1.0;
    tick.timestamp = 1'700'000'000'000ULL;

    QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(live_engine, tick);
    server.stop();

    // RiskEngine must not be zeroed or mutated, and no position may be opened.
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10000.0);
    EXPECT_EQ(risk_engine.account_state().open_positions_count, 0u);
    EXPECT_FALSE(risk_engine.has_position("BTCUSDT"));

    ASSERT_TRUE(live_engine.last_balance_error().has_value());
    EXPECT_EQ(live_engine.last_balance_error()->code, OmsErrorCode::HttpError);
    EXPECT_EQ(live_engine.last_balance_error()->http_status, 503u);

    // Only the GET /api/v3/account balance request was sent; NO POST /api/v3/order was attempted.
    const auto reqs = server.observed_requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].method, http::verb::get);
    EXPECT_EQ(reqs[0].target.rfind("/api/v3/account?", 0), 0u);
}

TEST_F(BinanceOmsBalanceTlsTest, PostExitBalanceFailurePreservesRiskEngineBalanceInsteadOfZeroing) {
    // Sequence:
    // 1. POST /api/v3/order (bracket stop-loss exit) -> HTTP 200 FILLED
    // 2. GET /api/v3/account (post-exit balance sync) -> HTTP 502 Bad Gateway
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {
            MockHttpReply{http::status::ok, R"({"orderId":77,"clientOrderId":"cid-exit-77","status":"FILLED","executedQty":"0.1","cummulativeQuoteQty":"5000.0"})"},
            MockHttpReply{http::status::bad_gateway, "<html>502 Bad Gateway</html>"},
        });

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;

    QuantXCore::risk::RiskLimits limits;
    QuantXCore::risk::AccountState initial_state{10000.0, 10000.0, 10000.0, 1};
    QuantXCore::risk::RiskEngine risk_engine(limits, initial_state);
    risk_engine.register_position("BTCUSDT", QuantXCore::alpha::SignalType::BUY, 50000.0, 0.1);

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    // Arm a stop-loss bracket at 49000.0
    QuantXCore::execution::detail::LiveEngineTestAccess::bracket_manager(live_engine)
        .set_bracket_exact("BTCUSDT", 50000.0, 0.1, 49000.0, 55000.0, 0.02);

    QuantXCore::data::MarketTick stop_tick;
    stop_tick.symbol = "BTCUSDT";
    stop_tick.price = 48500.0;
    stop_tick.volume = 1.0;
    stop_tick.timestamp = 1'700'000'001'000ULL;

    QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(live_engine, stop_tick);
    server.stop();

    // Exit order succeeded, so position is closed, but RiskEngine balance MUST NOT be zeroed!
    EXPECT_FALSE(risk_engine.has_position("BTCUSDT"));
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10000.0);
    EXPECT_DOUBLE_EQ(risk_engine.current_drawdown_pct(), 0.0);

    ASSERT_TRUE(live_engine.last_balance_error().has_value());
    EXPECT_EQ(live_engine.last_balance_error()->code, OmsErrorCode::HttpError);
    EXPECT_EQ(live_engine.last_balance_error()->http_status, 502u);

    // Verify only 2 requests occurred (1 POST order + 1 GET balance; no duplicate balance poll).
    const auto reqs = server.observed_requests();
    ASSERT_EQ(reqs.size(), 2u);
    EXPECT_EQ(reqs[0].method, http::verb::post);
    EXPECT_EQ(reqs[1].method, http::verb::get);
}

TEST(LiveEnginePaperBalanceSemanticsTest, PreservesSpotAndFuturesPaperModeWithoutOms) {
    const std::array<QuantXCore::config::TradingConfig, 2> configs = {{
        {QuantXCore::config::MarketType::Spot, QuantXCore::config::Environment::SpotTestnet},
        {QuantXCore::config::MarketType::UsdMFutures, QuantXCore::config::Environment::FuturesTestnet},
    }};

    for (const auto& cfg : configs) {
        QuantXCore::data::BinanceStreamerConfig streamer_cfg;
        streamer_cfg.market = cfg.market_type;
        streamer_cfg.environment = cfg.environment;
        streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

        QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
        QuantXCore::alpha::AlphaEngine alpha_engine;
        QuantXCore::risk::RiskEngine risk_engine(
            QuantXCore::risk::RiskLimits{},
            QuantXCore::risk::AccountState{7500.0, 7500.0, 7500.0, 0});

        QuantXCore::execution::LiveEngine engine(
            streamer, alpha_engine, risk_engine, nullptr,
            QuantXCore::execution::LiveEngineMode::PAPER_TRADING, cfg);

        const auto bal = engine.sync_account_balance("USDT");
        ASSERT_TRUE(bal.ok());
        EXPECT_DOUBLE_EQ(bal.value(), 7500.0);
        EXPECT_FALSE(engine.last_balance_error().has_value());
    }
}

// ============================================================================
// Review Corrections Tests (Findings 1-5)
// ============================================================================

TEST_F(BinanceOmsBalanceTlsTest, PropagatesNonJsonOversizedHttpErrorHostnameMismatchAndUnexpectedEof) {
    // 1. Non-JSON oversized HTTP 503 error body -> HttpError, no exchange_code, bounded message
    {
        const std::string huge_body(600, 'X');
        ScriptedTlsOmsServer server(
            spot_testnet_leaf_,
            {MockHttpReply{http::status::service_unavailable, huge_body, "text/plain"}});

        auto oms = make_spot_testnet_oms(server.port());
        const auto res = oms->get_account_balance("USDT");
        server.stop();

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::HttpError);
        EXPECT_EQ(res.error().http_status, 503u);
        EXPECT_FALSE(res.error().exchange_code.has_value());
        EXPECT_LT(res.error().message.size(), 320u);
        EXPECT_NE(res.error().message.find("..."), std::string::npos);
    }

    // 2. Hostname mismatch (trusted CA, wrong SAN) -> TlsError
    {
        const auto wrong_host_leaf = make_test_leaf(
            trusted_ca_, "fapi.binance.com", "DNS:fapi.binance.com", 409);
        ScriptedTlsOmsServer server(
            wrong_host_leaf,
            {MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"500.0"}]})"}});

        auto oms = make_spot_testnet_oms(server.port());
        const auto res = oms->get_account_balance("USDT");
        server.stop();

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::TlsError);
        EXPECT_TRUE(server.observed_requests().empty());
    }

    // 3. Abrupt connection drop after TLS handshake (unexpected EOF) -> NetworkError
    {
        MockHttpReply drop_reply;
        drop_reply.drop_without_response = true;
        ScriptedTlsOmsServer server(spot_testnet_leaf_, {drop_reply});

        auto oms = make_spot_testnet_oms(server.port());
        const auto res = oms->get_account_balance("USDT");
        server.stop();

        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::NetworkError);
    }
}

TEST_F(BinanceOmsBalanceTlsTest, PostEntryBalanceFailurePreservesRiskCapitalAndRegistersPosition) {
    // Sequence:
    // 1. Pre-entry GET /api/v3/account -> 200 $10,000.00
    // 2. POST /api/v3/order -> 200 FILLED
    // 3. Post-entry GET /api/v3/account -> 500 Internal Server Error
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"10000.00"}]})"},
            MockHttpReply{http::status::ok, R"({"orderId":88,"clientOrderId":"cid-entry-88","status":"FILLED","executedQty":"0.05","cummulativeQuoteQty":"2500.0"})"},
            MockHttpReply{http::status::internal_server_error, R"({"code":-1001,"msg":"Backend failure"})"},
        });

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;
    alpha_engine.register_strategy(std::make_shared<AlwaysBuyStrategy>("BTCUSDT"));

    QuantXCore::risk::RiskLimits limits;
    limits.max_position_size_usd = 5000.0;
    QuantXCore::risk::AccountState initial_state{10000.0, 10000.0, 10000.0, 0};
    QuantXCore::risk::RiskEngine risk_engine(limits, initial_state);

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    QuantXCore::data::MarketTick tick;
    tick.symbol = "BTCUSDT";
    tick.price = 50000.0;
    tick.volume = 1.0;
    tick.timestamp = 1'700'000'002'000ULL;

    QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(live_engine, tick);
    server.stop();

    // Order filled on exchange -> position registered, but balance MUST NOT be zeroed.
    EXPECT_TRUE(risk_engine.has_position("BTCUSDT"));
    EXPECT_EQ(risk_engine.account_state().open_positions_count, 1u);
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10000.0);
    ASSERT_TRUE(live_engine.last_balance_error().has_value());
    EXPECT_EQ(live_engine.last_balance_error()->code, OmsErrorCode::HttpError);
    EXPECT_EQ(live_engine.last_balance_error()->http_status, 500u);

    const auto reqs = server.observed_requests();
    ASSERT_EQ(reqs.size(), 3u);
    EXPECT_EQ(reqs[0].method, http::verb::get);
    EXPECT_EQ(reqs[1].method, http::verb::post);
    EXPECT_EQ(reqs[2].method, http::verb::get);
}

TEST_F(BinanceOmsBalanceTlsTest, RiskEngineTrailingExitBalanceFailurePreservesCapital) {
    // Sequence:
    // 1. POST /api/v3/order (RiskEngine trailing stop exit) -> 200 FILLED
    // 2. GET /api/v3/account (post-exit sync) -> 200 malformed JSON
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {
            MockHttpReply{http::status::ok, R"({"orderId":99,"clientOrderId":"cid-trailing-99","status":"FILLED","executedQty":"0.1","cummulativeQuoteQty":"5100.0"})"},
            MockHttpReply{http::status::ok, "{truncated_json"},
        });

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;

    QuantXCore::risk::RiskLimits limits;
    limits.trailing_stop_pct = 0.02; // 2% trailing stop
    QuantXCore::risk::AccountState initial_state{10000.0, 10000.0, 10000.0, 1};
    QuantXCore::risk::RiskEngine risk_engine(limits, initial_state);
    risk_engine.register_position("BTCUSDT", QuantXCore::alpha::SignalType::BUY, 50000.0, 0.1);

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    // Drop below 2% trailing stop (50000 * 0.98 = 49000) without arming BracketOrderManager
    QuantXCore::data::MarketTick tick;
    tick.symbol = "BTCUSDT";
    tick.price = 48500.0;
    tick.volume = 1.0;
    tick.timestamp = 1'700'000'003'000ULL;

    QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(live_engine, tick);
    server.stop();

    EXPECT_FALSE(risk_engine.has_position("BTCUSDT"));
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10000.0);
    ASSERT_TRUE(live_engine.last_balance_error().has_value());
    EXPECT_EQ(live_engine.last_balance_error()->code, OmsErrorCode::JsonParseError);

    const auto reqs = server.observed_requests();
    ASSERT_EQ(reqs.size(), 2u);
    EXPECT_EQ(reqs[0].method, http::verb::post);
    EXPECT_EQ(reqs[1].method, http::verb::get);
}

TEST_F(BinanceOmsBalanceTlsTest, PeriodicDashboardSyncsRiskEngineAndErrorStateConsistently) {
    // Tick 200 -> 200 $14321.00 (updates RiskEngine, clears error)
    // Tick 400 -> 503 error (preserves $14321.00, sets error)
    // Tick 600 -> 200 $15000.00 (updates RiskEngine, clears error)
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"14321.00"}]})"},
            MockHttpReply{http::status::service_unavailable, R"({"code":-1003,"msg":"Overloaded"})"},
            MockHttpReply{http::status::ok, R"({"balances":[{"asset":"USDT","free":"15000.00"}]})"},
        });

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;
    QuantXCore::risk::RiskEngine risk_engine(
        QuantXCore::risk::RiskLimits{},
        QuantXCore::risk::AccountState{10000.0, 10000.0, 10000.0, 0});

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    QuantXCore::data::MarketTick tick;
    tick.symbol = "BTCUSDT";
    tick.price = 50000.0;
    tick.volume = 0.1;
    tick.timestamp = 1'700'000'004'000ULL;

    for (int i = 0; i < 200; ++i) {
        QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(live_engine, tick);
    }
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 14321.0);
    EXPECT_FALSE(live_engine.last_balance_error().has_value());

    for (int i = 0; i < 200; ++i) {
        QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(live_engine, tick);
    }
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 14321.0);
    ASSERT_TRUE(live_engine.last_balance_error().has_value());
    EXPECT_EQ(live_engine.last_balance_error()->code, OmsErrorCode::HttpError);
    EXPECT_EQ(live_engine.last_balance_error()->http_status, 503u);

    for (int i = 0; i < 200; ++i) {
        QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(live_engine, tick);
    }
    EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 15000.0);
    EXPECT_FALSE(live_engine.last_balance_error().has_value());

    server.stop();
    EXPECT_EQ(server.observed_requests().size(), 3u);
}

TEST_F(BinanceOmsBalanceTlsTest, LiveEngineSyncAccountBalanceRejectsNonUsdtAssets) {
    ScriptedTlsOmsServer server(
        spot_testnet_leaf_,
        {MockHttpReply{http::status::ok, R"({"balances":[{"asset":"BTC","free":"0.5"},{"asset":"USDT","free":"9000.0"}]})"}});

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;
    QuantXCore::risk::RiskEngine risk_engine(
        QuantXCore::risk::RiskLimits{},
        QuantXCore::risk::AccountState{10000.0, 10000.0, 10000.0, 0});

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    for (const char* bad_asset : {"BTC", "ETH", "", "usdt"}) {
        const auto res = live_engine.sync_account_balance(bad_asset);
        ASSERT_TRUE(res.has_error());
        EXPECT_EQ(res.error().code, OmsErrorCode::ValidationError);
        EXPECT_EQ(res.error().field, "asset");
        EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10000.0);
        ASSERT_TRUE(live_engine.last_balance_error().has_value());
        EXPECT_EQ(live_engine.last_balance_error()->code, OmsErrorCode::ValidationError);
    }

    // No network calls were made for rejected non-USDT assets.
    EXPECT_EQ(server.accepted_connections(), 0u);

    // Direct OMS client query for BTC still succeeds (only RiskEngine sync constrains to USDT).
    const auto btc_res = oms->get_account_balance("BTC");
    ASSERT_TRUE(btc_res.ok());
    EXPECT_DOUBLE_EQ(btc_res.value(), 0.5);

    server.stop();
}

TEST_F(BinanceOmsBalanceTlsTest, ConcurrentBalanceSyncAndErrorReadsAreRaceAndDeadlockFree) {
    std::vector<MockHttpReply> replies;
    for (int i = 0; i < 32; ++i) {
        if (i % 2 == 0) {
            replies.push_back(MockHttpReply{
                http::status::ok,
                R"({"balances":[{"asset":"USDT","free":"11000.00"}]})",
            });
        } else {
            replies.push_back(MockHttpReply{
                http::status::internal_server_error,
                R"({"code":-1001,"msg":"Transient error"})",
            });
        }
    }
    ScriptedTlsOmsServer server(spot_testnet_leaf_, std::move(replies));

    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
    QuantXCore::alpha::AlphaEngine alpha_engine;
    QuantXCore::risk::RiskEngine risk_engine(
        QuantXCore::risk::RiskLimits{},
        QuantXCore::risk::AccountState{10000.0, 10000.0, 10000.0, 0});

    auto oms = make_spot_testnet_oms(server.port());
    QuantXCore::execution::LiveEngine live_engine(
        streamer, alpha_engine, risk_engine, oms,
        QuantXCore::execution::LiveEngineMode::LIVE_TRADING, spot_testnet);

    std::atomic<bool> done{false};
    std::vector<std::thread> threads;

    // 4 concurrent sync callers
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int iter = 0; iter < 6; ++iter) {
                const auto res = live_engine.sync_account_balance("USDT");
                if (res.ok()) {
                    EXPECT_DOUBLE_EQ(res.value(), 11000.0);
                } else {
                    EXPECT_EQ(res.error().code, OmsErrorCode::HttpError);
                }
            }
        });
    }

    // 2 concurrent readers polling last_balance_error() and RiskEngine state
    for (int r = 0; r < 2; ++r) {
        threads.emplace_back([&] {
            while (!done.load(std::memory_order_acquire)) {
                const auto err = live_engine.last_balance_error();
                if (err.has_value()) {
                    EXPECT_EQ(err->code, OmsErrorCode::HttpError);
                }
                const double bal = risk_engine.account_state().balance;
                EXPECT_TRUE(bal == 10000.0 || bal == 11000.0);
            }
        });
    }

    for (std::size_t i = 0; i < 4; ++i) {
        threads[i].join();
    }
    done.store(true, std::memory_order_release);
    for (std::size_t i = 4; i < threads.size(); ++i) {
        threads[i].join();
    }

    server.stop();
    const double final_bal = risk_engine.account_state().balance;
    EXPECT_TRUE(final_bal == 10000.0 || final_bal == 11000.0);
}

TEST(LiveEnginePaperBalanceSemanticsTest, PaperLossAndEntryFeeExceedingCapitalClampToZeroNoPhantomCapital) {
    const QuantXCore::config::TradingConfig spot_testnet{
        QuantXCore::config::MarketType::Spot,
        QuantXCore::config::Environment::SpotTestnet,
    };
    QuantXCore::data::BinanceStreamerConfig streamer_cfg;
    streamer_cfg.market = spot_testnet.market_type;
    streamer_cfg.environment = spot_testnet.environment;
    streamer_cfg.subscriptions = {{"BTCUSDT", QuantXCore::data::BinanceStreamKind::AggTrade}};

    // 1. Bracket exit with loss exceeding remaining balance -> clamped to 0.0 (not phantom $100)
    {
        QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
        QuantXCore::alpha::AlphaEngine alpha_engine;
        QuantXCore::risk::RiskEngine risk_engine(
            QuantXCore::risk::RiskLimits{},
            QuantXCore::risk::AccountState{100.0, 100.0, 100.0, 1});
        risk_engine.register_position("BTCUSDT", QuantXCore::alpha::SignalType::BUY, 50000.0, 0.1);

        QuantXCore::execution::LiveEngine engine(
            streamer, alpha_engine, risk_engine, nullptr,
            QuantXCore::execution::LiveEngineMode::PAPER_TRADING, spot_testnet);

        QuantXCore::execution::detail::LiveEngineTestAccess::bracket_manager(engine)
            .set_bracket_exact("BTCUSDT", 50000.0, 0.1, 49000.0, 55000.0, 0.02);

        QuantXCore::data::MarketTick crash_tick;
        crash_tick.symbol = "BTCUSDT";
        crash_tick.price = 45000.0; // Loss = -$500 - exit_fee > $100 balance
        crash_tick.volume = 1.0;
        crash_tick.timestamp = 1'700'000'005'000ULL;

        QuantXCore::execution::detail::LiveEngineTestAccess::handle_tick(engine, crash_tick);

        EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 0.0);
        EXPECT_DOUBLE_EQ(risk_engine.current_drawdown_pct(), 1.0);
    }

    // 2. Paper entry fee / delta exceeding remaining balance -> clamped to 0.0; non-finite rejected
    {
        QuantXCore::data::BinanceStreamer streamer(streamer_cfg);
        QuantXCore::alpha::AlphaEngine alpha_engine;
        QuantXCore::risk::RiskEngine risk_engine(
            QuantXCore::risk::RiskLimits{},
            QuantXCore::risk::AccountState{10.0, 10.0, 10.0, 0});

        QuantXCore::execution::LiveEngine engine(
            streamer, alpha_engine, risk_engine, nullptr,
            QuantXCore::execution::LiveEngineMode::PAPER_TRADING, spot_testnet);

        // Non-finite delta must preserve prior balance
        QuantXCore::execution::detail::LiveEngineTestAccess::apply_paper_balance_delta(
            engine, std::numeric_limits<double>::quiet_NaN());
        EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 10.0);

        // Fee deduction exceeding remaining balance clamps to 0.0 (no phantom $10)
        QuantXCore::execution::detail::LiveEngineTestAccess::apply_paper_balance_delta(
            engine, -25.0);
        EXPECT_DOUBLE_EQ(risk_engine.account_state().balance, 0.0);
    }
}
