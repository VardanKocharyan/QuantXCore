#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "QuantXCore/utils/TlsUtils.hpp"

namespace QuantXCore::utils {

/// Validated, normalized HTTPS endpoint components with precomputed RFC 9110 Host header.
struct ValidatedHttpsEndpoint {
    /// Normalized host (ASCII DNS hostname, IPv4 literal, or unbracketed IPv6 literal).
    std::string host;

    /// Canonical ASCII decimal TCP port in range 1..65535 (no leading zeros, signs, or whitespace).
    std::string port;

    /// Precomputed RFC 9110 Host header value:
    /// - DNS / IPv4: `host` (port 443) or `host:port` (non-443)
    /// - IPv6:       `[host]` (port 443) or `[host]:port` (non-443)
    std::string host_header;

    [[nodiscard]] bool operator==(const ValidatedHttpsEndpoint&) const = default;
};

/// Parses a strict canonical ASCII decimal TCP port in range 1..65535.
///
/// Rejects empty strings, leading zeros (including `"0"` and `"0443"`), signs (`+`/`-`),
/// whitespace, control characters, service names, non-ASCII bytes, and values > 65535.
[[nodiscard]] constexpr std::optional<std::uint16_t>
try_parse_canonical_tcp_port(std::string_view port) noexcept {
    if (port.empty() || port.size() > 5U || port.front() == '0') {
        return std::nullopt;
    }

    std::uint32_t value = 0U;
    for (const char ch : port) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10U + static_cast<std::uint32_t>(ch - '0');
    }

    if (value < 1U || value > 65535U) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(value);
}

/// Returns true iff `port` is a strict canonical ASCII decimal TCP port in range 1..65535.
[[nodiscard]] constexpr bool is_valid_canonical_tcp_port(std::string_view port) noexcept {
    return try_parse_canonical_tcp_port(port).has_value();
}

namespace detail {

inline constexpr std::uint16_t kDefaultHttpsPort = 443U;

[[nodiscard]] inline std::string format_https_host_header(
    const TlsServerIdentity& identity,
    std::string_view canonical_port,
    std::uint16_t numeric_port) {
    const bool is_ipv6 =
        (identity.kind == TlsHostKind::IpAddress) &&
        (identity.host.find(':') != std::string::npos);
    const bool include_port = (numeric_port != kDefaultHttpsPort);

    std::string header;
    header.reserve(identity.host.size() + (is_ipv6 ? 2U : 0U) +
                   (include_port ? (1U + canonical_port.size()) : 0U));
    if (is_ipv6) {
        header.push_back('[');
        header.append(identity.host);
        header.push_back(']');
    } else {
        header.append(identity.host);
    }
    if (include_port) {
        header.push_back(':');
        header.append(canonical_port);
    }
    return header;
}

} // namespace detail

/// Non-throwing HTTPS endpoint validator and normalizer.
///
/// Reuses `classify_tls_host()` for host validation and bracketed-IPv6 normalization
/// (`[::1]` -> `::1`), enforces strict canonical decimal port validation (`1..65535`),
/// and precomputes the RFC 9110 Host header value.
[[nodiscard]] inline std::optional<ValidatedHttpsEndpoint>
try_validate_https_endpoint(std::string_view host, std::string_view port) {
    auto identity = classify_tls_host(host);
    if (!identity.has_value()) {
        return std::nullopt;
    }

    const auto numeric_port = try_parse_canonical_tcp_port(port);
    if (!numeric_port.has_value()) {
        return std::nullopt;
    }

    std::string host_header = detail::format_https_host_header(*identity, port, *numeric_port);
    return ValidatedHttpsEndpoint{
        std::move(identity->host),
        std::string(port),
        std::move(host_header),
    };
}

/// Throwing HTTPS endpoint validator and normalizer.
///
/// Throws `std::invalid_argument` with fixed, sanitized diagnostics (never echoing raw input)
/// when `host` or `port` is invalid.
[[nodiscard]] inline ValidatedHttpsEndpoint
validate_https_endpoint(std::string_view host, std::string_view port) {
    auto identity = classify_tls_host(host);
    if (!identity.has_value()) {
        throw std::invalid_argument(
            "Invalid HTTPS endpoint host: must be a valid ASCII DNS hostname or IPv4/IPv6 literal without whitespace, control characters, or IPv6 zone ID.");
    }

    const auto numeric_port = try_parse_canonical_tcp_port(port);
    if (!numeric_port.has_value()) {
        throw std::invalid_argument(
            "Invalid HTTPS endpoint port: must be a canonical ASCII decimal port in range 1..65535.");
    }

    std::string host_header = detail::format_https_host_header(*identity, port, *numeric_port);
    return ValidatedHttpsEndpoint{
        std::move(identity->host),
        std::string(port),
        std::move(host_header),
    };
}

} // namespace QuantXCore::utils
