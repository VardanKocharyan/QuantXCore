#include "QuantXCore/data/MarketTick.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#include <nlohmann/json.hpp>

namespace QuantXCore::data {
namespace {

// Unix epoch millisecond bounds matching BinanceEventParser:
//   [2001-09-09T01:46:40.000Z, 2100-01-01T00:00:00.000Z]
constexpr std::int64_t kMinEpochMs = 1'000'000'000'000LL;
constexpr std::int64_t kMaxEpochMs = 4'102'444'800'000LL;

[[nodiscard]] bool is_valid_symbol(std::string_view symbol) noexcept {
    if (symbol.empty()) {
        return false;
    }
    for (const char c : symbol) {
        const auto uc = static_cast<unsigned char>(c);
        // Require printable non-whitespace ASCII (0x21-0x7E).
        if (uc <= 0x20U || uc >= 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool read_unsigned(const json& value, std::uint64_t& result) {
    if (value.is_number_unsigned()) {
        result = value.get<std::uint64_t>();
        return true;
    }
    if (!value.is_number_integer()) {
        return false;
    }
    const auto signed_value = value.get<std::int64_t>();
    if (signed_value < 0) {
        return false;
    }
    result = static_cast<std::uint64_t>(signed_value);
    return true;
}

[[nodiscard]] bool read_timestamp_ms(const json& value, std::uint64_t& result) {
    std::uint64_t unsigned_value{};
    if (!read_unsigned(value, unsigned_value) ||
        unsigned_value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return false;
    }
    const auto signed_ms = static_cast<std::int64_t>(unsigned_value);
    if (signed_ms < kMinEpochMs || signed_ms > kMaxEpochMs) {
        return false;
    }
    result = unsigned_value;
    return true;
}

// Fast strictly-positive finite decimal parsing from string_view using charconv (zero-allocation).
[[nodiscard]] std::optional<double> parse_positive_double(std::string_view sv) noexcept {
    if (sv.empty() || sv.front() == '-') {
        return std::nullopt;
    }
    double value = 0.0;
    const char* const begin = sv.data();
    const char* const end = begin + sv.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, std::chars_format::general);

    if (ec == std::errc{} && ptr == end && std::isfinite(value) &&
        !std::signbit(value) && value > 0.0) {
        return value;
    }
    return std::nullopt;
}

} // namespace

[[nodiscard]] std::optional<MarketTick> parse_binance_tick(std::string_view raw_json) noexcept {
    try {
        const json j = json::parse(raw_json, nullptr, false);

        if (j.is_discarded() || !j.is_object()) {
            return std::nullopt;
        }

        // Event type is optional for compact legacy payloads, but when present
        // it must identify an aggTrade stream (rejecting @trade, depthUpdate, etc.).
        if (const auto e_it = j.find("e"); e_it != j.end()) {
            if (!e_it->is_string() || e_it->get_ref<const std::string&>() != "aggTrade") {
                return std::nullopt;
            }
        }

        // Optional exchange event time (when present, must be a valid Unix ms timestamp).
        if (const auto E_it = j.find("E"); E_it != j.end()) {
            std::uint64_t event_time_ms{};
            if (!read_timestamp_ms(*E_it, event_time_ms)) {
                return std::nullopt;
            }
        }

        const auto p_it = j.find("p");
        const auto q_it = j.find("q");
        const auto T_it = j.find("T");
        const auto m_it = j.find("m");
        if (p_it == j.end() || !p_it->is_string() ||
            q_it == j.end() || !q_it->is_string() ||
            T_it == j.end() ||
            m_it == j.end() || !m_it->is_boolean()) {
            return std::nullopt;
        }

        MarketTick tick{};

        const auto price_opt = parse_positive_double(p_it->get_ref<const std::string&>());
        if (!price_opt.has_value()) {
            return std::nullopt;
        }
        tick.price = *price_opt;

        const auto qty_opt = parse_positive_double(q_it->get_ref<const std::string&>());
        if (!qty_opt.has_value()) {
            return std::nullopt;
        }
        tick.volume = *qty_opt;

        if (!read_timestamp_ms(*T_it, tick.timestamp)) {
            return std::nullopt;
        }

        tick.isBuyerMaker = m_it->get<bool>();

        if (const auto a_it = j.find("a"); a_it != j.end()) {
            if (!read_unsigned(*a_it, tick.trade_id)) {
                return std::nullopt;
            }
        }

        if (const auto s_it = j.find("s"); s_it != j.end()) {
            if (!s_it->is_string()) {
                return std::nullopt;
            }
            const std::string& symbol = s_it->get_ref<const std::string&>();
            if (!is_valid_symbol(symbol)) {
                return std::nullopt;
            }
            tick.symbol = symbol;
        }

        // Validate optional aggregate trade ID range when present.
        const auto f_it = j.find("f");
        const auto l_it = j.find("l");
        std::uint64_t first_id{};
        std::uint64_t last_id{};
        if (f_it != j.end() && !read_unsigned(*f_it, first_id)) {
            return std::nullopt;
        }
        if (l_it != j.end() && !read_unsigned(*l_it, last_id)) {
            return std::nullopt;
        }
        if (f_it != j.end() && l_it != j.end() && first_id > last_id) {
            return std::nullopt;
        }

        return tick;
    } catch (...) {
        return std::nullopt;
    }
}

} // namespace QuantXCore::data
