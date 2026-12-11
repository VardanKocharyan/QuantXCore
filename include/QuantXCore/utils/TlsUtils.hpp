#pragma once

#include <boost/asio/error.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/verify_mode.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <concepts>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace QuantXCore::utils {

/// Classification of a TLS server host identifier for SNI and SAN verification.
enum class TlsHostKind {
    DnsName,
    IpAddress,
};

/// Normalized TLS server identity derived from a host string.
struct TlsServerIdentity {
    TlsHostKind kind = TlsHostKind::DnsName;
    std::string host;
    bool send_sni = true;

    [[nodiscard]] bool operator==(const TlsServerIdentity&) const = default;
};

/// Configuration options for creating a hardened client TLS context.
///
/// Peer certificate verification and a TLS 1.2 minimum protocol version are
/// always enforced and cannot be disabled through this struct.
struct TlsClientOptions {
    /// Optional path to a PEM-encoded CA certificate bundle.
    std::optional<std::filesystem::path> ca_bundle_path = std::nullopt;

    /// Load the system default CA certificate store.
    /// At least one of `use_system_ca` or `ca_bundle_path` must be configured.
    bool use_system_ca = true;
};

/// Concept matching Boost.Asio / Boost.Beast TLS stream types exposing `SSL* native_handle()`.
template <typename T>
concept NativeTlsStream = requires(T& stream) {
    { stream.native_handle() } -> std::same_as<SSL*>;
};

namespace detail {

[[nodiscard]] inline boost::system::error_code make_last_ssl_error_or_invalid() noexcept {
    const unsigned long ssl_err = ::ERR_get_error();
    if (ssl_err != 0UL) {
        return boost::system::error_code(static_cast<int>(ssl_err),
                                         boost::asio::error::get_ssl_category());
    }
    return boost::asio::error::invalid_argument;
}

[[nodiscard]] inline bool has_disallowed_host_char(std::string_view text) noexcept {
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20U || byte >= 0x7FU) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool is_ascii_alnum(unsigned char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

[[nodiscard]] inline bool is_valid_dns_hostname(std::string_view host) noexcept {
    if (host.empty() || host.size() > static_cast<std::size_t>(TLSEXT_MAXLEN_host_name)) {
        return false;
    }

    // Permit a single trailing dot for FQDN form (e.g., "example.com."), rejecting bare ".".
    if (host.back() == '.') {
        host.remove_suffix(1);
        if (host.empty()) {
            return false;
        }
    }

    std::size_t pos = 0;
    while (pos < host.size()) {
        const std::size_t dot = host.find('.', pos);
        const std::size_t end = (dot == std::string_view::npos) ? host.size() : dot;
        const std::size_t label_len = end - pos;

        if (label_len == 0 || label_len > 63) {
            return false;
        }

        const auto first = static_cast<unsigned char>(host[pos]);
        const auto last = static_cast<unsigned char>(host[end - 1]);
        if (!is_ascii_alnum(first) || !is_ascii_alnum(last)) {
            return false;
        }

        for (std::size_t i = pos; i < end; ++i) {
            const auto ch = static_cast<unsigned char>(host[i]);
            if (!is_ascii_alnum(ch) && ch != '-') {
                return false;
            }
        }

        if (dot == std::string_view::npos) {
            break;
        }
        if (dot + 1 == host.size()) {
            return false;
        }
        pos = dot + 1;
    }

    return true;
}

} // namespace detail

/// Classifies and normalizes a server host string for TLS SNI and certificate
/// identity verification.
///
/// Rules:
/// - Rejects empty strings, whitespace, NUL, ASCII control characters, and non-ASCII bytes.
/// - Accepts unbracketed IPv4/IPv6 literals and bracketed IPv6 literals (`[::1]`),
///   normalizing bracketed IPv6 by stripping the brackets and setting `send_sni = false`
///   per RFC 6066 Section 3.
/// - Rejects IPv6 zone identifiers (any `%`, including `%0`, in bracketed or unbracketed form).
/// - Validates DNS hostnames as ASCII LDH labels (`1..63` chars each, total `<= 255` bytes,
///   no leading/trailing hyphens, optional single trailing dot).
[[nodiscard]] inline std::optional<TlsServerIdentity>
classify_tls_host(std::string_view server_host) {
    if (server_host.empty() || detail::has_disallowed_host_char(server_host)) {
        return std::nullopt;
    }

    // Reject '%' up front: invalid in DNS hostnames and forbids IPv6 zone IDs (including %0).
    if (server_host.find('%') != std::string_view::npos) {
        return std::nullopt;
    }

    // Handle bracketed IPv6 literals such as "[::1]".
    if (server_host.front() == '[' || server_host.back() == ']') {
        if (server_host.size() < 3 || server_host.front() != '[' || server_host.back() != ']') {
            return std::nullopt;
        }
        const std::string_view inner = server_host.substr(1, server_host.size() - 2);
        boost::system::error_code ec;
        const auto addr_v6 = boost::asio::ip::make_address_v6(std::string(inner), ec);
        if (ec || addr_v6.scope_id() != 0U) {
            return std::nullopt;
        }
        return TlsServerIdentity{
            TlsHostKind::IpAddress,
            std::string(inner),
            false,
        };
    }

    // Check for an unbracketed IPv4 or IPv6 literal.
    {
        boost::system::error_code ec;
        const auto addr = boost::asio::ip::make_address(std::string(server_host), ec);
        if (!ec) {
            if (addr.is_v6() && addr.to_v6().scope_id() != 0U) {
                return std::nullopt;
            }
            return TlsServerIdentity{
                TlsHostKind::IpAddress,
                std::string(server_host),
                false,
            };
        }
    }

    // Remaining valid inputs must be valid ASCII LDH DNS hostnames.
    if (!detail::is_valid_dns_hostname(server_host)) {
        return std::nullopt;
    }

    return TlsServerIdentity{
        TlsHostKind::DnsName,
        std::string(server_host),
        true,
    };
}

/// Creates a hardened client `boost::asio::ssl::context`.
///
/// Enforces:
/// - TLS 1.2 minimum protocol version (allowing TLS 1.2 and TLS 1.3; disabling SSLv2/v3/TLS 1.0/1.1).
/// - System CA trust store verification (when `options.use_system_ca` is true).
/// - Optional custom PEM CA bundle (when `options.ca_bundle_path` is provided).
/// - Mandatory peer certificate verification (`ssl::verify_peer`).
///
/// Throws `std::invalid_argument` on invalid options and `boost::system::system_error`
/// on OpenSSL/Boost.Asio configuration or CA loading failure.
[[nodiscard]] inline boost::asio::ssl::context
make_client_tls_context(const TlsClientOptions& options = {}) {
    if (options.ca_bundle_path.has_value() && options.ca_bundle_path->empty()) {
        throw std::invalid_argument(
            "TlsClientOptions::ca_bundle_path must not be empty when set.");
    }
    if (!options.use_system_ca && !options.ca_bundle_path.has_value()) {
        throw std::invalid_argument(
            "TlsClientOptions requires use_system_ca=true or a custom ca_bundle_path.");
    }

    boost::asio::ssl::context ctx(boost::asio::ssl::context::tls_client);

    ctx.set_options(boost::asio::ssl::context::default_workarounds |
                    boost::asio::ssl::context::no_sslv2 |
                    boost::asio::ssl::context::no_sslv3 |
                    boost::asio::ssl::context::no_tlsv1 |
                    boost::asio::ssl::context::no_tlsv1_1);

    ::ERR_clear_error();
    if (SSL_CTX_set_min_proto_version(ctx.native_handle(), TLS1_2_VERSION) != 1) {
        throw boost::system::system_error(detail::make_last_ssl_error_or_invalid(),
                                          "SSL_CTX_set_min_proto_version");
    }

    if (options.use_system_ca) {
        ctx.set_default_verify_paths();
    }
    if (options.ca_bundle_path.has_value()) {
        ctx.load_verify_file(options.ca_bundle_path->string());
    }

    ctx.set_verify_mode(boost::asio::ssl::verify_peer);
    return ctx;
}

/// Configures per-session TLS verification on a raw OpenSSL `SSL*` handle.
///
/// Enforces:
/// - Peer certificate verification (`SSL_VERIFY_PEER`).
/// - Hostname or IP SAN verification via OpenSSL `X509_VERIFY_PARAM`
///   with `X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS`.
/// - SNI (`SSL_set_tlsext_host_name`) for DNS hostnames, and explicitly
///   omits/clears SNI for literal IPv4/IPv6 addresses (RFC 6066).
inline void configure_client_tls_session(SSL* ssl_handle,
                                         std::string_view server_host,
                                         boost::system::error_code& ec) {
    ec.clear();
    if (ssl_handle == nullptr) {
        ec = boost::asio::error::invalid_argument;
        return;
    }

    const auto identity = classify_tls_host(server_host);
    if (!identity.has_value()) {
        ec = boost::asio::error::invalid_argument;
        return;
    }

    ::SSL_set_verify(ssl_handle, SSL_VERIFY_PEER, nullptr);

    X509_VERIFY_PARAM* const param = ::SSL_get0_param(ssl_handle);
    if (param == nullptr) {
        ec = boost::asio::error::invalid_argument;
        return;
    }

    ::X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);

    if (identity->kind == TlsHostKind::IpAddress) {
        // RFC 6066 Section 3 forbids literal IP addresses in SNI.
        SSL_set_tlsext_host_name(ssl_handle, nullptr);
        ::X509_VERIFY_PARAM_set1_host(param, nullptr, 0);

        ::ERR_clear_error();
        if (::X509_VERIFY_PARAM_set1_ip_asc(param, identity->host.c_str()) != 1) {
            ec = detail::make_last_ssl_error_or_invalid();
            return;
        }
        return;
    }

    ::X509_VERIFY_PARAM_set1_ip(param, nullptr, 0);

    ::ERR_clear_error();
    if (SSL_set_tlsext_host_name(ssl_handle, identity->host.c_str()) != 1) {
        ec = detail::make_last_ssl_error_or_invalid();
        return;
    }

    ::ERR_clear_error();
    if (::X509_VERIFY_PARAM_set1_host(param, identity->host.data(), identity->host.size()) != 1) {
        ec = detail::make_last_ssl_error_or_invalid();
        return;
    }
}

/// Throwing overload of `configure_client_tls_session(SSL*, std::string_view, error_code&)`.
inline void configure_client_tls_session(SSL* ssl_handle, std::string_view server_host) {
    boost::system::error_code ec;
    configure_client_tls_session(ssl_handle, server_host, ec);
    if (ec) {
        throw boost::system::system_error(ec, "configure_client_tls_session");
    }
}

/// Configures per-session TLS verification on any Boost.Asio or Boost.Beast TLS stream.
template <NativeTlsStream SslStream>
inline void configure_client_tls_session(SslStream& stream,
                                         std::string_view server_host,
                                         boost::system::error_code& ec) {
    configure_client_tls_session(stream.native_handle(), server_host, ec);
}

/// Throwing overload of `configure_client_tls_session(SslStream&, std::string_view, error_code&)`.
template <NativeTlsStream SslStream>
inline void configure_client_tls_session(SslStream& stream, std::string_view server_host) {
    configure_client_tls_session(stream.native_handle(), server_host);
}

} // namespace QuantXCore::utils
