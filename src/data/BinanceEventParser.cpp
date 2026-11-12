#include "QuantXCore/data/BinanceEventParser.hpp"

#include <exception>
#include <utility>
#include <vector>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <system_error>

namespace QuantXCore::data {
namespace {

bool read_unsigned(const nlohmann::json& value, std::uint64_t& result) {
    if (value.is_number_unsigned()) {
        result = value.get<std::uint64_t>();
        return true;
    }
    if (!value.is_number_integer()) return false;

    const auto signed_value = value.get<std::int64_t>();
    if (signed_value < 0) return false;
    result = static_cast<std::uint64_t>(signed_value);
    return true;
}

bool read_timestamp(const nlohmann::json& value, std::int64_t& result) {
    std::uint64_t unsigned_value{};
    if (!read_unsigned(value, unsigned_value) ||
        unsigned_value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return false;
    }
    result = static_cast<std::int64_t>(unsigned_value);
    return true;
}

bool read_decimal(const nlohmann::json& value, double& result) {
    if (!value.is_string()) return false;
    const std::string& text = value.get_ref<const std::string&>();
    if (text.empty()) return false;

    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto [ptr, error] = std::from_chars(begin, end, result, std::chars_format::general);
    return error == std::errc{} && ptr == end && std::isfinite(result);
}

bool read_symbol(const nlohmann::json& data, std::string& symbol) {
    const auto it = data.find("s");
    if (it == data.end() || !it->is_string()) return false;
    symbol = it->get<std::string>();
    return !symbol.empty();
}

bool read_event_type(const nlohmann::json& data, const char* expected) {
    const auto it = data.find("e");
    return it != data.end() && it->is_string() && it->get_ref<const std::string&>() == expected;
}

bool read_levels(const nlohmann::json& value, std::vector<PriceLevel>& levels) {
    if (!value.is_array()) return false;
    levels.reserve(value.size());
    for (const auto& item : value) {
        if (!item.is_array() || item.size() != 2) return false;

        PriceLevel level;
        if (!read_decimal(item[0], level.price) || level.price <= 0.0 ||
            !read_decimal(item[1], level.quantity) || level.quantity < 0.0) {
            return false;
        }
        levels.push_back(level);
    }
    return true;
}

} // namespace

std::optional<TradeEvent> parse_binance_agg_trade(
    const nlohmann::json& data,
    std::int64_t received_time_ms) {
    try {
        if (!data.is_object() || received_time_ms < 0 || !read_event_type(data, "aggTrade")) {
            return std::nullopt;
        }

        TradeEvent event;
        std::int64_t event_time{};
        std::int64_t trade_time{};
        std::uint64_t aggregate_id{};
        std::uint64_t first_id{};
        std::uint64_t last_id{};
        const auto e = data.find("E");
        const auto t = data.find("T");
        const auto a = data.find("a");
        const auto f = data.find("f");
        const auto l = data.find("l");
        const auto p = data.find("p");
        const auto q = data.find("q");
        const auto m = data.find("m");
        if (e == data.end() || !read_timestamp(*e, event_time) ||
            t == data.end() || !read_timestamp(*t, trade_time) ||
            a == data.end() || !read_unsigned(*a, aggregate_id) ||
            f == data.end() || !read_unsigned(*f, first_id) ||
            l == data.end() || !read_unsigned(*l, last_id) ||
            p == data.end() || !read_decimal(*p, event.price) || event.price <= 0.0 ||
            q == data.end() || !read_decimal(*q, event.quantity) || event.quantity <= 0.0 ||
            m == data.end() || !m->is_boolean() || !read_symbol(data, event.symbol)) {
            return std::nullopt;
        }
        if (first_id > last_id) return std::nullopt;

        event.event_time_ms = event_time;
        event.trade_time_ms = trade_time;
        event.received_time_ms = received_time_ms;
        event.aggregate_trade_id = aggregate_id;
        event.first_trade_id = first_id;
        event.last_trade_id = last_id;
        event.is_buyer_maker = m->get<bool>();
        return event;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<BookTickerEvent> parse_binance_book_ticker(
    const nlohmann::json& data,
    std::int64_t received_time_ms) {
    try {
        if (!data.is_object() || received_time_ms < 0) return std::nullopt;

        const auto event_type = data.find("e");
        if (event_type != data.end() &&
            (!event_type->is_string() || event_type->get_ref<const std::string&>() != "bookTicker")) {
            return std::nullopt;
        }

        BookTickerEvent event;
        const auto u = data.find("u");
        const auto b = data.find("b");
        const auto B = data.find("B");
        const auto a = data.find("a");
        const auto A = data.find("A");
        std::uint64_t update_id{};
        if (u == data.end() || !read_unsigned(*u, update_id) ||
            b == data.end() || !read_decimal(*b, event.bid_price) || event.bid_price <= 0.0 ||
            B == data.end() || !read_decimal(*B, event.bid_quantity) || event.bid_quantity < 0.0 ||
            a == data.end() || !read_decimal(*a, event.ask_price) || event.ask_price <= 0.0 ||
            A == data.end() || !read_decimal(*A, event.ask_quantity) || event.ask_quantity < 0.0 ||
            !read_symbol(data, event.symbol)) {
            return std::nullopt;
        }

        const auto E = data.find("E");
        if (E != data.end()) {
            std::int64_t event_time{};
            if (!read_timestamp(*E, event_time)) return std::nullopt;
            event.event_time_ms = event_time;
        }

        event.received_time_ms = received_time_ms;
        event.update_id = update_id;
        return event;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<DepthEvent> parse_binance_depth_update(
    const nlohmann::json& data,
    std::int64_t received_time_ms) {
    try {
        if (!data.is_object() || received_time_ms < 0 || !read_event_type(data, "depthUpdate")) {
            return std::nullopt;
        }

        DepthEvent event;
        std::string symbol;
        std::int64_t event_time{};
        std::uint64_t first_id{};
        std::uint64_t final_id{};
        const auto E = data.find("E");
        const auto U = data.find("U");
        const auto u = data.find("u");
        const auto b = data.find("b");
        const auto a = data.find("a");
        if (E == data.end() || !read_timestamp(*E, event_time) ||
            U == data.end() || !read_unsigned(*U, first_id) ||
            u == data.end() || !read_unsigned(*u, final_id) ||
            b == data.end() || !read_levels(*b, event.bids) ||
            a == data.end() || !read_levels(*a, event.asks) ||
            !read_symbol(data, symbol)) {
            return std::nullopt;
        }
        if (first_id > final_id) return std::nullopt;

        const auto pu = data.find("pu");
        if (pu != data.end()) {
            std::uint64_t previous_id{};
            if (!read_unsigned(*pu, previous_id)) return std::nullopt;
            event.pu_update_id = previous_id;
        }

        event.event_type = "depthUpdate";
        event.event_time_ms = event_time;
        event.received_time_ms = received_time_ms;
        event.symbol = std::move(symbol);
        event.first_update_id = first_id;
        event.final_update_id = final_id;
        return event;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

} // namespace QuantXCore::data
