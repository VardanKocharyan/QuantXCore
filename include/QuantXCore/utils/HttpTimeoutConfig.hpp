#ifndef QUANTXCORE_UTILS_HTTP_TIMEOUT_CONFIG_HPP
#define QUANTXCORE_UTILS_HTTP_TIMEOUT_CONFIG_HPP

#include <chrono>
#include <stdexcept>
#include <string_view>

namespace QuantXCore::utils {

/// Per-phase bounded timeouts for synchronous HTTPS requests.
///
/// Every duration must be strictly positive (> 0 ms).
struct HttpTimeoutConfig {
    std::chrono::milliseconds dns_timeout{5000};
    std::chrono::milliseconds connect_timeout{5000};
    std::chrono::milliseconds tls_handshake_timeout{5000};
    std::chrono::milliseconds write_timeout{5000};
    std::chrono::milliseconds read_timeout{10000};
    std::chrono::milliseconds shutdown_timeout{500};

    [[nodiscard]] bool operator==(const HttpTimeoutConfig&) const = default;
};

/// Returns true iff every timeout duration in `config` is strictly positive.
[[nodiscard]] constexpr bool is_valid_http_timeout_config(
    const HttpTimeoutConfig& config) noexcept {
    constexpr auto kZero = std::chrono::milliseconds::zero();
    return config.dns_timeout > kZero &&
           config.connect_timeout > kZero &&
           config.tls_handshake_timeout > kZero &&
           config.write_timeout > kZero &&
           config.read_timeout > kZero &&
           config.shutdown_timeout > kZero;
}

/// Validates that every timeout duration in `config` is strictly positive.
/// Throws `std::invalid_argument` on the first non-positive field.
inline void validate_http_timeout_config(const HttpTimeoutConfig& config) {
    constexpr auto kZero = std::chrono::milliseconds::zero();
    if (config.dns_timeout <= kZero) {
        throw std::invalid_argument("HttpTimeoutConfig::dns_timeout must be strictly positive");
    }
    if (config.connect_timeout <= kZero) {
        throw std::invalid_argument("HttpTimeoutConfig::connect_timeout must be strictly positive");
    }
    if (config.tls_handshake_timeout <= kZero) {
        throw std::invalid_argument(
            "HttpTimeoutConfig::tls_handshake_timeout must be strictly positive");
    }
    if (config.write_timeout <= kZero) {
        throw std::invalid_argument("HttpTimeoutConfig::write_timeout must be strictly positive");
    }
    if (config.read_timeout <= kZero) {
        throw std::invalid_argument("HttpTimeoutConfig::read_timeout must be strictly positive");
    }
    if (config.shutdown_timeout <= kZero) {
        throw std::invalid_argument("HttpTimeoutConfig::shutdown_timeout must be strictly positive");
    }
}

/// Lifecycle phase of an HTTPS request, used for diagnostics and timeout/cancellation reporting.
enum class HttpRequestPhase {
    Init,
    DnsResolve,
    TcpConnect,
    TlsHandshake,
    HttpWrite,
    HttpRead,
    TlsShutdown,
};

[[nodiscard]] constexpr std::string_view to_string(HttpRequestPhase phase) noexcept {
    switch (phase) {
        case HttpRequestPhase::Init:
            return "initialization";
        case HttpRequestPhase::DnsResolve:
            return "DNS resolution";
        case HttpRequestPhase::TcpConnect:
            return "TCP connection";
        case HttpRequestPhase::TlsHandshake:
            return "TLS handshake";
        case HttpRequestPhase::HttpWrite:
            return "HTTP request write";
        case HttpRequestPhase::HttpRead:
            return "HTTP response read";
        case HttpRequestPhase::TlsShutdown:
            return "TLS shutdown";
    }
    return "unknown";
}

} // namespace QuantXCore::utils

#endif // QUANTXCORE_UTILS_HTTP_TIMEOUT_CONFIG_HPP
