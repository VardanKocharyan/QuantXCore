#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "QuantXCore/config/BinanceEndpoints.hpp"
#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/BinanceRestClient.hpp"
#include "QuantXCore/execution/BinanceOmsClient.hpp"
#include "QuantXCore/utils/EndpointValidation.hpp"
#include "QuantXCore/utils/HttpsTransport.hpp"
#include "QuantXCore/utils/TlsUtils.hpp"

namespace {

using QuantXCore::config::Endpoint;
using QuantXCore::config::Environment;
using QuantXCore::config::MarketType;
using QuantXCore::config::TradingConfig;
using QuantXCore::utils::DnsResolverService;
using QuantXCore::utils::ValidatedHttpsEndpoint;
using QuantXCore::utils::classify_tls_host;
using QuantXCore::utils::is_valid_canonical_tcp_port;
using QuantXCore::utils::try_parse_canonical_tcp_port;
using QuantXCore::utils::try_validate_https_endpoint;
using QuantXCore::utils::validate_https_endpoint;
using quantxcore::data::BinanceRestClient;
using quantxcore::data::RestErrorCode;
using quantxcore::execution::BinanceOmsClient;
using quantxcore::execution::OmsErrorCode;

template <typename Fn>
std::string expect_invalid_argument_message(Fn&& fn, std::string_view context) {
    try {
        fn();
    } catch (const std::invalid_argument& ex) {
        return std::string(ex.what());
    } catch (const std::exception& ex) {
        ADD_FAILURE() << "Expected std::invalid_argument for " << context
                      << ", got different exception: " << ex.what();
        return {};
    } catch (...) {
        ADD_FAILURE() << "Expected std::invalid_argument for " << context
                      << ", got unknown exception.";
        return {};
    }
    ADD_FAILURE() << "Expected std::invalid_argument for " << context << ", but no exception was thrown.";
    return {};
}

// ============================================================================
// 1. Shared EndpointValidation: Host Validation, Normalization, & Formatting
// ============================================================================

TEST(EndpointValidationTest, AcceptsValidHostsAndNormalizesBracketedIpv6) {
    struct Case {
        std::string_view input_host;
        std::string_view input_port;
        std::string_view expected_host;
        std::string_view expected_port;
        std::string_view expected_host_header;
    };

    const std::array<Case, 16> cases = {{
        {"api.binance.com", "443", "api.binance.com", "443", "api.binance.com"},
        {"api.binance.com", "8443", "api.binance.com", "8443", "api.binance.com:8443"},
        {"testnet.binance.vision", "443", "testnet.binance.vision", "443", "testnet.binance.vision"},
        {"demo-fapi.binance.com", "9443", "demo-fapi.binance.com", "9443", "demo-fapi.binance.com:9443"},
        {"localhost", "443", "localhost", "443", "localhost"},
        {"localhost", "1", "localhost", "1", "localhost:1"},
        {"example.com.", "443", "example.com.", "443", "example.com."},
        {"example.com.", "65535", "example.com.", "65535", "example.com.:65535"},
        {"127.0.0.1", "443", "127.0.0.1", "443", "127.0.0.1"},
        {"127.0.0.1", "8443", "127.0.0.1", "8443", "127.0.0.1:8443"},
        {"::1", "443", "::1", "443", "[::1]"},
        {"::1", "8443", "::1", "8443", "[::1]:8443"},
        {"[::1]", "443", "::1", "443", "[::1]"},
        {"[::1]", "8443", "::1", "8443", "[::1]:8443"},
        {"[2001:db8::1]", "443", "2001:db8::1", "443", "[2001:db8::1]"},
        {"[::ffff:127.0.0.1]", "444", "::ffff:127.0.0.1", "444", "[::ffff:127.0.0.1]:444"},
    }};

    for (const auto& c : cases) {
        const auto opt = try_validate_https_endpoint(c.input_host, c.input_port);
        ASSERT_TRUE(opt.has_value()) << "host=" << c.input_host << " port=" << c.input_port;
        EXPECT_EQ(opt->host, c.expected_host);
        EXPECT_EQ(opt->port, c.expected_port);
        EXPECT_EQ(opt->host_header, c.expected_host_header);

        const auto validated = validate_https_endpoint(c.input_host, c.input_port);
        EXPECT_EQ(validated, *opt);

        // Idempotence: validating the normalized output returns the exact same value.
        EXPECT_EQ(validate_https_endpoint(validated.host, validated.port), validated);
    }
}

TEST(EndpointValidationTest, RejectsMalformedHostsWithFixedSanitizedDiagnostic) {
    const std::string max_label(63, 'a');
    const std::string too_long_label(64, 'a');
    const std::string too_long_host =
        max_label + "." + max_label + "." + max_label + "." + max_label + ".com";
    const std::string host_with_nul("api.binance.com\0extra", 21);

    const std::vector<std::string> invalid_hosts = {
        "",
        " ",
        " api.binance.com",
        "api.binance.com ",
        "invalid host",
        "api.binance.com\r\nX-Injected: 1",
        "api.binance.com\n",
        "api.binance.com\t",
        host_with_nul,
        "https://api.binance.com",
        "api.binance.com:443",
        "api.binance.com/api/v3/depth",
        "api.binance.com?foo=bar",
        "api.binance.com#frag",
        "-bad.binance.com",
        "bad-.binance.com",
        "a..b.com",
        ".api.binance.com",
        ".",
        "..",
        "bad_host.binance.com",
        "*.binance.com",
        "fe80::1%eth0",
        "[fe80::1%eth0]",
        "::1%0",
        "[::1%0]",
        "[127.0.0.1]",
        "[api.binance.com]",
        "[::1",
        "::1]",
        "[]",
        "[::1]:443",
        "canary\x7fhost",
        "bücher.example",
        too_long_label + ".com",
        too_long_host,
    };

    std::optional<std::string> expected_fixed_message;
    for (const auto& bad_host : invalid_hosts) {
        EXPECT_FALSE(try_validate_https_endpoint(bad_host, "443").has_value())
            << "Expected rejection for host of length " << bad_host.size();

        const std::string msg = expect_invalid_argument_message(
            [&] { (void)validate_https_endpoint(bad_host, "443"); },
            "invalid host");
        EXPECT_FALSE(msg.empty());
        if (!expected_fixed_message.has_value()) {
            expected_fixed_message = msg;
        } else {
            EXPECT_EQ(msg, *expected_fixed_message);
        }
        // Sanitized diagnostic must never echo raw untrusted input.
        EXPECT_EQ(msg.find("X-Injected"), std::string::npos);
        EXPECT_EQ(msg.find("canary"), std::string::npos);
        EXPECT_EQ(msg.find('\r'), std::string::npos);
        EXPECT_EQ(msg.find('\n'), std::string::npos);
    }
}

TEST(EndpointValidationTest, PortBoundariesAndExhaustiveCanonicalRange) {
    // Exhaustive verification across the entire valid TCP port range 1..65535.
    for (std::uint32_t p = 1U; p <= 65535U; ++p) {
        const std::string port_str = std::to_string(p);
        const auto parsed = try_parse_canonical_tcp_port(port_str);
        ASSERT_TRUE(parsed.has_value()) << "Expected valid port: " << port_str;
        EXPECT_EQ(*parsed, static_cast<std::uint16_t>(p));
        EXPECT_TRUE(is_valid_canonical_tcp_port(port_str));
    }

    // Out-of-range ports around boundaries.
    EXPECT_FALSE(try_parse_canonical_tcp_port("0").has_value());
    for (std::uint32_t p = 65536U; p <= 70000U; ++p) {
        const std::string port_str = std::to_string(p);
        EXPECT_FALSE(try_parse_canonical_tcp_port(port_str).has_value())
            << "Expected out-of-range rejection: " << port_str;
    }

    // Host header omits port ONLY when port == "443".
    EXPECT_EQ(validate_https_endpoint("api.binance.com", "442").host_header, "api.binance.com:442");
    EXPECT_EQ(validate_https_endpoint("api.binance.com", "443").host_header, "api.binance.com");
    EXPECT_EQ(validate_https_endpoint("api.binance.com", "444").host_header, "api.binance.com:444");
    EXPECT_EQ(validate_https_endpoint("api.binance.com", "80").host_header, "api.binance.com:80");
    EXPECT_EQ(validate_https_endpoint("api.binance.com", "1").host_header, "api.binance.com:1");
    EXPECT_EQ(validate_https_endpoint("api.binance.com", "65535").host_header, "api.binance.com:65535");
}

TEST(EndpointValidationTest, RejectsMalformedPortsWithFixedSanitizedDiagnostic) {
    const std::string port_with_nul("443\0", 4);
    const std::vector<std::string> invalid_ports = {
        "",
        "0",
        "00",
        "01",
        "0443",
        "00443",
        "00001",
        "+443",
        "-443",
        "-1",
        " 443",
        "443 ",
        "\t443",
        "443\r\n",
        "443\n",
        port_with_nul,
        "https",
        "http",
        "443a",
        "a443",
        "0x1bb",
        "65536",
        "99999",
        "100000",
        "4294967739",
        "18446744073709551616",
        "canary-port\r\nX-Injected: 1",
    };

    std::optional<std::string> expected_fixed_message;
    for (const auto& bad_port : invalid_ports) {
        EXPECT_FALSE(is_valid_canonical_tcp_port(bad_port));
        EXPECT_FALSE(try_validate_https_endpoint("api.binance.com", bad_port).has_value());

        const std::string msg = expect_invalid_argument_message(
            [&] { (void)validate_https_endpoint("api.binance.com", bad_port); },
            "invalid port");
        EXPECT_FALSE(msg.empty());
        if (!expected_fixed_message.has_value()) {
            expected_fixed_message = msg;
        } else {
            EXPECT_EQ(msg, *expected_fixed_message);
        }
        EXPECT_EQ(msg.find("canary"), std::string::npos);
        EXPECT_EQ(msg.find("X-Injected"), std::string::npos);
        EXPECT_EQ(msg.find('\r'), std::string::npos);
        EXPECT_EQ(msg.find('\n'), std::string::npos);
    }
}

TEST(EndpointValidationTest, PropertyOracleMatchesClassifyTlsHostAndBracketEquivalence) {
    // Oracle property: for canonical port "443", host acceptance matches classify_tls_host()
    // across structured + deterministic pseudo-random strings.
    std::mt19937 rng(0xC0FFEE42U);
    constexpr std::string_view kAlphabet =
        "abcXYZ019-.:[]% /?\r\n\t";
    std::uniform_int_distribution<std::size_t> len_dist(0, 24);
    std::uniform_int_distribution<std::size_t> char_dist(0, kAlphabet.size() - 1);

    for (int i = 0; i < 500; ++i) {
        const std::size_t len = len_dist(rng);
        std::string candidate;
        candidate.reserve(len);
        for (std::size_t j = 0; j < len; ++j) {
            candidate.push_back(kAlphabet[char_dist(rng)]);
        }

        const auto tls_id = classify_tls_host(candidate);
        const auto ep = try_validate_https_endpoint(candidate, "443");
        EXPECT_EQ(ep.has_value(), tls_id.has_value());
        if (ep.has_value()) {
            EXPECT_EQ(ep->host, tls_id->host);
            EXPECT_EQ(try_validate_https_endpoint(ep->host, ep->port), ep);
        }
    }

    // Bracketed vs unbracketed IPv6 equivalence across default and non-default ports.
    const std::array<std::string_view, 4> ipv6_hosts = {
        "::1",
        "2001:db8::1",
        "fe80::1",
        "::ffff:127.0.0.1",
    };
    const std::array<std::string_view, 3> ports = {"1", "443", "8443"};
    for (const auto v6 : ipv6_hosts) {
        const std::string bracketed = "[" + std::string(v6) + "]";
        for (const auto port : ports) {
            const auto ep_unbracketed = validate_https_endpoint(v6, port);
            const auto ep_bracketed = validate_https_endpoint(bracketed, port);
            EXPECT_EQ(ep_bracketed, ep_unbracketed);
            EXPECT_EQ(ep_bracketed.host, v6);
        }
    }
}

// ============================================================================
// 2. BinanceRestClient Exact Depth Path Allowlist & Static Literal Storage
// ============================================================================

TEST(CustomEndpointValidationTest, RestClientAcceptsOnlyExactDepthPathsAndUsesStaticLiterals) {
    // Construct from heap-allocated temporary strings to ensure depth_snapshot_path()
    // references static literals and never dangles.
    std::string spot_path = "/api/v3/depth";
    std::string futures_path = "/fapi/v1/depth";

    const BinanceRestClient spot_a("api.binance.com", "443", spot_path);
    const BinanceRestClient spot_b("testnet.binance.vision", "8443", std::string("/api/v3/depth"));
    BinanceRestClient futures_a("fapi.binance.com", "443", futures_path);
    const BinanceRestClient futures_b("demo-fapi.binance.com", "8443", std::string("/fapi/v1/depth"));

    // Mutate caller's local strings after construction to verify independence.
    spot_path.assign(spot_path.size(), 'X');
    futures_path.assign(futures_path.size(), 'Y');

    EXPECT_EQ(spot_a.depth_snapshot_path(), "/api/v3/depth");
    EXPECT_EQ(spot_b.depth_snapshot_path(), "/api/v3/depth");
    EXPECT_EQ(futures_a.depth_snapshot_path(), "/fapi/v1/depth");
    EXPECT_EQ(futures_b.depth_snapshot_path(), "/fapi/v1/depth");

    // Both instances reference the same static literal storage.
    EXPECT_EQ(spot_a.depth_snapshot_path().data(), spot_b.depth_snapshot_path().data());
    EXPECT_EQ(futures_a.depth_snapshot_path().data(), futures_b.depth_snapshot_path().data());

    // Preserve Spot vs Futures limit validation behavior on custom endpoints.
    const auto futures_invalid_limit = futures_a.fetch_order_book_snapshot("BTCUSDT", 7);
    ASSERT_TRUE(futures_invalid_limit.has_error());
    EXPECT_EQ(futures_invalid_limit.error().code, RestErrorCode::ValidationError);
    EXPECT_EQ(futures_invalid_limit.error().field, "limit");
}

TEST(CustomEndpointValidationTest, RestClientRejectsDisallowedDepthPathsWithSanitizedDiagnostic) {
    const std::string path_with_nul("/api/v3/depth\0extra", 19);
    const std::vector<std::string> invalid_paths = {
        "",
        "/",
        "api/v3/depth",
        "//api/v3/depth",
        "/api/v3/depth/",
        "/api/v3/depth?symbol=BTCUSDT",
        "/api/v3/depth ",
        " /api/v3/depth",
        "/API/v3/depth",
        "/api/v3/order",
        "/api/v3/account",
        "/dapi/v1/depth",
        "/fapi/v1/depth/",
        "/fapi/v1/depth?limit=5",
        "/fapi/v1/depth\r\nX-Injected: 1",
        path_with_nul,
        "/canary/path",
    };

    std::optional<std::string> expected_fixed_message;
    for (const auto& bad_path : invalid_paths) {
        const std::string msg = expect_invalid_argument_message(
            [&] { (void)BinanceRestClient("api.binance.com", "443", bad_path); },
            "invalid depth path");
        EXPECT_FALSE(msg.empty());
        if (!expected_fixed_message.has_value()) {
            expected_fixed_message = msg;
        } else {
            EXPECT_EQ(msg, *expected_fixed_message);
        }
        EXPECT_EQ(msg.find("canary"), std::string::npos);
        EXPECT_EQ(msg.find("X-Injected"), std::string::npos);
    }
}

// ============================================================================
// 3. REST / OMS Validation Parity Across All Constructors & Test Factories
// ============================================================================

TEST(CustomEndpointValidationTest, RestAndOmsValidationParityAcrossAllConstructors) {
    struct EndpointCase {
        std::string host;
        std::string port;
        bool should_succeed;
        std::string expected_host;
        std::string expected_port;
    };

    const std::vector<EndpointCase> cases = {
        {"api.binance.com", "443", true, "api.binance.com", "443"},
        {"testnet.binance.vision", "8443", true, "testnet.binance.vision", "8443"},
        {"127.0.0.1", "443", true, "127.0.0.1", "443"},
        {"127.0.0.1", "1", true, "127.0.0.1", "1"},
        {"::1", "443", true, "::1", "443"},
        {"[::1]", "443", true, "::1", "443"},
        {"[::1]", "65535", true, "::1", "65535"},
        {"", "443", false, "", ""},
        {"invalid host", "443", false, "", ""},
        {"api.binance.com\r\n", "443", false, "", ""},
        {"[127.0.0.1]", "443", false, "", ""},
        {"fe80::1%eth0", "443", false, "", ""},
        {"api.binance.com", "", false, "", ""},
        {"api.binance.com", "0", false, "", ""},
        {"api.binance.com", "0443", false, "", ""},
        {"api.binance.com", "+443", false, "", ""},
        {"api.binance.com", "-443", false, "", ""},
        {"api.binance.com", "65536", false, "", ""},
        {"api.binance.com", "https", false, "", ""},
        {"api.binance.com", "443 ", false, "", ""},
    };

    for (const auto& c : cases) {
        if (c.should_succeed) {
            const BinanceRestClient rest(c.host, c.port);
            const BinanceOmsClient oms("api-key", "api-secret", c.host, c.port);
            EXPECT_EQ(rest.resolved_endpoint(), (Endpoint{c.expected_host, c.expected_port}));
            EXPECT_EQ(oms.resolved_endpoint(), (Endpoint{c.expected_host, c.expected_port}));

            if (c.port == "443") {
                // Default-port REST constructor and delegating template OMS constructor.
                const BinanceRestClient rest_default_port(c.host);
                const BinanceOmsClient oms_from_str("api-key", "api-secret", c.host);
                const BinanceOmsClient oms_from_sv("api-key", "api-secret", std::string_view(c.host));
                const BinanceOmsClient oms_from_cstr("api-key", "api-secret", c.host.c_str());
                EXPECT_EQ(rest_default_port.resolved_endpoint(), (Endpoint{c.expected_host, "443"}));
                EXPECT_EQ(oms_from_str.resolved_endpoint(), (Endpoint{c.expected_host, "443"}));
                EXPECT_EQ(oms_from_sv.resolved_endpoint(), (Endpoint{c.expected_host, "443"}));
                EXPECT_EQ(oms_from_cstr.resolved_endpoint(), (Endpoint{c.expected_host, "443"}));
            }
        } else {
            EXPECT_THROW((void)BinanceRestClient(c.host, c.port), std::invalid_argument)
                << "REST failed to reject host='" << c.host << "' port='" << c.port << "'";
            EXPECT_THROW((void)BinanceOmsClient("api-key", "api-secret", c.host, c.port),
                         std::invalid_argument)
                << "OMS failed to reject host='" << c.host << "' port='" << c.port << "'";

            if (c.port == "443") {
                EXPECT_THROW((void)BinanceRestClient(c.host), std::invalid_argument);
                EXPECT_THROW((void)BinanceOmsClient("api-key", "api-secret", c.host),
                             std::invalid_argument);
                EXPECT_THROW((void)BinanceOmsClient("api-key", "api-secret", std::string_view(c.host)),
                             std::invalid_argument);
                EXPECT_THROW((void)BinanceOmsClient("api-key", "api-secret", c.host.c_str()),
                             std::invalid_argument);
            }
        }
    }
}

// ============================================================================
// 4. Validation Ordering: Before OpenSSL Context Creation & Before Network I/O
// ============================================================================

TEST(CustomEndpointValidationTest, RejectsInvalidEndpointsBeforeTlsContextCreationAndNetwork) {
    std::atomic<int> dns_calls{0};
    auto counting_resolver = std::make_shared<DnsResolverService>(
        1,
        4,
        [&dns_calls](const std::string&,
                     const std::string&,
                     std::vector<boost::asio::ip::tcp::endpoint>&) {
            dns_calls.fetch_add(1, std::memory_order_relaxed);
            return boost::asio::error::host_not_found;
        });

    // Deliberately invalid TLS options: use_system_ca=false and nonexistent CA bundle.
    // If make_client_tls_context() ran first, it would throw boost::system::system_error.
    // Throwing std::invalid_argument proves endpoint validation runs before OpenSSL context creation.
    const std::filesystem::path missing_ca = "/nonexistent/quantxcore/invalid_ca_bundle.pem";

    {
        quantxcore::data::detail::RestClientConnectionOverride ov;
        ov.ca_bundle_path = missing_ca;
        ov.use_system_ca = false;
        ov.custom_dns_resolver = counting_resolver;
        EXPECT_THROW(
            (void)quantxcore::data::detail::make_binance_rest_client_for_test(
                "invalid host", "443", std::move(ov)),
            std::invalid_argument);
    }
    {
        quantxcore::data::detail::RestClientConnectionOverride ov;
        ov.ca_bundle_path = missing_ca;
        ov.use_system_ca = false;
        ov.custom_dns_resolver = counting_resolver;
        EXPECT_THROW(
            (void)quantxcore::data::detail::make_binance_rest_client_for_test(
                "api.binance.com", "0443", std::move(ov)),
            std::invalid_argument);
    }
    {
        quantxcore::execution::detail::OmsClientConnectionOverride ov;
        ov.ca_bundle_path = missing_ca;
        ov.use_system_ca = false;
        ov.custom_dns_resolver = counting_resolver;
        EXPECT_THROW(
            (void)quantxcore::execution::detail::make_binance_oms_client_for_test(
                "api-key", "api-secret", "invalid host", "443", std::move(ov)),
            std::invalid_argument);
    }
    {
        quantxcore::execution::detail::OmsClientConnectionOverride ov;
        ov.ca_bundle_path = missing_ca;
        ov.use_system_ca = false;
        ov.custom_dns_resolver = counting_resolver;
        EXPECT_THROW(
            (void)quantxcore::execution::detail::make_binance_oms_client_for_test(
                "api-key", "api-secret", "api.binance.com", "https", std::move(ov)),
            std::invalid_argument);
    }

    EXPECT_EQ(dns_calls.load(std::memory_order_relaxed), 0);
}

TEST(CustomEndpointValidationTest, TransportOverridesRemainIndependentOfEndpointValidation) {
    // Valid configured endpoint with intentionally invalid transport overrides must construct
    // so transport-level TLS/network failure paths remain testable.
    {
        quantxcore::data::detail::RestClientConnectionOverride ov;
        ov.connect_host = "not a connect host";
        ov.connect_port = "not-a-port";
        ov.tls_server_host = "invalid tls host";
        ov.use_system_ca = true;
        auto client = quantxcore::data::detail::make_binance_rest_client_for_test(
            "[::1]", "8443", std::move(ov));
        ASSERT_NE(client, nullptr);
        EXPECT_EQ(client->resolved_endpoint(), (Endpoint{"::1", "8443"}));
    }
    {
        quantxcore::execution::detail::OmsClientConnectionOverride ov;
        ov.connect_host = "not a connect host";
        ov.connect_port = "not-a-port";
        ov.tls_server_host = "invalid tls host";
        ov.use_system_ca = true;
        auto client = quantxcore::execution::detail::make_binance_oms_client_for_test(
            "api-key", "api-secret", "[::1]", "8443", std::move(ov));
        ASSERT_NE(client, nullptr);
        EXPECT_EQ(client->resolved_endpoint(), (Endpoint{"::1", "8443"}));
    }
}

// ============================================================================
// 5. Standard Binance Endpoint Regression & Task 2 Precedence Preservation
// ============================================================================

TEST(CustomEndpointValidationTest, StandardBinanceEndpointsAndTask2ContractsPreserved) {
    const std::array<TradingConfig, 4> valid_configs = {{
        {MarketType::Spot, Environment::SpotTestnet},
        {MarketType::Spot, Environment::Production},
        {MarketType::UsdMFutures, Environment::FuturesTestnet},
        {MarketType::UsdMFutures, Environment::Production},
    }};

    for (const auto& cfg : valid_configs) {
        const auto expected = QuantXCore::config::resolve_binance_endpoints(cfg);
        const BinanceRestClient rest(cfg);
        const BinanceOmsClient oms("api-key", "api-secret", cfg);

        EXPECT_EQ(rest.resolved_endpoint(), expected.rest);
        EXPECT_EQ(rest.depth_snapshot_path(), expected.depth_snapshot_path);
        EXPECT_EQ(oms.resolved_endpoint(), expected.rest);
    }

    // Invalid credentials on valid custom host are still deferred to operation time (Task 2).
    BinanceOmsClient bad_cred_custom("bad\r\nkey", "", "api.binance.com", "8443");
    const auto bal_res = bad_cred_custom.get_account_balance("USDT");
    ASSERT_TRUE(bal_res.has_error());
    EXPECT_EQ(bal_res.error().code, OmsErrorCode::ValidationError);
    EXPECT_EQ(bal_res.error().field, "api_key");

    // UnsupportedMarket still takes precedence over invalid credentials for UsdMFutures (Task 2).
    BinanceOmsClient futures_bad_cred(
        "bad\r\nkey", "", TradingConfig{MarketType::UsdMFutures, Environment::FuturesTestnet});
    const auto futures_res = futures_bad_cred.get_account_balance("USDT");
    ASSERT_TRUE(futures_res.has_error());
    EXPECT_EQ(futures_res.error().code, OmsErrorCode::UnsupportedMarket);
    EXPECT_EQ(futures_res.error().field, "market_type");
}

} // namespace
