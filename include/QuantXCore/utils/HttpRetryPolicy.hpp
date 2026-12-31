#ifndef QUANTXCORE_UTILS_HTTP_RETRY_POLICY_HPP
#define QUANTXCORE_UTILS_HTTP_RETRY_POLICY_HPP

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace QuantXCore::utils {

/// Machine-readable classification of non-200 HTTP responses.
enum class HttpErrorCategory {
    RateLimited,       ///< HTTP 429 Too Many Requests
    IpBanned,          ///< HTTP 418 I'm a teapot (Binance IP auto-ban)
    ServerError,       ///< HTTP 500..599
    ClientError,       ///< HTTP 400..499 excluding 418 and 429
    UnexpectedStatus,  ///< Any other non-200 status (1xx, 2xx != 200, 3xx, >= 600, 0)
};

[[nodiscard]] constexpr std::string_view to_string(HttpErrorCategory category) noexcept {
    switch (category) {
        case HttpErrorCategory::RateLimited:
            return "RateLimited";
        case HttpErrorCategory::IpBanned:
            return "IpBanned";
        case HttpErrorCategory::ServerError:
            return "ServerError";
        case HttpErrorCategory::ClientError:
            return "ClientError";
        case HttpErrorCategory::UnexpectedStatus:
            return "UnexpectedStatus";
    }
    return "Unknown";
}

/// Classifies any non-200 HTTP status code into an `HttpErrorCategory`.
[[nodiscard]] constexpr HttpErrorCategory classify_http_status(unsigned int status) noexcept {
    if (status == 429U) {
        return HttpErrorCategory::RateLimited;
    }
    if (status == 418U) {
        return HttpErrorCategory::IpBanned;
    }
    if (status >= 500U && status <= 599U) {
        return HttpErrorCategory::ServerError;
    }
    if (status >= 400U && status <= 499U) {
        return HttpErrorCategory::ClientError;
    }
    return HttpErrorCategory::UnexpectedStatus;
}

/// Returns true iff `status` is eligible for retry on read-only requests (HTTP 429 or 5xx).
[[nodiscard]] constexpr bool is_retryable_http_status(unsigned int status) noexcept {
    const auto category = classify_http_status(status);
    return category == HttpErrorCategory::RateLimited ||
           category == HttpErrorCategory::ServerError;
}

/// Parsed Binance rate-limit usage headers from an HTTP response.
struct RateLimitInfo {
    std::optional<std::uint64_t> used_weight_1m{std::nullopt};
    std::optional<std::uint64_t> used_weight{std::nullopt};
    std::optional<std::uint64_t> order_count_10s{std::nullopt};
    std::optional<std::uint64_t> order_count_1m{std::nullopt};
    std::optional<std::uint64_t> order_count_1d{std::nullopt};

    [[nodiscard]] constexpr bool empty() const noexcept {
        return !used_weight_1m.has_value() &&
               !used_weight.has_value() &&
               !order_count_10s.has_value() &&
               !order_count_1m.has_value() &&
               !order_count_1d.has_value();
    }

    [[nodiscard]] bool operator==(const RateLimitInfo&) const = default;
};

/// Bounded, validated retry policy for eligible read-only HTTPS requests.
///
/// Defaults to `max_retries = 0` (no automatic retries unless explicitly opted in).
struct HttpRetryPolicy {
    static constexpr std::uint32_t kMaxAllowedRetries = 10U;
    static constexpr std::chrono::milliseconds kMaxAllowedBackoff{300'000};
    static constexpr std::chrono::milliseconds kMaxAllowedRetryAfter{300'000};
    static constexpr double kMaxAllowedBackoffMultiplier = 10.0;

    std::uint32_t max_retries{0U};
    std::chrono::milliseconds base_backoff{200};
    std::chrono::milliseconds max_backoff{5000};
    std::chrono::milliseconds max_retry_after{30'000};
    double backoff_multiplier{2.0};
    double jitter_ratio{0.2};

    [[nodiscard]] bool operator==(const HttpRetryPolicy&) const = default;
};

/// Returns true iff every field of `policy` is finite and within safe bounds.
[[nodiscard]] inline bool is_valid_http_retry_policy(const HttpRetryPolicy& policy) noexcept {
    constexpr auto kZero = std::chrono::milliseconds::zero();
    return policy.max_retries <= HttpRetryPolicy::kMaxAllowedRetries &&
           policy.base_backoff > kZero &&
           policy.base_backoff <= HttpRetryPolicy::kMaxAllowedBackoff &&
           policy.max_backoff >= policy.base_backoff &&
           policy.max_backoff <= HttpRetryPolicy::kMaxAllowedBackoff &&
           policy.max_retry_after >= kZero &&
           policy.max_retry_after <= HttpRetryPolicy::kMaxAllowedRetryAfter &&
           std::isfinite(policy.backoff_multiplier) &&
           policy.backoff_multiplier >= 1.0 &&
           policy.backoff_multiplier <= HttpRetryPolicy::kMaxAllowedBackoffMultiplier &&
           std::isfinite(policy.jitter_ratio) &&
           policy.jitter_ratio >= 0.0 &&
           policy.jitter_ratio <= 1.0;
}

/// Validates every field of `policy`, throwing `std::invalid_argument` on the first violation.
inline void validate_http_retry_policy(const HttpRetryPolicy& policy) {
    constexpr auto kZero = std::chrono::milliseconds::zero();
    if (policy.max_retries > HttpRetryPolicy::kMaxAllowedRetries) {
        throw std::invalid_argument(
            "HttpRetryPolicy::max_retries exceeds maximum allowed bound (" +
            std::to_string(HttpRetryPolicy::kMaxAllowedRetries) + ")");
    }
    if (policy.base_backoff <= kZero || policy.base_backoff > HttpRetryPolicy::kMaxAllowedBackoff) {
        throw std::invalid_argument(
            "HttpRetryPolicy::base_backoff must be in (0ms, 300000ms]");
    }
    if (policy.max_backoff < policy.base_backoff ||
        policy.max_backoff > HttpRetryPolicy::kMaxAllowedBackoff) {
        throw std::invalid_argument(
            "HttpRetryPolicy::max_backoff must be >= base_backoff and <= 300000ms");
    }
    if (policy.max_retry_after < kZero ||
        policy.max_retry_after > HttpRetryPolicy::kMaxAllowedRetryAfter) {
        throw std::invalid_argument(
            "HttpRetryPolicy::max_retry_after must be in [0ms, 300000ms]");
    }
    if (!std::isfinite(policy.backoff_multiplier) ||
        policy.backoff_multiplier < 1.0 ||
        policy.backoff_multiplier > HttpRetryPolicy::kMaxAllowedBackoffMultiplier) {
        throw std::invalid_argument(
            "HttpRetryPolicy::backoff_multiplier must be finite and in [1.0, 10.0]");
    }
    if (!std::isfinite(policy.jitter_ratio) ||
        policy.jitter_ratio < 0.0 ||
        policy.jitter_ratio > 1.0) {
        throw std::invalid_argument(
            "HttpRetryPolicy::jitter_ratio must be finite and in [0.0, 1.0]");
    }
}

namespace detail {

[[nodiscard]] constexpr char ascii_to_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

[[nodiscard]] constexpr bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_to_lower(a[i]) != ascii_to_lower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr std::string_view trim_http_ows(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

/// Strictly parses a non-negative base-10 unsigned integer after trimming HTTP OWS.
/// Rejects signs ('+', '-'), empty strings, non-digit characters, and uint64 overflow.
[[nodiscard]] inline std::optional<std::uint64_t> parse_strict_uint64_header_value(
    std::string_view raw) noexcept {
    const std::string_view trimmed = trim_http_ows(raw);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    for (const char c : trimmed) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    std::uint64_t value = 0;
    const char* const begin = trimmed.data();
    const char* const end = begin + trimmed.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, 10);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

inline void merge_max_optional(std::optional<std::uint64_t>& target,
                               std::optional<std::uint64_t> candidate) noexcept {
    if (!candidate.has_value()) {
        return;
    }
    if (!target.has_value() || *candidate > *target) {
        target = *candidate;
    }
}

} // namespace detail

/// Parses a `Retry-After` header value as non-negative integer seconds into milliseconds.
///
/// Binance returns `Retry-After` as integer seconds. Malformed values (negative,
/// non-numeric, HTTP-date strings, trailing junk) or values that would overflow
/// `std::chrono::milliseconds` return `std::nullopt`.
[[nodiscard]] inline std::optional<std::chrono::milliseconds> parse_retry_after_value(
    std::string_view raw) noexcept {
    const auto seconds = detail::parse_strict_uint64_header_value(raw);
    if (!seconds.has_value()) {
        return std::nullopt;
    }
    constexpr std::uint64_t kMaxSafeSeconds =
        static_cast<std::uint64_t>(std::numeric_limits<std::chrono::milliseconds::rep>::max()) /
        1000ULL;
    if (*seconds > kMaxSafeSeconds) {
        return std::nullopt;
    }
    return std::chrono::milliseconds(
        static_cast<std::chrono::milliseconds::rep>(*seconds * 1000ULL));
}

/// Extracts and parses the `Retry-After` header (case-insensitive) from response headers.
/// If multiple valid `Retry-After` headers are present, returns the conservative maximum.
[[nodiscard]] inline std::optional<std::chrono::milliseconds> parse_retry_after_header(
    const std::vector<std::pair<std::string, std::string>>& headers) noexcept {
    std::optional<std::chrono::milliseconds> result;
    for (const auto& [name, value] : headers) {
        if (!detail::ascii_iequals(name, "Retry-After")) {
            continue;
        }
        const auto parsed = parse_retry_after_value(value);
        if (parsed.has_value() && (!result.has_value() || *parsed > *result)) {
            result = *parsed;
        }
    }
    return result;
}

/// Extracts and parses Binance rate-limit headers (case-insensitive) from response headers.
/// Returns `std::nullopt` if no valid rate-limit header is present.
[[nodiscard]] inline std::optional<RateLimitInfo> parse_binance_rate_limit_headers(
    const std::vector<std::pair<std::string, std::string>>& headers) noexcept {
    RateLimitInfo info;
    for (const auto& [name, value] : headers) {
        if (detail::ascii_iequals(name, "X-MBX-USED-WEIGHT-1M")) {
            detail::merge_max_optional(info.used_weight_1m,
                                       detail::parse_strict_uint64_header_value(value));
        } else if (detail::ascii_iequals(name, "X-MBX-USED-WEIGHT")) {
            detail::merge_max_optional(info.used_weight,
                                       detail::parse_strict_uint64_header_value(value));
        } else if (detail::ascii_iequals(name, "X-MBX-ORDER-COUNT-10S")) {
            detail::merge_max_optional(info.order_count_10s,
                                       detail::parse_strict_uint64_header_value(value));
        } else if (detail::ascii_iequals(name, "X-MBX-ORDER-COUNT-1M")) {
            detail::merge_max_optional(info.order_count_1m,
                                       detail::parse_strict_uint64_header_value(value));
        } else if (detail::ascii_iequals(name, "X-MBX-ORDER-COUNT-1D")) {
            detail::merge_max_optional(info.order_count_1d,
                                       detail::parse_strict_uint64_header_value(value));
        }
    }
    if (info.empty()) {
        return std::nullopt;
    }
    return info;
}

/// Computes an overflow-safe, strictly positive (>= 1 ms) retry delay for `attempt_index`
/// (0-based: 0 after the first failed attempt).
///
/// - `jitter_unit` is clamped to `[0.0, 1.0]` (0.5 produces zero jitter offset; `jitter_ratio == 0`
///   produces exact deterministic exponential backoff).
/// - When `retry_after` is supplied (caller has already verified `*retry_after <= max_retry_after`),
///   returns `std::max(*retry_after, jittered_backoff)` so `Retry-After: 0` cannot trigger a
///   tight retry loop while valid positive `Retry-After` durations are honored.
[[nodiscard]] inline std::chrono::milliseconds compute_retry_delay(
    const HttpRetryPolicy& policy,
    std::uint32_t attempt_index,
    std::optional<std::chrono::milliseconds> retry_after = std::nullopt,
    double jitter_unit = 0.5) noexcept {
    constexpr auto kMinDelay = std::chrono::milliseconds(1);

    const std::chrono::milliseconds safe_base =
        std::clamp(policy.base_backoff, kMinDelay, HttpRetryPolicy::kMaxAllowedBackoff);
    const std::chrono::milliseconds safe_max =
        std::clamp(policy.max_backoff, safe_base, HttpRetryPolicy::kMaxAllowedBackoff);
    const double safe_multiplier =
        (std::isfinite(policy.backoff_multiplier) && policy.backoff_multiplier >= 1.0)
            ? std::min(policy.backoff_multiplier, HttpRetryPolicy::kMaxAllowedBackoffMultiplier)
            : 1.0;
    const double safe_jitter_ratio =
        std::isfinite(policy.jitter_ratio)
            ? std::clamp(policy.jitter_ratio, 0.0, 1.0)
            : 0.0;
    const double safe_jitter_unit =
        std::isfinite(jitter_unit)
            ? std::clamp(jitter_unit, 0.0, 1.0)
            : 0.5;

    double delay_ms = static_cast<double>(safe_base.count());
    const double max_ms = static_cast<double>(safe_max.count());

    if (safe_multiplier > 1.0 && attempt_index > 0U && delay_ms < max_ms) {
        // Compute min(delay_ms * safe_multiplier^attempt_index, max_ms) in O(log(attempt_index))
        // (at most 32 iterations) with overflow-safe clamping at every step.
        const double max_factor = max_ms / delay_ms;
        double factor = 1.0;
        double base_pow = safe_multiplier;
        std::uint32_t exp = attempt_index;
        while (exp > 0U) {
            if ((exp & 1U) != 0U) {
                if (factor > max_factor / base_pow) {
                    factor = max_factor;
                    break;
                }
                factor *= base_pow;
            }
            exp >>= 1U;
            if (exp > 0U) {
                if (base_pow > max_factor / base_pow) {
                    factor = max_factor;
                    break;
                }
                base_pow *= base_pow;
            }
        }
        delay_ms = (factor >= max_factor) ? max_ms : std::min(delay_ms * factor, max_ms);
    }

    if (!std::isfinite(delay_ms) || delay_ms > max_ms) {
        delay_ms = max_ms;
    }

    if (safe_jitter_ratio > 0.0) {
        const double factor = 1.0 + safe_jitter_ratio * (2.0 * safe_jitter_unit - 1.0);
        delay_ms *= factor;
    }

    const double clamped_ms = std::clamp(
        std::isfinite(delay_ms) ? delay_ms : static_cast<double>(safe_base.count()),
        static_cast<double>(kMinDelay.count()),
        max_ms);

    const auto backoff_delay = std::chrono::milliseconds(
        static_cast<std::chrono::milliseconds::rep>(std::llround(clamped_ms)));
    const auto bounded_backoff = std::clamp(backoff_delay, kMinDelay, safe_max);

    if (retry_after.has_value()) {
        const auto safe_retry_after = std::clamp(
            *retry_after,
            std::chrono::milliseconds::zero(),
            HttpRetryPolicy::kMaxAllowedRetryAfter);
        return std::max(safe_retry_after, bounded_backoff);
    }

    return bounded_backoff;
}

namespace detail {

[[nodiscard]] constexpr std::uint64_t splitmix64(std::uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31U);
}

[[nodiscard]] inline std::uint64_t make_retry_jitter_seed() noexcept {
    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t seq = counter.fetch_add(1ULL, std::memory_order_relaxed);
    const auto now_ns = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t tid_hash = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));

    std::uint64_t entropy = splitmix64(now_ns ^ splitmix64(tid_hash) ^ splitmix64(seq));
    try {
        std::random_device rd;
        const std::uint64_t hi = static_cast<std::uint64_t>(rd());
        const std::uint64_t lo = static_cast<std::uint64_t>(rd());
        entropy ^= splitmix64((hi << 32U) | lo);
    } catch (...) {
        // Fallback entropy from steady_clock, thread id, and atomic counter is already mixed in.
    }
    return entropy;
}

} // namespace detail

/// Generates a uniform jitter sample in `[0.0, 1.0]` using a thread-local PRNG.
/// Exception-safe: falls back to clock/thread/counter entropy if `std::random_device` fails.
[[nodiscard]] inline double sample_retry_jitter_unit() noexcept {
    thread_local std::mt19937_64 rng{detail::make_retry_jitter_seed()};
    std::uniform_real_distribution<double> dist(0.0, 1.0);
    return dist(rng);
}

} // namespace QuantXCore::utils

#endif // QUANTXCORE_UTILS_HTTP_RETRY_POLICY_HPP
